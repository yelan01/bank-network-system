#define _POSIX_C_SOURCE 200809L
// bank.h：銀行帳戶、Shared Memory、Deposit/Withdraw/Transfer 函式。
#include "bank.h"
// logger.h：印 INFO / ERROR log。
#include "logger.h"
// protocol.h：Opcode、Header、Body、封包收送。
#include "protocol.h"
// socket_wrapper.h：tcp_listen、timeout 等 Socket 包裝。
#include "socket_wrapper.h"
#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define DEFAULT_PORT 9090
// 沒指定 Worker 數時，預設建立 4 個 Worker Process。
#define DEFAULT_WORKERS 4
// 最多允許 32 個 Worker。
#define MAX_WORKERS 32

#define IO_TIMEOUT_SEC 10

// g_stop：全域停止旗標。
// sig_atomic_t 適合在 Signal Handler 裡安全地改變。
// 0 = 繼續跑
// 1 = 準備關機
static volatile sig_atomic_t g_stop = 0;

// g_listen_fd：Server 的 Listening Socket。
// Signal 來時會把它 close()，讓 accept() 停止等待新 Client。
static int g_listen_fd = -1;

// ntohll_local：把 64-bit Network Byte Order 轉回 Host Byte Order。
// Amount / Balance 是 64-bit，所以不能只用 ntohl()。
static uint64_t ntohll_local(uint64_t x) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return ((uint64_t)ntohl((uint32_t)(x & 0xffffffffULL)) << 32) | ntohl((uint32_t)(x >> 32));
#else
    return x;
#endif
}

// htonll_local：把 64-bit Host Byte Order 轉成 Network Byte Order。
static uint64_t htonll_local(uint64_t x) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return ((uint64_t)htonl((uint32_t)(x & 0xffffffffULL)) << 32) | htonl((uint32_t)(x >> 32));
#else
    return x;
#endif
}

// on_signal：收到 SIGINT / SIGTERM 時執行。
//
// SIGINT：通常就是 Ctrl+C
// SIGTERM：其他程式要求 Server 結束
static void on_signal(int sig) {
     // 這裡不需要使用 sig 內容，所以標記成 unused。
    (void)sig;

    // 告訴 main / worker：要停止了。
    g_stop = 1;

    // 關閉 Listening Socket。
    // 這樣 Worker 若卡在 accept()，就有機會跳出等待。
    if (g_listen_fd >= 0)
        close(g_listen_fd);
}

// status_text：把數字狀態碼轉成人可以看的文字。
static const char *status_text(int st) {
    switch (st) {
        case ST_OK: return "OK";
        case ST_BAD_REQUEST: return "bad request";
        case ST_AUTH_FAILED: return "authentication failed";
        case ST_NOT_AUTHENTICATED: return "login required";
        case ST_ACCOUNT_NOT_FOUND: return "account not found";
        case ST_INSUFFICIENT_FUNDS: return "insufficient funds";
        case ST_CRC_ERROR: return "CRC error";
        default: return "internal error";
    }
}

// send_response：把 Server 的處理結果包成 OP_RESPONSE 回給 Client。
//
// Response Body 內容：
// status          -> 成功或錯誤碼
// balance_cents   -> 目前餘額
// message         -> 人類可讀文字
static int send_response(int fd, uint32_t req, int st, int64_t bal, const char *msg) {
    response_body_t r;
    // 先清成 0，避免結構內有未初始化資料。
    memset(&r, 0, sizeof(r));
    // 32-bit status 轉 Network Byte Order。
    r.status = htonl((uint32_t)st);
    // 64-bit balance 轉 Network Byte Order。
    r.balance_cents = (int64_t)htonll_local((uint64_t)bal);
    // 如果呼叫者有給 msg 就用 msg，沒有就用 status_text()。
    snprintf(r.message, sizeof(r.message), "%s", msg ? msg : status_text(st));
     // 用自訂 Protocol 送 OP_RESPONSE。
    // req 是原本 Request ID，Client 可以知道這個 Response 對應哪個 Request。
    return protocol_send_packet(fd, OP_RESPONSE, req, &r, sizeof(r));
}

// handle_client：真正服務「一位 Client Connection」的主迴圈。
//
// 只要 Client 還連著，就一直：
// 收封包 -> 看 Opcode -> 執行銀行功能 -> 回 Response
static void handle_client(int fd, bank_shared_t *shared) {
     // 接收 Body 用的暫存空間。
    uint8_t body[BANK_MAX_BODY];
    // 接收 Header。
    bank_header_t h;
    // auth_id：記住這條 TCP Connection 目前登入哪個帳戶。
    // 0 代表尚未登入。
    uint32_t auth_id = 0;
    for (;;) {
        // 收完整封包並驗證格式 / CRC。
        // pr > 0：成功
        // pr == 0：對方關閉連線
        // pr < 0：錯誤
        int pr = protocol_recv_packet(fd, &h, body, sizeof(body));
        // Client 正常斷線。
        if (pr == 0) break;
        // 封包發生錯誤。
        if (pr < 0) {
            // -3 在 protocol.c 代表 CRC mismatch。
            if (pr == -3) {
                // Server 統計中記一筆失敗。
                bank_record_result(shared, 0);
                // 告訴 Client CRC 錯。
                send_response(fd, 0, ST_CRC_ERROR, 0, "CRC mismatch");
            }
            // 其他封包錯誤也直接結束這條 Connection。
            break;
        }
        // 預設這個 Request 是成功。
        int st = ST_OK;
        // 某些操作會回傳 Balance。
        int64_t bal = 0;
        // 根據 Header 裡的 Opcode 決定 Client 想做什麼。
        switch (h.opcode) {
            // ---------------- LOGIN ---------------
            case OP_LOGIN: {
                if (h.body_len != sizeof(login_body_t)) { st = ST_BAD_REQUEST; break; }
                login_body_t req; memcpy(&req, body, sizeof(req));
                uint32_t id = ntohl(req.account_id);
                req.password[sizeof(req.password)-1] = '\0';
                // 去 bank.c 驗證帳密。
                if (bank_authenticate(shared, id, req.password)) auth_id = id;
                else st = ST_AUTH_FAILED;
                break;
            }
             // ---------------- DEPOSIT ----------------
            case OP_DEPOSIT: {
                // 沒 Login 不准存款。
                if (!auth_id) { st = ST_NOT_AUTHENTICATED; break; }
                // Body 必須是一個 amount_body_t，也就是 8-byte Amount。
                if (h.body_len != sizeof(amount_body_t)) { st = ST_BAD_REQUEST; break; }
                amount_body_t req; memcpy(&req, body, sizeof(req));
                // 64-bit 金額轉回本機順序。
                int64_t cents = (int64_t)ntohll_local((uint64_t)req.amount_cents);
                 // 真正改 Balance 的工作交給 bank.c。
                st = bank_deposit(shared, auth_id, cents, &bal);
                break;
            }
            // ---------------- WITHDRAW ----------------
            case OP_WITHDRAW: {
                // 沒 Login 不准提款。
                if (!auth_id) { st = ST_NOT_AUTHENTICATED; break; }
                // Body 必須是一個 amount_body_t，也就是 8-byte Amount。
                if (h.body_len != sizeof(amount_body_t)) { st = ST_BAD_REQUEST; break; }
                amount_body_t req; memcpy(&req, body, sizeof(req));
                // 64-bit 金額轉回本機順序。
                int64_t cents = (int64_t)ntohll_local((uint64_t)req.amount_cents);
                // 真正改 Balance 的工作交給 bank.c。
                st = bank_withdraw(shared, auth_id, cents, &bal);
                break;
            }
            // ---------------- BALANCE ----------------
            case OP_BALANCE:
                // 沒 Login 不准查詢。
                if (!auth_id) st = ST_NOT_AUTHENTICATED;
                // 有 Login 就去 bank.c 讀 Balance。
                else st = bank_balance(shared, auth_id, &bal);
                break;
            // ---------------- TRANSFER ----------------
            case OP_TRANSFER: {
                if (!auth_id) { st = ST_NOT_AUTHENTICATED; break; }
                // Transfer Body 內有 target account + amount。
                if (h.body_len != sizeof(transfer_body_t)) { st = ST_BAD_REQUEST; break; }
                transfer_body_t req; memcpy(&req, body, sizeof(req));
                // 目標帳號是 32-bit。
                uint32_t target = ntohl(req.target_account_id);
                // 金額是 64-bit。
                int64_t cents = (int64_t)ntohll_local((uint64_t)req.amount_cents);
                // bank_transfer() 裡面會拿兩把 Lock 並防 Deadlock。
                st = bank_transfer(shared, auth_id, target, cents, &bal);
                break;
            }
             // ---------------- HEARTBEAT ----------------
            case OP_HEARTBEAT:
                // Heartbeat 不改資料。
                // 能收到 Request 並回 ST_OK，就表示連線與 Server 還活著。
                st = ST_OK;
                break;
            // ---------------- LOGOUT ----------------
            case OP_LOGOUT:
                 // 清掉這條連線的登入狀態。
                auth_id = 0;
                st = ST_OK;
                break;
            // ---------------- UNKNOWN OPCODE ----------------
            default:
                st = ST_BAD_REQUEST;
        }
        // Server 共用統計：
        // ST_OK -> success
        // 其他 -> failure
        bank_record_result(shared, st == ST_OK);
        if (send_response(fd, h.request_id, st, bal, status_text(st)) < 0) break;
    }
}

// worker_loop：每一個 Worker Process 都跑這個迴圈。
//
// Worker 的工作很簡單：
// accept 一個 Client -> 服務它 -> 關掉 -> 再 accept 下一個
static void worker_loop(int listen_fd, bank_shared_t *shared) {
    // Worker 自己也要能收到 SIGINT / SIGTERM。
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    for (;;) {
        // 如果被要求停止，就離開。
        if (g_stop) break;
        // accept() 等下一個 Client。
        // 多個 Worker 都對同一個 Listening Socket accept()。
        // 哪個 Worker 被 Kernel 喚醒，哪個就拿到這條連線。
        int cfd = accept(listen_fd, NULL, NULL);
        // accept 失敗。
        if (cfd < 0) {
             // 被 Signal 中斷時，可以回迴圈重新檢查。
            if (errno == EINTR) continue;
            // Server 正在關機，Listening Socket 已經失效。
            if (g_stop || errno == EBADF || errno == EINVAL) break;
            // 其他暫時錯誤：略過，再試下一次 accept。
            continue;
        }
        // 這條 Client Socket 最多等待 10 秒。
        socket_set_timeouts(cfd, IO_TIMEOUT_SEC);

        // 一直服務這位 Client，直到他 Logout / Disconnect / Error。
        handle_client(cfd, shared);

        // 這位 Client 結束，關 Connection。
        close(cfd);
    }
    // Worker 是 fork 出來的 Child Process。
    // _exit(0) 直接結束 Child，不做一般 exit() 的額外緩衝處理。
    _exit(0);
}

// main：Server 的 Master Process 入口。
int main(int argc, char **argv) {
    int port = argc > 1 ? atoi(argv[1]) : DEFAULT_PORT;
    int workers = argc > 2 ? atoi(argv[2]) : DEFAULT_WORKERS;
    // Worker 數不合理就回到預設值。
    if (workers < 1 || workers > MAX_WORKERS) workers = DEFAULT_WORKERS;
    
    // 設定 Signal Handler。
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    // 忽略 SIGPIPE。
    // 否則 Client 突然斷線時，Server send() 可能因 SIGPIPE 直接被終止。
    signal(SIGPIPE, SIG_IGN);
    
    // Shared Memory 指標。
    bank_shared_t *shared = NULL;
    
    // 先建立 Shared Memory 和 Account。
    // 注意：這一步在 fork() 之前做，所以後面 Worker 都能使用同一份共享資料。
    if (bank_shared_create(&shared) < 0) { perror("bank_shared_create"); return 1; }
    g_listen_fd = tcp_listen("0.0.0.0", port, 256);
    // Listen 失敗時要清理 Shared Memory。
    if (g_listen_fd < 0) { perror("tcp_listen"); bank_shared_destroy(shared); return 1; }
    // Master 用這個陣列記住每個 Worker 的 PID。
    pid_t pids[MAX_WORKERS];
    memset(pids, 0, sizeof(pids));
    // Prefork：Server 一開始就先建立固定數量 Worker。
    for (int i = 0; i < workers; ++i) {
        pid_t p = fork();
        // Child 裡 fork() 回傳 0。
        // 所以 Child 直接變成 Worker，進 worker_loop()。
        if (p == 0) worker_loop(g_listen_fd, shared);
        // fork 失敗。
        if (p < 0) { perror("fork"); g_stop = 1; workers = i; break; }
        // Parent / Master 裡 fork() 回傳 Child PID。
        // 把 PID 存起來，之後 Graceful Shutdown 要 kill / waitpid 它們。
        pids[i] = p;
    }
    log_info("Bank server listening on port %d with %d prefork workers", port, workers);
    log_info("Demo accounts: 1001/pw1001 ... 1008/pw1008");
    // Master 平常不自己處理 Client。
    // 它只在這裡等待 Signal。
    while (!g_stop) pause();
    // 收到 SIGINT / SIGTERM 後來到這裡。
    log_info("Graceful shutdown started");
    // 再確認 Listening Socket 關掉。
    if (g_listen_fd >= 0) { close(g_listen_fd); g_listen_fd = -1; }
    // 通知每個 Worker 結束。
    for (int i = 0; i < workers; ++i) if (pids[i] > 0) kill(pids[i], SIGTERM);
    // 等每個 Worker 真正退出。
    // 這樣 Master 不會留下 Zombie Process。
    for (int i = 0; i < workers; ++i) if (pids[i] > 0) waitpid(pids[i], NULL, 0);
    
    // 印 Shared Memory 裡的 Server 統計。
    log_info("requests=%llu success=%llu failure=%llu",
             (unsigned long long)shared->total_requests,
             (unsigned long long)shared->success_count,
             (unsigned long long)shared->failure_count);
    
    // Destroy mutex、munmap、shm_unlink。
    bank_shared_destroy(shared);
    log_info("Shared memory and locks released; shutdown complete");
    return 0;
}
