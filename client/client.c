#define _POSIX_C_SOURCE 200809L
#include "protocol.h"
// socket_wrapper.h：把 TCP connect / timeout / send_all / recv_all 包起來。
#include "socket_wrapper.h"
#include <arpa/inet.h>
// pthread：Thread、Mutex、Barrier 都從這裡來。
#include <pthread.h>
// atomic：Request ID 要讓很多 Thread 安全地共同使用。
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
// clock_gettime() 用來量 Latency。
#include <time.h>
#include <unistd.h>

#define DEFAULT_PORT 9090
#define DEFAULT_THREADS 100
#define DEFAULT_CYCLES 10
#define CLIENT_TIMEOUT_SEC 10


// metrics_t：整場壓力測試的統計資料
// 很多 Thread 會一起更新這一份資料，所以裡面要有 mutex 保護。
typedef struct {
    pthread_mutex_t lock;
    uint64_t ok;
    uint64_t fail;
    // 有被拿來計算 Latency 的 Request 總數。
    uint64_t samples;
    // 所有 Latency 加總，最後用 sum_ms / samples 算平均。
    double sum_ms;
    double min_ms;
    double max_ms;
} metrics_t;

// stress_arg_t：傳給每一個 Thread 的參數。
// 每個 Thread 都要知道：Server 在哪、要跑幾次、Barrier 在哪、統計資料在哪。
typedef struct {
    const char *ip;
    int port;
    int cycles;
    int index;
    pthread_barrier_t *barrier;
    metrics_t *metrics;
} stress_arg_t;


// 全域 Request ID。
// atomic_uint 代表即使很多 Thread 同時 +1，也不會拿到重複的 Request ID。
static atomic_uint g_request_id = 1;
static void print_money(int64_t cents);


// htonll_local：把 64-bit 整數轉成 Network Byte Order。原版htonl 只能處理 32-bit，所以這裡自己做一個 64-bit 版本。
static uint64_t htonll_local(uint64_t x) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return ((uint64_t)htonl((uint32_t)(x & 0xffffffffULL)) << 32) | htonl((uint32_t)(x >> 32));
#else
    return x;
#endif
}
// ntohll_local：Network Byte Order 轉回 Host Byte Order。
// 這個轉換和上面的操作對稱，所以直接重用 htonll_local()。
static uint64_t ntohll_local(uint64_t x) { return htonll_local(x); }

// now_ms：取得「現在時間」，單位是毫秒。
// CLOCK_MONOTONIC 適合量時間差，不會因為系統時間被修改而突然跳動。
static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1000000.0;
}

// recv_response：從 Server 收一個 RESPONSE 封包。
//
// 成功：回傳 0
// 失敗：回傳 -1
static int recv_response(int fd, response_body_t *out) {
    bank_header_t h;
    uint8_t body[BANK_MAX_BODY];
    int rc = protocol_recv_packet(fd, &h, body, sizeof(body));
    // rc <= 0：收封包失敗或連線關閉。
    // h.opcode != OP_RESPONSE：Server 回來的不是 Response。
    // Body 大小不對：表示資料格式不符合 response_body_t。
    if (rc <= 0 || h.opcode != OP_RESPONSE || h.body_len != sizeof(response_body_t)) return -1;
    memcpy(out, body, sizeof(*out));
    // status 原本是 Network Byte Order，轉回主機順序。
    out->status = ntohl(out->status);
    // balance 是 64-bit，所以用自訂 ntohll_local()。
    out->balance_cents = (int64_t)ntohll_local((uint64_t)out->balance_cents);
    // 保證 message 最後一定有 \0，避免字串沒有結尾。
    out->message[sizeof(out->message)-1] = '\0';
    return 0;
}

// request：Client 每送一個操作幾乎都會經過這裡。
//
// 它做的事：
// 1. 取得新的 Request ID
// 2. 記錄開始時間
// 3. 送封包
// 4. 等 Server Response
// 5. 算 Latency
// 6. 回傳 Server 的成功/失敗狀態
//
// 回傳值：
// 0 = Server 回 ST_OK
// 1 = 有收到 Response，但 Server 回的是錯誤狀態
// -1 = 網路或封包接收失敗
static int request(int fd, uint16_t op, const void *body, uint32_t len,
                   response_body_t *resp, double *latency_ms) {
    // atomic_fetch_add：拿到目前 ID，然後安全地 +1，避免ID相同相撞。
    uint32_t rid = atomic_fetch_add(&g_request_id, 1);
    double t0 = now_ms();
    // 把 opcode / request ID / body 包成自訂協定封包後送出去。
    if (protocol_send_packet(fd, op, rid, body, len) < 0) return -1;
    // 等 Server 回 Response。
    if (recv_response(fd, resp) < 0) return -1;
    // 如果呼叫者有要求 Latency，就計算「收到時間 - 送出時間」。
    if (latency_ms) *latency_ms = now_ms() - t0;
    return resp->status == ST_OK ? 0 : 1;
}

// do_login：把 account ID + password 塞進 LOGIN Body，然後送 LOGIN Request。
static int do_login(int fd, uint32_t account_id, const char *password, response_body_t *resp) {
    login_body_t b;
    // 先全部清成 0，避免結構裡有垃圾值。
    memset(&b, 0, sizeof(b));
    // Account ID 是 32-bit，所以用 htonl 轉成 Network Byte Order。
    b.account_id = htonl(account_id);
    // 把密碼複製到固定長度 password 欄位。
    snprintf(b.password, sizeof(b.password), "%s", password);
    // LOGIN 的 Latency 在這裡沒有統計，所以最後一個參數傳 NULL。
    return request(fd, OP_LOGIN, &b, sizeof(b), resp, NULL);
}


// metrics_add：把一次壓力測試結果加入統計。
static void metrics_add(metrics_t *m, int success, double ms) {
    // 為什麼要 lock？
    // 因為 100 個 Thread 可能同時執行這個函式。
    pthread_mutex_lock(&m->lock);
    // 成功就 ok++，失敗就 fail++
    if (success) ++m->ok; else ++m->fail;
    // 多一筆被測量的 Request。
    ++m->samples;
    m->sum_ms += ms;
    // 第一筆或這次更快，就更新 min。
    if (m->samples == 1 || ms < m->min_ms) m->min_ms = ms;
    // 第一筆或這次更慢，就更新 max。
    if (m->samples == 1 || ms > m->max_ms) m->max_ms = ms;
    pthread_mutex_unlock(&m->lock);
}


// stress_thread：每一個 pthread 都會執行這個函式。
// 可以直接把「一個 Thread」想成「一個銀行使用者」。
static void *stress_thread(void *vp) {
    stress_arg_t *a = (stress_arg_t *)vp;
    // 先連到 Server。
    int fd = tcp_connect(a->ip, a->port, CLIENT_TIMEOUT_SEC);

    // 不管 connect 成功或失敗，每個 Thread 都先到 Barrier。
    // 這樣主執行緒和其他 Thread 不會有人永遠等不到。
    pthread_barrier_wait(a->barrier);
    // 如果連線失敗，記一個 fail 後結束這個 Thread。
    if (fd < 0) {
        pthread_mutex_lock(&a->metrics->lock); 
        ++a->metrics->fail;
        pthread_mutex_unlock(&a->metrics->lock);
        return NULL;
    }

    response_body_t r;

    // 壓力測試所有 Thread 都登入 1001 / pw1001。
    // 這樣可以故意讓很多使用者同時操作同一個帳戶，測 Race Condition。
    if (do_login(fd, 1001, "pw1001", &r) != 0) {
        pthread_mutex_lock(&a->metrics->lock);
        ++a->metrics->fail;
        pthread_mutex_unlock(&a->metrics->lock);
        close(fd); return NULL;
    }
    // 跑指定的 cycle 次數，預設是 10 次。
    for (int i = 0; i < a->cycles; ++i) {
        // 每一個 cycle 做：
        // 1. DEPOSIT +100 cents
        // 2. WITHDRAW -100 cents
        amount_body_t amt;
        amt.amount_cents = (int64_t)htonll_local(100);
        // 用來接這次 Request 的 Latency。
        double ms = 0.0;
        int rc = request(fd, OP_DEPOSIT, &amt, sizeof(amt), &r, &ms);
        // 把成功/失敗和 Latency 加進統計。
        metrics_add(a->metrics, rc == 0, ms);
        // 再做 WITHDRAW。
        ms = 0.0;
        rc = request(fd, OP_WITHDRAW, &amt, sizeof(amt), &r, &ms);
        metrics_add(a->metrics, rc == 0, ms);
        // i 從 0 開始，所以 i=4 代表第 5 回合，i=9 代表第 10 回合。
        // 每 5 個 cycle 送一次 HEARTBEAT。
        if ((i % 5) == 4) {
            ms = 0.0;
            rc = request(fd, OP_HEARTBEAT, NULL, 0, &r, &ms);
            metrics_add(a->metrics, rc == 0, ms);
        }
    }
    // 所有 cycle 做完後送 LOGOUT。這筆不算進 measured latency。
    request(fd, OP_LOGOUT, NULL, 0, &r, NULL);
    // 關閉這個 Thread 的 TCP Connection。
    close(fd);
    return NULL;
}

// run_stress：管理整場壓力測試。
//
// 它不是一個「使用者」，它比較像「考官」：
// 建 Thread、放行、等待、收集統計、最後檢查 Balance。
static int run_stress(const char *ip, int port, int threads, int cycles) {
    // Thread 數不能小於 1。
    if (threads < 1) return 1;
    // 動態配置 Thread ID 陣列。
    pthread_t *t = calloc((size_t)threads, sizeof(*t));
    // 動態配置每個 Thread 的參數陣列。
    stress_arg_t *args = calloc((size_t)threads, sizeof(*args));
    // 配置失敗就清理並離開。
    if (!t || !args) { free(t); free(args); return 1; }
    
    // 建立一份所有 Thread 共用的統計資料。
    metrics_t m;
    // 建立一份所有 Thread 共用的統計資料。
    memset(&m, 0, sizeof(m));
    pthread_mutex_init(&m.lock, NULL);
    // 建立 Barrier。
    pthread_barrier_t barrier;
     // 為什麼是 threads + 1？
    // 例如 100 Threads：
    // 100 個工作 Thread
    // + 1 個 main Thread
    // = 101 個參與者
    //
    // 101 個都到 Barrier 才一起放行。
    pthread_barrier_init(&barrier, NULL, (unsigned)threads + 1);
    // 建立指定數量的 pthread。
    for (int i = 0; i < threads; ++i) {
        // 把這個 Thread 需要的資料填好。
        args[i] = (stress_arg_t){ ip, port, cycles, i, &barrier, &m };
        // 建立 Thread，進入 stress_thread()。
        if (pthread_create(&t[i], NULL, stress_thread, &args[i]) != 0) {
            fprintf(stderr, "pthread_create failed at %d\n", i);
            return 1;
        }
    }
    // 記錄整場測試開始時間。
    double start = now_ms();
    // Main Thread 也到 Barrier。
    // 當 100 個 Client Thread + Main 全部到齊，就一起開始壓測。
    pthread_barrier_wait(&barrier); 
    // 等每一個 Client Thread 都做完。
    for (int i = 0; i < threads; ++i) pthread_join(t[i], NULL);
    // 算整場壓測花幾秒。
    double elapsed = (now_ms() - start) / 1000.0;

    printf("\n=== Stress Test Result ===\n");
    printf("Concurrent connections : %d\n", threads);
    printf("Cycles / connection    : %d\n", cycles);
    printf("Measured requests       : %llu\n", (unsigned long long)m.samples);
    printf("Success / Failure       : %llu / %llu\n",
           (unsigned long long)m.ok, (unsigned long long)m.fail);
    printf("Elapsed                 : %.3f s\n", elapsed);
    // 有測量樣本才算 Latency。
    if (m.samples) {
        printf("Average latency         : %.3f ms\n", m.sum_ms / m.samples);
        printf("Min / Max latency       : %.3f / %.3f ms\n", m.min_ms, m.max_ms);
    }
    // Throughput = measured requests / elapsed seconds
    // 單位：request per second。
    printf("Throughput              : %.2f req/s\n", elapsed > 0 ? m.samples / elapsed : 0.0);

    // 壓測做完後，再建立一條「驗證用連線」。
    // 目的：確認 100 個 Thread 做完 +100 / -100 後，Account 1001 還是 $10000。
    int verify_fd = tcp_connect(ip, port, CLIENT_TIMEOUT_SEC);
    if (verify_fd >= 0) {
        response_body_t vr;
        // 驗證用連線也要先 Login。
        if (do_login(verify_fd, 1001, "pw1001", &vr) == 0) {
            double verify_ms = 0.0;
            // 查詢 BALANCE。
            if (request(verify_fd, OP_BALANCE, NULL, 0, &vr, &verify_ms) == 0) {
                printf("Final account 1001      : ");
                print_money(vr.balance_cents);
                printf(" (%s; expected $10000.00)\n",
                       vr.balance_cents == 1000000 ? "CONSISTENT" : "MISMATCH");
                // Balance 不對，就把整場測試視為有失敗。
                if (vr.balance_cents != 1000000) ++m.fail;
            } else {
                printf("Final balance check     : FAILED\n");
                ++m.fail;
            }
        } else {
            printf("Final balance login     : FAILED\n");
            ++m.fail;
        }
        close(verify_fd);
    } else {
        printf("Final balance connection: FAILED\n");
        ++m.fail;
    }
     // 清掉 Barrier。
    pthread_barrier_destroy(&barrier);
     // 清掉統計 Mutex。
    pthread_mutex_destroy(&m.lock);
    // 釋放動態記憶體。
    free(t); free(args);
    // 有任何 failure 就回 2，完全成功回 0。
    return m.fail ? 2 : 0;
}
// print_money：把 cents 印成人類容易看的美元格式。
// 例如：1000000 cents -> $10000.00
static void print_money(int64_t cents) {
    // 先拿絕對值，負號另外處理。
    long long absval = cents < 0 ? -(long long)cents : (long long)cents;
    // absval / 100 = 元
    // absval % 100 = 分
    printf("%s$%lld.%02lld", cents < 0 ? "-" : "", absval / 100, absval % 100);
}


// interactive：人工操作模式。
//
// 執行：
// ./build/bank_client 127.0.0.1 9090
//
// 然後可以自己輸入 balance / deposit / withdraw / transfer / heartbeat / quit。

static int interactive(const char *ip, int port) {
    // 連上 Server。
    int fd = tcp_connect(ip, port, CLIENT_TIMEOUT_SEC);
    if (fd < 0) { perror("connect"); return 1; }
    uint32_t id;
    char pw[32];
    printf("Account ID: "); fflush(stdout);
    if (scanf("%u", &id) != 1) return 1;
    printf("Password: "); fflush(stdout);
    if (scanf("%31s", pw) != 1) return 1;
    response_body_t r;
    if (do_login(fd, id, pw, &r) != 0) { printf("LOGIN failed: %s\n", r.message); close(fd); return 1; }
    printf("LOGIN OK. Commands: balance, deposit <cents>, withdraw <cents>, transfer <id> <cents>, heartbeat, quit\n");

    char cmd[32];
    // 一直讀指令，直到輸入 quit 或輸入結束。
    while (printf("bank> "), fflush(stdout), scanf("%31s", cmd) == 1) {
        int rc;
        double ms;
        // balance：沒有 Request Body。
        if (strcmp(cmd, "balance") == 0) {
            rc = request(fd, OP_BALANCE, NULL, 0, &r, &ms);
        // deposit / withdraw：後面要再讀一個 cents。
        } else if (strcmp(cmd, "deposit") == 0 || strcmp(cmd, "withdraw") == 0) {
            long long cents; 
            // 把金額包成 amount_body_t，並轉成 Network Byte Order。
            if (scanf("%lld", &cents) != 1) break;
            amount_body_t b = { .amount_cents = (int64_t)htonll_local((uint64_t)cents) };
            // 根據使用者打 deposit 或 withdraw 決定 Opcode。
            rc = request(fd, strcmp(cmd, "deposit") == 0 ? OP_DEPOSIT : OP_WITHDRAW,
                         &b, sizeof(b), &r, &ms);
        // transfer：要讀 target account + amount。
        } else if (strcmp(cmd, "transfer") == 0) {
            unsigned target; long long cents;
            
            if (scanf("%u %lld", &target, &cents) != 2) break;
            transfer_body_t b;
            // 目標帳號是 32-bit。
            b.target_account_id = htonl(target);
            // 金額是 64-bit。
            b.amount_cents = (int64_t)htonll_local((uint64_t)cents);
            rc = request(fd, OP_TRANSFER, &b, sizeof(b), &r, &ms);
         // heartbeat：沒有 Body。
        } else if (strcmp(cmd, "heartbeat") == 0) {
            rc = request(fd, OP_HEARTBEAT, NULL, 0, &r, &ms);
        // quit：先送 LOGOUT，再離開 while。
        } else if (strcmp(cmd, "quit") == 0) {
            request(fd, OP_LOGOUT, NULL, 0, &r, NULL); break;
         // 不認識的指令。
        } else { printf("Unknown command\n"); continue; }
        // 印這次操作成功或失敗、Server 訊息、Latency。
        printf("%s (%s, %.3f ms)", rc == 0 ? "OK" : "FAIL", r.message, ms);
        // 這幾種銀行操作順便把 Balance 印出來。
        if (strcmp(cmd, "balance") == 0 || strcmp(cmd, "deposit") == 0 ||
            strcmp(cmd, "withdraw") == 0 || strcmp(cmd, "transfer") == 0) {
            printf(" balance="); print_money(r.balance_cents);
        }
        putchar('\n');
    }
    // 離開程式前關 Socket。
    close(fd);
    return 0;
}



// main：Client 程式入口。
//
// 有 --stress -> 跑壓力測試
// 沒有 --stress -> 跑互動模式

int main(int argc, char **argv) {
    // 預設連自己這台電腦。
    const char *ip = "127.0.0.1";
    int port = DEFAULT_PORT;
    // 如果第一個參數是 --stress，就進壓力測試模式。
    if (argc >= 2 && strcmp(argv[1], "--stress") == 0) {
        int threads = argc > 2 ? atoi(argv[2]) : DEFAULT_THREADS;
        int cycles = argc > 3 ? atoi(argv[3]) : DEFAULT_CYCLES;
        if (argc > 4) ip = argv[4];
        if (argc > 5) port = atoi(argv[5]);
        return run_stress(ip, port, threads, cycles);
    }    
    // 沒有 --stress，就把參數當成互動模式的 IP / Port。
    if (argc > 1) ip = argv[1];
    if (argc > 2) port = atoi(argv[2]);
    return interactive(ip, port);
}
