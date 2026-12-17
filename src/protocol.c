// 這支檔案就是「我們自己定義的 Application Layer Protocol」。
// 沒有使用 HTTP，也沒有使用 WebSocket。
//
// 它負責：
// - 建 Header
// - 填 Packet Length / Version / Opcode / Request ID / Body Length
// - 算 CRC32
// - Host Byte Order <-> Network Byte Order
// - 把 Header + Body 完整送出去
// - 收 Header + Body
// - 檢查長度與 CRC32
#include "protocol.h"
#include "crc32.h"
#include "socket_wrapper.h"
#include <arpa/inet.h>
#include <string.h>

// protocol_compute_crc：計算一個封包的 CRC32。
//
// 非常重要：
// 不是 Header 算一個 CRC、Body 再算一個 CRC。
// 而是：
// 先算 Header
// -> 保留 CRC 狀態
// -> 接著把 Body 繼續算進去
// -> 最後得到唯一一個 32-bit CRC
uint32_t protocol_compute_crc(const bank_header_t *h, const void *body, uint32_t body_len) {
    // wire 是「準備按照網路上的 byte 順序」來計算的 Header。
    bank_header_t wire;
    // 4-byte Packet Length -> Network Byte Order。
    wire.packet_len = htonl(h->packet_len);
    // 2-byte Version -> Network Byte Order。
    wire.version = htons(h->version);
    // 2-byte Opcode -> Network Byte Order。
    wire.opcode = htons(h->opcode);
    // 4-byte Request ID -> Network Byte Order。
    wire.request_id = htonl(h->request_id);
    // 4-byte Body Length -> Network Byte Order。
    wire.body_len = htonl(h->body_len);
    // 算 CRC 時，Header 裡自己的 CRC 欄位必須先當成 0。
    // 不然會變成「CRC 裡面又包含自己」，無法穩定計算。
    wire.crc32 = 0;
    // 先把整個 20-byte Header 算進 CRC。
    uint32_t crc = crc32_compute(&wire, sizeof(wire));
    // 如果有 Body，就接著用同一個 CRC 狀態繼續算 Body。
    // body_len 可以是 0，所以 HEARTBEAT / BALANCE 這種沒 Body 的也能工作。
    if (body && body_len) crc = crc32_update(crc, body, body_len);
    // 最後只有一個 32-bit CRC 回傳。
    return crc;
}

// protocol_send_packet：把資料包成自訂封包並完整送出。
int protocol_send_packet(int fd, uint16_t opcode, uint32_t request_id,
                         const void *body, uint32_t body_len) {
    
    // 這個 V2 Protocol 實際限制 Body 最多 BANK_MAX_BODY = 1024 bytes。
    // 所以即使 Body Length 欄位理論上是 4 bytes，也不會真的允許 4GB Body。
    if (body_len > BANK_MAX_BODY) return -1;

    // 先建立 Host Order 的 Header。
    // sizeof(bank_header_t) = 20 bytes。
    bank_header_t host = {
        // Packet Length = Header + Body。
        .packet_len = (uint32_t)sizeof(bank_header_t) + body_len,
        // Protocol Version，目前是 1。
        .version = BANK_PROTOCOL_VERSION,
        // Client 想做什麼，例如 LOGIN / DEPOSIT / HEARTBEAT。
        .opcode = opcode,
        // 這筆 Request 的編號。
        .request_id = request_id,
        // Body 實際有幾個 bytes。
        .body_len = body_len,
        // 算 CRC 前先設 0。
        .crc32 = 0
    };
    // 算出 Header(CRC=0) + Body 的 CRC32，
    // 再把結果填回 Header 的 crc32 欄位。
    host.crc32 = protocol_compute_crc(&host, body, body_len);
    // 接著把 Header 各欄位轉成真正要在線路上傳輸的 Network Byte Order。
    bank_header_t wire;
    wire.packet_len = htonl(host.packet_len);
    wire.version = htons(host.version);
    wire.opcode = htons(host.opcode);
    wire.request_id = htonl(host.request_id);
    wire.body_len = htonl(host.body_len);
    wire.crc32 = htonl(host.crc32);
    // 建一個暫存 Packet Buffer：
    // 前面放 Header，後面放 Body。
    uint8_t packet[sizeof(bank_header_t) + BANK_MAX_BODY];
    // 把 20-byte Header 放到最前面。
    memcpy(packet, &wire, sizeof(wire));
    // 有 Body 才把 Body 接在 Header 後面。
    if (body_len) memcpy(packet + sizeof(wire), body, body_len);
    // TCP 的 send() 不保證一次送完，
    // 所以交給 socket_wrapper.c 的 send_all() 一直送到完整 Packet 都出去。
    return send_all(fd, packet, (int)(sizeof(wire) + body_len));
}


// protocol_recv_packet：接收並驗證一個完整的自訂封包。
//
// 回傳：
// 1  = 成功
// 0  = 對方關閉連線
// -1  = Socket 接收錯誤
// -2  = Protocol 格式 / 長度錯誤
// -3  = CRC32 錯誤
int protocol_recv_packet(int fd, bank_header_t *host, uint8_t *body, size_t cap) {
     // 先準備一個 Wire Order Header。
    bank_header_t wire;
     // Header 固定 20 bytes。
    // recv_all() 會一直收，直到 20 bytes 全部收齊。
    //
    int rc = recv_all(fd, &wire, sizeof(wire));

    // 0 = 對方關線；負數 = 接收錯誤。直接往上回傳。
    if (rc <= 0) return rc;
    // 把 Network Byte Order 轉回主機可以直接使用的 Host Byte Order。
    host->packet_len = ntohl(wire.packet_len);
    host->version = ntohs(wire.version);
    host->opcode = ntohs(wire.opcode);
    host->request_id = ntohl(wire.request_id);
    host->body_len = ntohl(wire.body_len);
    host->crc32 = ntohl(wire.crc32);
    // 檢查 Protocol 基本合法性：
    // 1. Version 必須正確
    // 2. Body 不能超過系統上限
    // 3. Body 不能超過 caller 給的 buffer 容量 cap
    // 4. Packet Length 必須剛好 = Header + Body
    if (host->version != BANK_PROTOCOL_VERSION || host->body_len > BANK_MAX_BODY ||
        host->body_len > cap || host->packet_len != sizeof(bank_header_t) + host->body_len)
        return -2;
     // 有 Body 才繼續收 Body。
    if (host->body_len) {
        rc = recv_all(fd, body, (int)host->body_len);
        if (rc <= 0) return rc;
    }
     // 保存對方封包原本附帶的 CRC。
    uint32_t got_crc = host->crc32;
        // 自己重新計算一次：
    // Header(CRC=0) + Body -> expected CRC。
    uint32_t expected = protocol_compute_crc(host, body, host->body_len);
    // 收到的 CRC 和自己重算的不一樣，資料可能損壞。
    if (got_crc != expected) return -3;
    // 所有檢查都通過。
    return 1;
}

