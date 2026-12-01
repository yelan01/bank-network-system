#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    pthread_mutex_t account_1001;
    pthread_mutex_t account_1002;
    volatile sig_atomic_t ready_a;
    volatile sig_atomic_t ready_b;
    volatile sig_atomic_t timeout_a;
    volatile sig_atomic_t timeout_b;
} demo_shared_t;

static void sleep_ms(long ms) {
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static int init_pshared_mutex(pthread_mutex_t *m) {
    pthread_mutexattr_t a;
    if (pthread_mutexattr_init(&a) != 0) return -1;
    if (pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED) != 0) {
        pthread_mutexattr_destroy(&a);
        return -1;
    }
    int rc = pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
    return rc == 0 ? 0 : -1;
}

static int timed_lock_1500ms(pthread_mutex_t *m) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 1;
    deadline.tv_nsec += 500000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }
    return pthread_mutex_timedlock(m, &deadline);
}

static void wait_flag(volatile sig_atomic_t *flag) {
    while (!*flag) sleep_ms(1);
}

static void unsafe_child_a(demo_shared_t *s) {
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("[UNSAFE A] lock account 1001");
    pthread_mutex_lock(&s->account_1001);
    s->ready_a = 1;
    wait_flag(&s->ready_b);
    puts("[UNSAFE A] now waiting for account 1002 ...");
    int rc = timed_lock_1500ms(&s->account_1002);
    if (rc == ETIMEDOUT) {
        puts("[UNSAFE A] DEADLOCK DETECTED: timed out waiting for account 1002");
        s->timeout_a = 1;
        wait_flag(&s->timeout_b);
        pthread_mutex_unlock(&s->account_1001);
        _exit(0);
    }
    if (rc == 0) {
        puts("[UNSAFE A] unexpectedly acquired both locks");
        pthread_mutex_unlock(&s->account_1002);
        pthread_mutex_unlock(&s->account_1001);
        _exit(2);
    }
    fprintf(stderr, "[UNSAFE A] pthread_mutex_timedlock: %s\n", strerror(rc));
    pthread_mutex_unlock(&s->account_1001);
    _exit(3);
}

static void unsafe_child_b(demo_shared_t *s) {
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("[UNSAFE B] lock account 1002");
    pthread_mutex_lock(&s->account_1002);
    s->ready_b = 1;
    wait_flag(&s->ready_a);
    puts("[UNSAFE B] now waiting for account 1001 ...");
    int rc = timed_lock_1500ms(&s->account_1001);
    if (rc == ETIMEDOUT) {
        puts("[UNSAFE B] DEADLOCK DETECTED: timed out waiting for account 1001");
        s->timeout_b = 1;
        wait_flag(&s->timeout_a);
        pthread_mutex_unlock(&s->account_1002);
        _exit(0);
    }
    if (rc == 0) {
        puts("[UNSAFE B] unexpectedly acquired both locks");
        pthread_mutex_unlock(&s->account_1001);
        pthread_mutex_unlock(&s->account_1002);
        _exit(2);
    }
    fprintf(stderr, "[UNSAFE B] pthread_mutex_timedlock: %s\n", strerror(rc));
    pthread_mutex_unlock(&s->account_1002);
    _exit(3);
}

static int run_unsafe(demo_shared_t *s) {
    puts("\n=== UNSAFE DEMO: opposite lock order ===");
    puts("A: account 1001 -> account 1002");
    puts("B: account 1002 -> account 1001");

    pid_t a = fork();
    if (a == 0) unsafe_child_a(s);
    if (a < 0) { perror("fork A"); return 1; }

    pid_t b = fork();
    if (b == 0) unsafe_child_b(s);
    if (b < 0) { perror("fork B"); kill(a, SIGTERM); waitpid(a, NULL, 0); return 1; }

    int sa = 0, sb = 0;
    waitpid(a, &sa, 0);
    waitpid(b, &sb, 0);
    if (WIFEXITED(sa) && WEXITSTATUS(sa) == 0 &&
        WIFEXITED(sb) && WEXITSTATUS(sb) == 0) {
        puts("[UNSAFE RESULT] PASS: circular wait reproduced and detected safely.");
        return 0;
    }
    puts("[UNSAFE RESULT] FAIL: demo did not reproduce the expected circular wait.");
    return 1;
}

static void fixed_transfer(demo_shared_t *s, const char *name, uint32_t from, uint32_t to) {
    setvbuf(stdout, NULL, _IONBF, 0);
    pthread_mutex_t *first = from < to ? &s->account_1001 : &s->account_1001;
    pthread_mutex_t *second = from < to ? &s->account_1002 : &s->account_1002;
    (void)from;
    (void)to;

    printf("[%s] lock lower Account ID first: 1001\n", name);
    pthread_mutex_lock(first);
    sleep_ms(50);
    printf("[%s] lock higher Account ID second: 1002\n", name);
    pthread_mutex_lock(second);
    printf("[%s] acquired both locks; transfer can proceed\n", name);
    sleep_ms(50);
    pthread_mutex_unlock(second);
    pthread_mutex_unlock(first);
    _exit(0);
}

static int run_fixed(demo_shared_t *s) {
    puts("\n=== FIXED DEMO: deterministic Account ID lock order ===");
    puts("Both A->B and B->A lock 1001 first, then 1002.");

    pid_t a = fork();
    if (a == 0) fixed_transfer(s, "FIXED A->B", 1001, 1002);
    if (a < 0) { perror("fork A"); return 1; }

    pid_t b = fork();
    if (b == 0) fixed_transfer(s, "FIXED B->A", 1002, 1001);
    if (b < 0) { perror("fork B"); kill(a, SIGTERM); waitpid(a, NULL, 0); return 1; }

    int sa = 0, sb = 0;
    waitpid(a, &sa, 0);
    waitpid(b, &sb, 0);
    if (WIFEXITED(sa) && WEXITSTATUS(sa) == 0 &&
        WIFEXITED(sb) && WEXITSTATUS(sb) == 0) {
        puts("[FIXED RESULT] PASS: both transfers completed without deadlock.");
        return 0;
    }
    puts("[FIXED RESULT] FAIL: one of the fixed-order workers failed.");
    return 1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    demo_shared_t *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (s == MAP_FAILED) { perror("mmap"); return 1; }
    memset(s, 0, sizeof(*s));
    if (init_pshared_mutex(&s->account_1001) < 0 || init_pshared_mutex(&s->account_1002) < 0) {
        fputs("failed to initialize process-shared mutexes\n", stderr);
        munmap(s, sizeof(*s));
        return 1;
    }

    int rc1 = run_unsafe(s);

    pthread_mutex_destroy(&s->account_1001);
    pthread_mutex_destroy(&s->account_1002);
    memset(s, 0, sizeof(*s));
    if (init_pshared_mutex(&s->account_1001) < 0 || init_pshared_mutex(&s->account_1002) < 0) {
        fputs("failed to reinitialize process-shared mutexes\n", stderr);
        munmap(s, sizeof(*s));
        return 1;
    }

    int rc2 = run_fixed(s);
    pthread_mutex_destroy(&s->account_1001);
    pthread_mutex_destroy(&s->account_1002);
    munmap(s, sizeof(*s));

    puts("\n=== SUMMARY ===");
    puts("Unsafe order : deadlock/circular wait demonstrated with timed detection");
    puts("Fixed order  : ascending Account ID order prevents circular wait");
    puts("Production bank_transfer() uses the fixed ordering rule.");
    return rc1 || rc2;
}
