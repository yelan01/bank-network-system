#include "protocol.h"
#include "crc32.h"
#include "socket_wrapper.h"
#include <arpa/inet.h>
#include <string.h>

uint32_t protocol_compute_crc(const bank_header_t *h, const void *body, uint32_t body_len) {
    bank_header_t wire;
    wire.packet_len = htonl(h->packet_len);
    wire.version = htons(h->version);
    wire.opcode = htons(h->opcode);
    wire.request_id = htonl(h->request_id);
    wire.body_len = htonl(h->body_len);
    wire.crc32 = 0;
    uint32_t crc = crc32_compute(&wire, sizeof(wire));
    if (body && body_len) crc = crc32_update(crc, body, body_len);
    return crc;
}

int protocol_send_packet(int fd, uint16_t opcode, uint32_t request_id,
                         const void *body, uint32_t body_len) {
    if (body_len > BANK_MAX_BODY) return -1;
    bank_header_t host = {
        .packet_len = (uint32_t)sizeof(bank_header_t) + body_len,
        .version = BANK_PROTOCOL_VERSION,
        .opcode = opcode,
        .request_id = request_id,
        .body_len = body_len,
        .crc32 = 0
    };
    host.crc32 = protocol_compute_crc(&host, body, body_len);
    bank_header_t wire;
    wire.packet_len = htonl(host.packet_len);
    wire.version = htons(host.version);
    wire.opcode = htons(host.opcode);
    wire.request_id = htonl(host.request_id);
    wire.body_len = htonl(host.body_len);
    wire.crc32 = htonl(host.crc32);
    uint8_t packet[sizeof(bank_header_t) + BANK_MAX_BODY];
    memcpy(packet, &wire, sizeof(wire));
    if (body_len) memcpy(packet + sizeof(wire), body, body_len);
    return send_all(fd, packet, (int)(sizeof(wire) + body_len));
}

int protocol_recv_packet(int fd, bank_header_t *host, uint8_t *body, size_t cap) {
    bank_header_t wire;
    int rc = recv_all(fd, &wire, sizeof(wire));
    if (rc <= 0) return rc;
    host->packet_len = ntohl(wire.packet_len);
    host->version = ntohs(wire.version);
    host->opcode = ntohs(wire.opcode);
    host->request_id = ntohl(wire.request_id);
    host->body_len = ntohl(wire.body_len);
    host->crc32 = ntohl(wire.crc32);
    if (host->version != BANK_PROTOCOL_VERSION || host->body_len > BANK_MAX_BODY ||
        host->body_len > cap || host->packet_len != sizeof(bank_header_t) + host->body_len)
        return -2;
    if (host->body_len) {
        rc = recv_all(fd, body, (int)host->body_len);
        if (rc <= 0) return rc;
    }
    uint32_t got_crc = host->crc32;
    uint32_t expected = protocol_compute_crc(host, body, host->body_len);
    if (got_crc != expected) return -3;
    return 1;
}

