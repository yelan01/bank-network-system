#ifndef BANK_H
#define BANK_H

#include <pthread.h>
#include <stdint.h>

#define BANK_SHM_NAME "/bank_network_system_shm_v1"
#define BANK_ACCOUNT_COUNT 8

typedef struct {
    uint32_t account_id;
    char password[32];
    int64_t balance_cents;
    pthread_mutex_t lock;
} bank_account_t;

typedef struct {
    pthread_mutex_t stats_lock;
    uint64_t total_requests;
    uint64_t success_count;
    uint64_t failure_count;
    bank_account_t accounts[BANK_ACCOUNT_COUNT];
} bank_shared_t;

int bank_shared_create(bank_shared_t **out);
void bank_shared_destroy(bank_shared_t *shared);
bank_account_t *bank_find_account(bank_shared_t *shared, uint32_t id);
int bank_authenticate(bank_shared_t *shared, uint32_t id, const char *password);
int bank_deposit(bank_shared_t *shared, uint32_t id, int64_t cents, int64_t *new_balance);
int bank_withdraw(bank_shared_t *shared, uint32_t id, int64_t cents, int64_t *new_balance);
int bank_balance(bank_shared_t *shared, uint32_t id, int64_t *balance);
int bank_transfer(bank_shared_t *shared, uint32_t from, uint32_t to,
                  int64_t cents, int64_t *new_balance);
void bank_record_result(bank_shared_t *shared, int success);

#endif
