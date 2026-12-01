#define _POSIX_C_SOURCE 200809L
#include "bank.h"
#include "logger.h"
#include "protocol.h"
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
#define DEFAULT_WORKERS 4
#define MAX_WORKERS 32
#define IO_TIMEOUT_SEC 10

static volatile sig_atomic_t g_stop = 0;
static int g_listen_fd = -1;

static uint64_t ntohll_local(uint64_t x) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return ((uint64_t)ntohl((uint32_t)(x & 0xffffffffULL)) << 32) | ntohl((uint32_t)(x >> 32));
#else
    return x;
#endif
}
static uint64_t htonll_local(uint64_t x) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return ((uint64_t)htonl((uint32_t)(x & 0xffffffffULL)) << 32) | htonl((uint32_t)(x >> 32));
#else
    return x;
#endif
}

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
    if (g_listen_fd >= 0) close(g_listen_fd); /* close() is async-signal-safe */
}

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

static int send_response(int fd, uint32_t req, int st, int64_t bal, const char *msg) {
    response_body_t r;
    memset(&r, 0, sizeof(r));
    r.status = htonl((uint32_t)st);
    r.balance_cents = (int64_t)htonll_local((uint64_t)bal);
    snprintf(r.message, sizeof(r.message), "%s", msg ? msg : status_text(st));
    return protocol_send_packet(fd, OP_RESPONSE, req, &r, sizeof(r));
}

static void handle_client(int fd, bank_shared_t *shared) {
    uint8_t body[BANK_MAX_BODY];
    bank_header_t h;
    uint32_t auth_id = 0;
    for (;;) {
        int pr = protocol_recv_packet(fd, &h, body, sizeof(body));
        if (pr == 0) break;
        if (pr < 0) {
            if (pr == -3) {
                bank_record_result(shared, 0);
                send_response(fd, 0, ST_CRC_ERROR, 0, "CRC mismatch");
            }
            break;
        }

        int st = ST_OK;
        int64_t bal = 0;
        switch (h.opcode) {
            case OP_LOGIN: {
                if (h.body_len != sizeof(login_body_t)) { st = ST_BAD_REQUEST; break; }
                login_body_t req; memcpy(&req, body, sizeof(req));
                uint32_t id = ntohl(req.account_id);
                req.password[sizeof(req.password)-1] = '\0';
                if (bank_authenticate(shared, id, req.password)) auth_id = id;
                else st = ST_AUTH_FAILED;
                break;
            }
            case OP_DEPOSIT: {
                if (!auth_id) { st = ST_NOT_AUTHENTICATED; break; }
                if (h.body_len != sizeof(amount_body_t)) { st = ST_BAD_REQUEST; break; }
                amount_body_t req; memcpy(&req, body, sizeof(req));
                int64_t cents = (int64_t)ntohll_local((uint64_t)req.amount_cents);
                st = bank_deposit(shared, auth_id, cents, &bal);
                break;
            }
            case OP_WITHDRAW: {
                if (!auth_id) { st = ST_NOT_AUTHENTICATED; break; }
                if (h.body_len != sizeof(amount_body_t)) { st = ST_BAD_REQUEST; break; }
                amount_body_t req; memcpy(&req, body, sizeof(req));
                int64_t cents = (int64_t)ntohll_local((uint64_t)req.amount_cents);
                st = bank_withdraw(shared, auth_id, cents, &bal);
                break;
            }
            case OP_BALANCE:
                if (!auth_id) st = ST_NOT_AUTHENTICATED;
                else st = bank_balance(shared, auth_id, &bal);
                break;
            case OP_TRANSFER: {
                if (!auth_id) { st = ST_NOT_AUTHENTICATED; break; }
                if (h.body_len != sizeof(transfer_body_t)) { st = ST_BAD_REQUEST; break; }
                transfer_body_t req; memcpy(&req, body, sizeof(req));
                uint32_t target = ntohl(req.target_account_id);
                int64_t cents = (int64_t)ntohll_local((uint64_t)req.amount_cents);
                st = bank_transfer(shared, auth_id, target, cents, &bal);
                break;
            }
            case OP_HEARTBEAT:
                st = ST_OK;
                break;
            case OP_LOGOUT:
                auth_id = 0;
                st = ST_OK;
                break;
            default:
                st = ST_BAD_REQUEST;
        }
        bank_record_result(shared, st == ST_OK);
        if (send_response(fd, h.request_id, st, bal, status_text(st)) < 0) break;
    }
}

static void worker_loop(int listen_fd, bank_shared_t *shared) {
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    for (;;) {
        if (g_stop) break;
        int cfd = accept(listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            if (g_stop || errno == EBADF || errno == EINVAL) break;
            continue;
        }
        socket_set_timeouts(cfd, IO_TIMEOUT_SEC);
        handle_client(cfd, shared);
        close(cfd);
    }
    _exit(0);
}

int main(int argc, char **argv) {
    int port = argc > 1 ? atoi(argv[1]) : DEFAULT_PORT;
    int workers = argc > 2 ? atoi(argv[2]) : DEFAULT_WORKERS;
    if (workers < 1 || workers > MAX_WORKERS) workers = DEFAULT_WORKERS;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    bank_shared_t *shared = NULL;
    if (bank_shared_create(&shared) < 0) { perror("bank_shared_create"); return 1; }
    g_listen_fd = tcp_listen("0.0.0.0", port, 256);
    if (g_listen_fd < 0) { perror("tcp_listen"); bank_shared_destroy(shared); return 1; }

    pid_t pids[MAX_WORKERS];
    memset(pids, 0, sizeof(pids));
    for (int i = 0; i < workers; ++i) {
        pid_t p = fork();
        if (p == 0) worker_loop(g_listen_fd, shared);
        if (p < 0) { perror("fork"); g_stop = 1; workers = i; break; }
        pids[i] = p;
    }
    log_info("Bank server listening on port %d with %d prefork workers", port, workers);
    log_info("Demo accounts: 1001/pw1001 ... 1008/pw1008");

    while (!g_stop) pause();
    log_info("Graceful shutdown started");
    if (g_listen_fd >= 0) { close(g_listen_fd); g_listen_fd = -1; }
    for (int i = 0; i < workers; ++i) if (pids[i] > 0) kill(pids[i], SIGTERM);
    for (int i = 0; i < workers; ++i) if (pids[i] > 0) waitpid(pids[i], NULL, 0);

    log_info("requests=%llu success=%llu failure=%llu",
             (unsigned long long)shared->total_requests,
             (unsigned long long)shared->success_count,
             (unsigned long long)shared->failure_count);
    bank_shared_destroy(shared);
    log_info("Shared memory and locks released; shutdown complete");
    return 0;
}
