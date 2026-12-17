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

// init_pshared_mutex：建立「可以跨 Process 使用」的 Mutex。
//
// 一般 pthread mutex 通常只保護同一個 Process 裡的 Threads。
// 但這個專案是 Prefork：Worker 彼此是不同 Process。
// 所以一定要加 PTHREAD_PROCESS_SHARED。
static int init_pshared_mutex(pthread_mutex_t *m) {
    pthread_mutexattr_t a;
    // 初始化屬性。失敗回 -1。
    if (pthread_mutexattr_init(&a) != 0) return -1;
    // 關鍵：設定成 PTHREAD_PROCESS_SHARED。
    // 這樣放在 Shared Memory 裡的 Mutex 才能被不同 Worker Process 共用。
    if (pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED) != 0) {
        pthread_mutexattr_destroy(&a); return -1;
    }
    // 真正建立 Mutex。
    int rc = pthread_mutex_init(m, &a);
    // 屬性用完就清掉。
    pthread_mutexattr_destroy(&a);
    // pthread_mutex_init 成功回 0，所以這裡轉成自己的 0 / -1。
    return rc == 0 ? 0 : -1;
}

// bank_shared_create：建立整個銀行共用資料區。
// 這裡就是作業要求的 IPC：POSIX Shared Memory。
int bank_shared_create(bank_shared_t **out) {
    // 如果上一次 Server 異常關閉，可能留下舊 Shared Memory。
    // 先嘗試 unlink 舊名字，避免 O_EXCL 建立時失敗。
    shm_unlink(BANK_SHM_NAME);     
    
    // shm_open：建立 POSIX Shared Memory Object。
    // O_CREAT：不存在就建立
    // O_EXCL ：要求必須是新建立的
    // O_RDWR ：可讀可寫
    // 0600   ：只有目前使用者可讀寫
    int fd = shm_open(BANK_SHM_NAME, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) return -1;
    // 新 Shared Memory 一開始大小不是 bank_shared_t 那麼大。
    // ftruncate() 把它調整成整個 bank_shared_t 的大小。
    if (ftruncate(fd, sizeof(bank_shared_t)) < 0) { close(fd); shm_unlink(BANK_SHM_NAME); return -1; }
    // mmap：把 Shared Memory 映射到目前 Process 的虛擬記憶體。
    // MAP_SHARED 是重點：對這塊記憶體的修改會被其他映射它的 Process 看見。
    bank_shared_t *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    // mmap 完後這個 fd 可以關掉，Mapping 還是存在。
    close(fd);
     // mmap 失敗。
    if (s == MAP_FAILED) { shm_unlink(BANK_SHM_NAME); return -1; }
    // 整塊 Shared Memory 先清成 0。
    memset(s, 0, sizeof(*s));
    // stats_lock：保護 total_requests / success / failure。
    // 因為很多 Worker 會同時更新統計。
    if (init_pshared_mutex(&s->stats_lock) < 0) { munmap(s, sizeof(*s)); shm_unlink(BANK_SHM_NAME); return -1; }
    // 建立 8 個 Demo Account。
    for (int i = 0; i < BANK_ACCOUNT_COUNT; ++i) {
        // Account ID：1001 ~ 1008。
        s->accounts[i].account_id = 1001u + (uint32_t)i;
        // Password：pw1001 ~ pw1008。
        snprintf(s->accounts[i].password, sizeof(s->accounts[i].password), "pw%u", 1001u + (uint32_t)i);
        // 餘額用 cents 存，不用 double。
        // Account 1001：1,000,000 cents = $10,000.00
        // 後面的帳戶每個再多 250,000 cents。
        s->accounts[i].balance_cents = 1000000 + (int64_t)i * 250000; 
        // 每個 Account 都有自己的一把 Process-shared Mutex。
        if (init_pshared_mutex(&s->accounts[i].lock) < 0) return -1;
    }
    // 把建立好的 Shared Memory 位址交回 caller。
    *out = s;
    return 0;
}

// bank_shared_destroy：Server 關機時清掉銀行共用資源。
void bank_shared_destroy(bank_shared_t *s) {
    if (!s) return;
    // 逐一銷毀 8 個 Account Mutex。
    for (int i = 0; i < BANK_ACCOUNT_COUNT; ++i) pthread_mutex_destroy(&s->accounts[i].lock);
    // 銷毀統計 Mutex。
    pthread_mutex_destroy(&s->stats_lock);
    
    // 取消這個 Process 的 Shared Memory Mapping。
    munmap(s, sizeof(*s));
    
    // 刪除 POSIX Shared Memory Object 名稱。
    shm_unlink(BANK_SHM_NAME);
}

// bank_find_account：用 Account ID 找帳戶。
// 找到 -> 回傳該 Account 的指標
// 找不到 -> NULL
bank_account_t *bank_find_account(bank_shared_t *s, uint32_t id) {
    for (int i = 0; i < BANK_ACCOUNT_COUNT; ++i)
        if (s->accounts[i].account_id == id) return &s->accounts[i];
    return NULL;
}

// bank_authenticate：檢查 Account ID + Password。
// 成功回 1，失敗回 0。
int bank_authenticate(bank_shared_t *s, uint32_t id, const char *password) {
    // 先找帳戶。
    bank_account_t *a = bank_find_account(s, id);
    // 帳戶不存在，當然驗證失敗。
    if (!a) return 0;
    // 密碼完全相同才回 true。
    return strncmp(a->password, password, sizeof(a->password)) == 0;
}

// bank_deposit：存款。
int bank_deposit(bank_shared_t *s, uint32_t id, int64_t cents, int64_t *bal) {
    // 不能存 0 或負數。
    if (cents <= 0) return ST_BAD_REQUEST;
    // 找帳戶。
    bank_account_t *a = bank_find_account(s, id);
    if (!a) return ST_ACCOUNT_NOT_FOUND;
    // 上鎖。
    // 從這裡開始，同一時間只有一個 Worker 可以修改這個 Account。
    pthread_mutex_lock(&a->lock);
    // 真正存款：Balance += Amount。
    a->balance_cents += cents;
    // 把新餘額交回 Server，之後會放進 Response。
    *bal = a->balance_cents;
    // 解鎖，讓其他 Worker 可以進來操作這個 Account。
    pthread_mutex_unlock(&a->lock);
    return ST_OK;
}

// bank_withdraw：提款。
int bank_withdraw(bank_shared_t *s, uint32_t id, int64_t cents, int64_t *bal) {
    // 不能提 0 或負數。
    if (cents <= 0) return ST_BAD_REQUEST;
    bank_account_t *a = bank_find_account(s, id);
    if (!a) return ST_ACCOUNT_NOT_FOUND;
    // 同樣先鎖住帳戶。
    pthread_mutex_lock(&a->lock);
    // 預設成功。
    int rc = ST_OK;
    // 餘額不夠，就不扣錢，回傳 Insufficient Funds。
    if (a->balance_cents < cents) rc = ST_INSUFFICIENT_FUNDS;
    // 餘額夠，才真的扣。
    else a->balance_cents -= cents;
    // 不管成功或失敗，都把目前 Balance 回去。
    *bal = a->balance_cents;
    pthread_mutex_unlock(&a->lock);
    return rc;
}

// bank_balance：查餘額。
// 雖然只是「讀」資料，仍然 lock，確保不會剛好撞上其他 Worker 修改中。
int bank_balance(bank_shared_t *s, uint32_t id, int64_t *bal) {
    bank_account_t *a = bank_find_account(s, id);
    if (!a) return ST_ACCOUNT_NOT_FOUND;
    pthread_mutex_lock(&a->lock);
    *bal = a->balance_cents;
    pthread_mutex_unlock(&a->lock);
    return ST_OK;
}

// bank_transfer：轉帳。
//
// 這裡比 Deposit / Withdraw 難，因為要同時碰兩個帳戶：
// Source + Destination。
// 所以要拿兩把 Lock，也因此會有 Deadlock 風險。
int bank_transfer(bank_shared_t *s, uint32_t from, uint32_t to, int64_t cents, int64_t *bal) {
    // 金額必須 > 0，而且不能自己轉給自己。
    if (cents <= 0 || from == to) return ST_BAD_REQUEST;
    // 找來源帳戶。
    bank_account_t *src = bank_find_account(s, from);
    // 找目的帳戶。
    bank_account_t *dst = bank_find_account(s, to);
    // 任一帳戶不存在就失敗。
    if (!src || !dst) return ST_ACCOUNT_NOT_FOUND;

     // ===== Deadlock Prevention 核心 =====
    //
    // 不管錢是 1001 -> 1002 還是 1002 -> 1001，
    // 永遠先鎖「Account ID 比較小的」，再鎖「比較大的」。
    //
    // 這樣所有 Worker 都遵守同一個 Lock Order，
    // 就不會形成：
    // A 拿 1001 等 1002
    // B 拿 1002 等 1001
    // 的 Circular Wait。
    bank_account_t *first = src->account_id < dst->account_id ? src : dst;
    bank_account_t *second = src->account_id < dst->account_id ? dst : src;
    // 先鎖小 ID。
    pthread_mutex_lock(&first->lock);
    // 再鎖大 ID。
    pthread_mutex_lock(&second->lock);
    int rc = ST_OK;
    // 來源帳戶餘額不足。
    if (src->balance_cents < cents) rc = ST_INSUFFICIENT_FUNDS;
    else { src->balance_cents -= cents; dst->balance_cents += cents; }
    // Response 回傳來源帳戶的新餘額。
    *bal = src->balance_cents;


    // 解鎖通常反過來：先解 second，再解 first。
    pthread_mutex_unlock(&second->lock);
    pthread_mutex_unlock(&first->lock);
    return rc;
}

// bank_record_result：記錄 Server 處理 Request 的總數、成功數、失敗數。
// 因為所有 Worker Process 都會呼叫它，必須用 stats_lock 保護。
void bank_record_result(bank_shared_t *s, int success) {
    pthread_mutex_lock(&s->stats_lock);
    // 不管成功失敗，Request 總數都 +1。
    ++s->total_requests;
    if (success) ++s->success_count; else ++s->failure_count;
    pthread_mutex_unlock(&s->stats_lock);
}
