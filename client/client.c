#define _POSIX_C_SOURCE 200809L
#include "protocol.h"
#include "socket_wrapper.h"
#include <arpa/inet.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_PORT 9090
#define DEFAULT_THREADS 100
#define DEFAULT_CYCLES 10
#define CLIENT_TIMEOUT_SEC 10

typedef struct {
    pthread_mutex_t lock;
    uint64_t ok;
    uint64_t fail;
    uint64_t samples;
    double sum_ms;
    double min_ms;
    double max_ms;
} metrics_t;

typedef struct {
    const char *ip;
    int port;
    int cycles;
    int index;
    pthread_barrier_t *barrier;
    metrics_t *metrics;
} stress_arg_t;

static atomic_uint g_request_id = 1;
static void print_money(int64_t cents);

static uint64_t htonll_local(uint64_t x) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return ((uint64_t)htonl((uint32_t)(x & 0xffffffffULL)) << 32) | htonl((uint32_t)(x >> 32));
#else
    return x;
#endif
}
static uint64_t ntohll_local(uint64_t x) { return htonll_local(x); }

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1000000.0;
}

static int recv_response(int fd, response_body_t *out) {
    bank_header_t h;
    uint8_t body[BANK_MAX_BODY];
    int rc = protocol_recv_packet(fd, &h, body, sizeof(body));
    if (rc <= 0 || h.opcode != OP_RESPONSE || h.body_len != sizeof(response_body_t)) return -1;
    memcpy(out, body, sizeof(*out));
    out->status = ntohl(out->status);
    out->balance_cents = (int64_t)ntohll_local((uint64_t)out->balance_cents);
    out->message[sizeof(out->message)-1] = '\0';
    return 0;
}

static int request(int fd, uint16_t op, const void *body, uint32_t len,
                   response_body_t *resp, double *latency_ms) {
    uint32_t rid = atomic_fetch_add(&g_request_id, 1);
    double t0 = now_ms();
    if (protocol_send_packet(fd, op, rid, body, len) < 0) return -1;
    if (recv_response(fd, resp) < 0) return -1;
    if (latency_ms) *latency_ms = now_ms() - t0;
    return resp->status == ST_OK ? 0 : 1;
}

static int do_login(int fd, uint32_t account_id, const char *password, response_body_t *resp) {
    login_body_t b;
    memset(&b, 0, sizeof(b));
    b.account_id = htonl(account_id);
    snprintf(b.password, sizeof(b.password), "%s", password);
    return request(fd, OP_LOGIN, &b, sizeof(b), resp, NULL);
}

static void metrics_add(metrics_t *m, int success, double ms) {
    pthread_mutex_lock(&m->lock);
    if (success) ++m->ok; else ++m->fail;
    ++m->samples;
    m->sum_ms += ms;
    if (m->samples == 1 || ms < m->min_ms) m->min_ms = ms;
    if (m->samples == 1 || ms > m->max_ms) m->max_ms = ms;
    pthread_mutex_unlock(&m->lock);
}

static void *stress_thread(void *vp) {
    stress_arg_t *a = (stress_arg_t *)vp;
    int fd = tcp_connect(a->ip, a->port, CLIENT_TIMEOUT_SEC);

    /* Every created thread reaches the barrier, even if connect() failed. */
    pthread_barrier_wait(a->barrier);
    if (fd < 0) {
        pthread_mutex_lock(&a->metrics->lock); ++a->metrics->fail; pthread_mutex_unlock(&a->metrics->lock);
        return NULL;
    }

    response_body_t r;
    if (do_login(fd, 1001, "pw1001", &r) != 0) {
        pthread_mutex_lock(&a->metrics->lock); ++a->metrics->fail; pthread_mutex_unlock(&a->metrics->lock);
        close(fd); return NULL;
    }

    for (int i = 0; i < a->cycles; ++i) {
        /* Deposit +100 cents then withdraw -100 cents. Correct final balance is unchanged. */
        amount_body_t amt;
        amt.amount_cents = (int64_t)htonll_local(100);
        double ms = 0.0;
        int rc = request(fd, OP_DEPOSIT, &amt, sizeof(amt), &r, &ms);
        metrics_add(a->metrics, rc == 0, ms);

        ms = 0.0;
        rc = request(fd, OP_WITHDRAW, &amt, sizeof(amt), &r, &ms);
        metrics_add(a->metrics, rc == 0, ms);

        if ((i % 5) == 4) {
            ms = 0.0;
            rc = request(fd, OP_HEARTBEAT, NULL, 0, &r, &ms);
            metrics_add(a->metrics, rc == 0, ms);
        }
    }

    request(fd, OP_LOGOUT, NULL, 0, &r, NULL);
    close(fd);
    return NULL;
}

static int run_stress(const char *ip, int port, int threads, int cycles) {
    if (threads < 1) return 1;
    pthread_t *t = calloc((size_t)threads, sizeof(*t));
    stress_arg_t *args = calloc((size_t)threads, sizeof(*args));
    if (!t || !args) { free(t); free(args); return 1; }

    metrics_t m;
    memset(&m, 0, sizeof(m));
    pthread_mutex_init(&m.lock, NULL);
    pthread_barrier_t barrier;
    pthread_barrier_init(&barrier, NULL, (unsigned)threads + 1);

    for (int i = 0; i < threads; ++i) {
        args[i] = (stress_arg_t){ ip, port, cycles, i, &barrier, &m };
        if (pthread_create(&t[i], NULL, stress_thread, &args[i]) != 0) {
            fprintf(stderr, "pthread_create failed at %d\n", i);
            return 1;
        }
    }

    double start = now_ms();
    pthread_barrier_wait(&barrier); /* release all established clients together */
    for (int i = 0; i < threads; ++i) pthread_join(t[i], NULL);
    double elapsed = (now_ms() - start) / 1000.0;

    printf("\n=== Stress Test Result ===\n");
    printf("Concurrent connections : %d\n", threads);
    printf("Cycles / connection    : %d\n", cycles);
    printf("Measured requests       : %llu\n", (unsigned long long)m.samples);
    printf("Success / Failure       : %llu / %llu\n",
           (unsigned long long)m.ok, (unsigned long long)m.fail);
    printf("Elapsed                 : %.3f s\n", elapsed);
    if (m.samples) {
        printf("Average latency         : %.3f ms\n", m.sum_ms / m.samples);
        printf("Min / Max latency       : %.3f / %.3f ms\n", m.min_ms, m.max_ms);
    }
    printf("Throughput              : %.2f req/s\n", elapsed > 0 ? m.samples / elapsed : 0.0);

    /* Verify the shared balance is still exactly the initial value after paired operations. */
    int verify_fd = tcp_connect(ip, port, CLIENT_TIMEOUT_SEC);
    if (verify_fd >= 0) {
        response_body_t vr;
        if (do_login(verify_fd, 1001, "pw1001", &vr) == 0) {
            double verify_ms = 0.0;
            if (request(verify_fd, OP_BALANCE, NULL, 0, &vr, &verify_ms) == 0) {
                printf("Final account 1001      : ");
                print_money(vr.balance_cents);
                printf(" (%s; expected $10000.00)\n",
                       vr.balance_cents == 1000000 ? "CONSISTENT" : "MISMATCH");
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

    pthread_barrier_destroy(&barrier);
    pthread_mutex_destroy(&m.lock);
    free(t); free(args);
    return m.fail ? 2 : 0;
}

static void print_money(int64_t cents) {
    long long absval = cents < 0 ? -(long long)cents : (long long)cents;
    printf("%s$%lld.%02lld", cents < 0 ? "-" : "", absval / 100, absval % 100);
}

static int interactive(const char *ip, int port) {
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
    while (printf("bank> "), fflush(stdout), scanf("%31s", cmd) == 1) {
        int rc;
        double ms;
        if (strcmp(cmd, "balance") == 0) {
            rc = request(fd, OP_BALANCE, NULL, 0, &r, &ms);
        } else if (strcmp(cmd, "deposit") == 0 || strcmp(cmd, "withdraw") == 0) {
            long long cents; if (scanf("%lld", &cents) != 1) break;
            amount_body_t b = { .amount_cents = (int64_t)htonll_local((uint64_t)cents) };
            rc = request(fd, strcmp(cmd, "deposit") == 0 ? OP_DEPOSIT : OP_WITHDRAW,
                         &b, sizeof(b), &r, &ms);
        } else if (strcmp(cmd, "transfer") == 0) {
            unsigned target; long long cents;
            if (scanf("%u %lld", &target, &cents) != 2) break;
            transfer_body_t b;
            b.target_account_id = htonl(target);
            b.amount_cents = (int64_t)htonll_local((uint64_t)cents);
            rc = request(fd, OP_TRANSFER, &b, sizeof(b), &r, &ms);
        } else if (strcmp(cmd, "heartbeat") == 0) {
            rc = request(fd, OP_HEARTBEAT, NULL, 0, &r, &ms);
        } else if (strcmp(cmd, "quit") == 0) {
            request(fd, OP_LOGOUT, NULL, 0, &r, NULL); break;
        } else { printf("Unknown command\n"); continue; }

        printf("%s (%s, %.3f ms)", rc == 0 ? "OK" : "FAIL", r.message, ms);
        if (strcmp(cmd, "balance") == 0 || strcmp(cmd, "deposit") == 0 ||
            strcmp(cmd, "withdraw") == 0 || strcmp(cmd, "transfer") == 0) {
            printf(" balance="); print_money(r.balance_cents);
        }
        putchar('\n');
    }
    close(fd);
    return 0;
}

int main(int argc, char **argv) {
    const char *ip = "127.0.0.1";
    int port = DEFAULT_PORT;
    if (argc >= 2 && strcmp(argv[1], "--stress") == 0) {
        int threads = argc > 2 ? atoi(argv[2]) : DEFAULT_THREADS;
        int cycles = argc > 3 ? atoi(argv[3]) : DEFAULT_CYCLES;
        if (argc > 4) ip = argv[4];
        if (argc > 5) port = atoi(argv[5]);
        return run_stress(ip, port, threads, cycles);
    }
    if (argc > 1) ip = argv[1];
    if (argc > 2) port = atoi(argv[2]);
    return interactive(ip, port);
}
