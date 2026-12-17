#define _POSIX_C_SOURCE 200809L
// bank.h：銀行帳戶、Shared Memory、Deposit/Withdraw/Transfer 函式。
#include "bank.h"
// protocol.h：Opcode、Header、Body、封包收送。
#include "protocol.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int init_pshared_mutex(pthread_mutex_t *m) {
    pthread_mutexattr_t a;
    if (pthread_mutexattr_init(&a) != 0) return -1;
    if (pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED) != 0) {
        pthread_mutexattr_destroy(&a); return -1;
    }
    int rc = pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
    return rc == 0 ? 0 : -1;
}

int bank_shared_create(bank_shared_t **out) {
    shm_unlink(BANK_SHM_NAME); /* remove stale object from abnormal previous run */
    int fd = shm_open(BANK_SHM_NAME, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) return -1;
    if (ftruncate(fd, sizeof(bank_shared_t)) < 0) { close(fd); shm_unlink(BANK_SHM_NAME); return -1; }
    bank_shared_t *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (s == MAP_FAILED) { shm_unlink(BANK_SHM_NAME); return -1; }
    memset(s, 0, sizeof(*s));
    if (init_pshared_mutex(&s->stats_lock) < 0) { munmap(s, sizeof(*s)); shm_unlink(BANK_SHM_NAME); return -1; }

    for (int i = 0; i < BANK_ACCOUNT_COUNT; ++i) {
        s->accounts[i].account_id = 1001u + (uint32_t)i;
        snprintf(s->accounts[i].password, sizeof(s->accounts[i].password), "pw%u", 1001u + (uint32_t)i);
        s->accounts[i].balance_cents = 1000000 + (int64_t)i * 250000; /* $10,000 + */
        if (init_pshared_mutex(&s->accounts[i].lock) < 0) return -1;
    }
    *out = s;
    return 0;
}

void bank_shared_destroy(bank_shared_t *s) {
    if (!s) return;
    for (int i = 0; i < BANK_ACCOUNT_COUNT; ++i) pthread_mutex_destroy(&s->accounts[i].lock);
    pthread_mutex_destroy(&s->stats_lock);
    munmap(s, sizeof(*s));
    shm_unlink(BANK_SHM_NAME);
}

bank_account_t *bank_find_account(bank_shared_t *s, uint32_t id) {
    for (int i = 0; i < BANK_ACCOUNT_COUNT; ++i)
        if (s->accounts[i].account_id == id) return &s->accounts[i];
    return NULL;
}

int bank_authenticate(bank_shared_t *s, uint32_t id, const char *password) {
    bank_account_t *a = bank_find_account(s, id);
    if (!a) return 0;
    return strncmp(a->password, password, sizeof(a->password)) == 0;
}

int bank_deposit(bank_shared_t *s, uint32_t id, int64_t cents, int64_t *bal) {
    if (cents <= 0) return ST_BAD_REQUEST;
    bank_account_t *a = bank_find_account(s, id);
    if (!a) return ST_ACCOUNT_NOT_FOUND;
    pthread_mutex_lock(&a->lock);
    a->balance_cents += cents;
    *bal = a->balance_cents;
    pthread_mutex_unlock(&a->lock);
    return ST_OK;
}

int bank_withdraw(bank_shared_t *s, uint32_t id, int64_t cents, int64_t *bal) {
    if (cents <= 0) return ST_BAD_REQUEST;
    bank_account_t *a = bank_find_account(s, id);
    if (!a) return ST_ACCOUNT_NOT_FOUND;
    pthread_mutex_lock(&a->lock);
    int rc = ST_OK;
    if (a->balance_cents < cents) rc = ST_INSUFFICIENT_FUNDS;
    else a->balance_cents -= cents;
    *bal = a->balance_cents;
    pthread_mutex_unlock(&a->lock);
    return rc;
}

int bank_balance(bank_shared_t *s, uint32_t id, int64_t *bal) {
    bank_account_t *a = bank_find_account(s, id);
    if (!a) return ST_ACCOUNT_NOT_FOUND;
    pthread_mutex_lock(&a->lock);
    *bal = a->balance_cents;
    pthread_mutex_unlock(&a->lock);
    return ST_OK;
}

int bank_transfer(bank_shared_t *s, uint32_t from, uint32_t to, int64_t cents, int64_t *bal) {
    if (cents <= 0 || from == to) return ST_BAD_REQUEST;
    bank_account_t *src = bank_find_account(s, from);
    bank_account_t *dst = bank_find_account(s, to);
    if (!src || !dst) return ST_ACCOUNT_NOT_FOUND;

    /* Global deterministic lock order prevents A->B / B->A deadlock. */
    bank_account_t *first = src->account_id < dst->account_id ? src : dst;
    bank_account_t *second = src->account_id < dst->account_id ? dst : src;
    pthread_mutex_lock(&first->lock);
    pthread_mutex_lock(&second->lock);
    int rc = ST_OK;
    if (src->balance_cents < cents) rc = ST_INSUFFICIENT_FUNDS;
    else { src->balance_cents -= cents; dst->balance_cents += cents; }
    *bal = src->balance_cents;
    pthread_mutex_unlock(&second->lock);
    pthread_mutex_unlock(&first->lock);
    return rc;
}

void bank_record_result(bank_shared_t *s, int success) {
    pthread_mutex_lock(&s->stats_lock);
    ++s->total_requests;
    if (success) ++s->success_count; else ++s->failure_count;
    pthread_mutex_unlock(&s->stats_lock);
}
