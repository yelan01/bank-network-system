
## Deadlock Demonstration

The production `bank_transfer()` already prevents A->B / B->A deadlock by locking accounts in ascending Account ID order. A separate teaching program demonstrates both the failure and the fix without weakening production code.

Run:

```bash
make deadlock-test
```

The first phase deliberately uses opposite lock order:

```text
Process A: lock 1001 -> wait for 1002
Process B: lock 1002 -> wait for 1001
```

This creates circular wait. The demo uses `pthread_mutex_timedlock()` so it reports `DEADLOCK DETECTED` instead of hanging forever.

The second phase applies the same rule used by the real server:

```text
A->B: lock 1001 -> lock 1002
B->A: lock 1001 -> lock 1002
```

Both processes then complete successfully.

See `docs/DEADLOCK_DEMO.txt` for the report explanation.
