#ifndef BANK_PROTOCOL_H
#define BANK_PROTOCOL_H

#include <stdint.h>
#include <stddef.h>

#define BANK_PROTOCOL_VERSION 1
#define BANK_MAX_BODY 1024

/* Custom application protocol opcodes */
enum bank_opcode {
    OP_LOGIN = 0x0001,
    OP_DEPOSIT = 0x0002,
    OP_WITHDRAW = 0x0003,
    OP_BALANCE = 0x0004,
    OP_TRANSFER = 0x0005,
    OP_HEARTBEAT = 0x0006,
    OP_LOGOUT = 0x0007,
    OP_RESPONSE = 0x8000
};

enum bank_status {
    ST_OK = 0,
    ST_BAD_REQUEST = 1,
    ST_AUTH_FAILED = 2,
    ST_NOT_AUTHENTICATED = 3,
    ST_ACCOUNT_NOT_FOUND = 4,
    ST_INSUFFICIENT_FUNDS = 5,
    ST_CRC_ERROR = 6,
    ST_INTERNAL_ERROR = 7
};

/* Wire structures. Every multibyte field is transmitted in network byte order. */
#pragma pack(push, 1)
typedef struct {
    uint32_t packet_len;   /* header + body */
    uint16_t version;
    uint16_t opcode;
    uint32_t request_id;
    uint32_t body_len;
    uint32_t crc32;        /* CRC32(header with crc32=0 + body) */
} bank_header_t;

typedef struct {
    uint32_t account_id;
    char password[32];
} login_body_t;

typedef struct {
    int64_t amount_cents;
} amount_body_t;

typedef struct {
    uint32_t target_account_id;
    int64_t amount_cents;
} transfer_body_t;

typedef struct {
    uint32_t status;
    int64_t balance_cents;
    char message[96];
} response_body_t;
#pragma pack(pop)

int protocol_send_packet(int fd, uint16_t opcode, uint32_t request_id,
                         const void *body, uint32_t body_len);
int protocol_recv_packet(int fd, bank_header_t *host_header,
                         uint8_t *body, size_t body_capacity);
uint32_t protocol_compute_crc(const bank_header_t *host_header,
                              const void *body, uint32_t body_len);

#endif
