# High-Concurrency Bank Network Service System

A C/Linux final project demonstrating multi-threaded client stress testing, a prefork multi-process server, POSIX shared memory IPC, process-shared locking, a custom TCP application protocol, CRC32 integrity checking, authentication, timeout handling, heartbeat, graceful shutdown, and a reusable static library.

## 1. Requirement Mapping

| Course requirement | Implementation |
|---|---|
| Multi-threaded client | `pthread`, 100+ stress-test threads |
| 100 concurrent connections | `bank_client --stress 100 ...` with a barrier release |
| Latency / Throughput | average/min/max RTT and requests/second |
| Multi-process server | prefork Master + Worker process pool |
| IPC | POSIX shared memory (`shm_open`, `mmap`) |
| Synchronization | `PTHREAD_PROCESS_SHARED` mutexes |
| Custom protocol | binary Bank Protocol over raw TCP; no HTTP/WebSocket |
| Header + Body | fixed binary header plus opcode-specific payload |
| Shared library module | `lib/libbanknet.a` |
| Security | CRC32 integrity + LOGIN authentication |
| Reliability | heartbeat, socket timeouts, SIGINT/SIGTERM graceful shutdown |
| Build system | `Makefile` |
| GitHub | upload this project folder to the team repository |
| Team contribution | fill in the section at the bottom before submission |

## 2. Architecture

```text
100+ pthread Clients
        |
        | TCP + Custom Bank Protocol
        v
+-----------------------+
| Prefork Server Master |
+-----------+-----------+
            |
      shared listen socket
            |
   +--------+--------+--------+
   v        v        v        v
 Worker1  Worker2  Worker3  WorkerN
   |        |        |        |
   +--------+--------+--------+
            |
            v
   POSIX Shared Memory
   - Account table
   - Total requests
   - Success / failure counts
            |
   process-shared mutexes
```

Client and server both link against:

```text
libbanknet.a
  - socket_wrapper.c
  - protocol.c
  - crc32.c
  - logger.c
```

## 3. Custom Bank Protocol

All multibyte integer fields use **network byte order**.

### Header (20 bytes)

| Field | Size | Meaning |
|---|---:|---|
| Packet Length | 4 | header + body bytes |
| Version | 2 | protocol version |
| OpCode | 2 | operation code |
| Request ID | 4 | request/response correlation |
| Body Length | 4 | payload bytes |
| CRC32 | 4 | CRC32 of header with CRC=0 plus body |

### Opcodes

| Opcode | Operation |
|---:|---|
| `0x0001` | LOGIN |
| `0x0002` | DEPOSIT |
| `0x0003` | WITHDRAW |
| `0x0004` | BALANCE |
| `0x0005` | TRANSFER |
| `0x0006` | HEARTBEAT |
| `0x0007` | LOGOUT |
| `0x8000` | RESPONSE |

### Payloads

- LOGIN: account ID + password
- DEPOSIT/WITHDRAW: amount in integer cents
- TRANSFER: target account ID + amount in cents
- BALANCE/HEARTBEAT/LOGOUT: no request body
- RESPONSE: status + current balance + message

## 4. Concurrency and Data Consistency

The server starts a fixed prefork worker pool. Workers inherit the listening socket and accept client connections independently.

Account data is stored in POSIX shared memory so every worker sees the same state. Each account has a `PTHREAD_PROCESS_SHARED` mutex. DEPOSIT and WITHDRAW lock the target account before changing the balance.

TRANSFER locks two accounts in ascending Account ID order. This deterministic order prevents deadlock when two workers execute A->B and B->A simultaneously.

The stress test intentionally performs a +100 cent deposit followed by a -100 cent withdrawal on the same account from every connection. Therefore, after a successful stress run, the account balance should remain unchanged even under concurrent access.

## 5. Security

### CRC32 integrity

Each packet contains a CRC32. The receiver recalculates it before parsing business data. A mismatch causes packet rejection.

### Login authentication

A connection must successfully LOGIN before DEPOSIT, WITHDRAW, BALANCE, or TRANSFER is accepted.

Demo accounts:

```text
1001 / pw1001
1002 / pw1002
...
1008 / pw1008
```

> The passwords are deliberately simple for classroom demonstration. This is not production banking security.

## 6. Reliability

- `HEARTBEAT` checks that the connection and service are alive.
- Socket receive/send timeouts prevent a stalled peer from blocking a worker forever.
- Master handles `SIGINT` and `SIGTERM`.
- The signal handler only sets a stop flag and closes the listening descriptor.
- Master terminates and `waitpid()`s workers, then destroys process-shared mutexes, calls `munmap()`, and `shm_unlink()`s the shared-memory object.

## 7. Build

Ubuntu/Debian prerequisites:

```bash
sudo apt update
sudo apt install build-essential
```

Compile everything:

```bash
make
```

Generated files:

```text
build/bank_server
build/bank_client
lib/libbanknet.a
```

Clean:

```bash
make clean
```

## 8. Run Server

Syntax:

```bash
./build/bank_server [port] [worker_count]
```

Example:

```bash
./build/bank_server 9090 8
```

Stop safely with:

```text
Ctrl+C
```

The shutdown log prints total/success/failure request counts and confirms IPC cleanup.

## 9. Interactive Client

```bash
./build/bank_client 127.0.0.1 9090
```

Example commands:

```text
balance
deposit 500
withdraw 200
transfer 1002 300
heartbeat
quit
```

Amounts are expressed in **cents** to avoid floating-point money errors.

## 10. 100-Connection Stress Test

Syntax:

```bash
./build/bank_client --stress THREADS CYCLES SERVER_IP PORT
```

Required course demonstration:

```bash
./build/bank_client --stress 100 10 127.0.0.1 9090
```

The client prints:

- concurrent connection count
- measured requests
- success/failure counts
- elapsed time
- average latency
- minimum/maximum latency
- throughput in requests/second

An automated local demonstration is also included:

```bash
make test
```

Authentication-failure evidence can be generated with:

```bash
make security-test
```

## 11. Suggested Runtime Screenshots for the Report

1. `make` compiling the project and producing `libbanknet.a`.
2. Server startup showing prefork worker count.
3. `ps -ef | grep bank_server` showing one master plus multiple workers.
4. Interactive LOGIN + BALANCE + DEPOSIT/WITHDRAW/TRANSFER.
5. 100-connection stress-test result with latency and throughput.
6. `Ctrl+C` graceful shutdown output showing request statistics and IPC cleanup.
7. Optional: `ls -l lib/libbanknet.a` proving static-library creation.
8. Optional race-condition comparison if you prepare a deliberately unlocked teaching branch.

## 12. Project Layout

```text
bank_network_system/
├── client/
│   └── client.c
├── server/
│   ├── server.c
│   └── bank.c
├── include/
│   ├── bank.h
│   ├── crc32.h
│   ├── logger.h
│   ├── protocol.h
│   └── socket_wrapper.h
├── src/
│   ├── crc32.c
│   ├── logger.c
│   ├── protocol.c
│   └── socket_wrapper.c
├── tests/
│   └── run_demo.sh
├── lib/
│   └── libbanknet.a       # generated by make
├── build/                 # generated binaries/objects
├── Makefile
└── README.md
```
## 13. Team Contribution

This project is developed by two members, with responsibilities divided between Server-side and Client-side development.

| Technical Area | Server Developer | Client Developer |
|---|:---:|:---:|
| Multi-Process | ✓ | |
| Prefork | ✓ | |
| fork() | ✓ | |
| IPC | ✓ | |
| Shared Memory | ✓ | |
| Mutex | ✓ | |
| Race Condition | ✓ | |
| Deadlock | ✓ | |
| Multi-Thread | | ✓ |
| Barrier | | ✓ |
| Custom Protocol | | ✓ |
| CRC32 | | ✓ |
| Stress Test | | ✓ |
| Latency | | ✓ |
| Throughput | | ✓ |

### Server Developer

Responsible for the Server-side architecture, including Multi-Process design, Prefork workers, IPC, POSIX Shared Memory, Mutex synchronization, Race Condition handling, and Deadlock prevention.

### Client Developer

Responsible for the Client-side architecture, including Multi-Thread stress testing, Barrier synchronization, Custom Protocol, CRC32, Latency measurement, and Throughput statistics.

## 14. Submission Checklist

- [ ] GitHub repository contains all source files.
- [ ] `make` succeeds on a clean machine.
- [ ] `libbanknet.a` is generated.
- [ ] Server visibly runs multiple processes.
- [ ] At least 100 concurrent client connections are demonstrated.
- [ ] Custom protocol format is documented.
- [ ] CRC32/login security evidence is included.
- [ ] Reliability evidence is included.
- [ ] Latency/throughput results are captured.
- [ ] README lists individual contributions.
- [ ] Runtime screenshots are included in the final report.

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
