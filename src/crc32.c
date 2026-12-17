// 這支程式只做一件事：CRC32。
//
// 目的：檢查資料在傳輸過程中有沒有損壞。
// 它不是加密，也不是密碼學上的安全驗證。
#include "crc32.h"

// crc32_update：
// 把一段 data 接著算進目前的 CRC 狀態。
//
// 這個功能很重要，因為 Protocol 是：
// 先算 Header，再接著算 Body。
uint32_t crc32_update(uint32_t crc, const void *data, size_t len) {
    // 把 data 當成「一串 unsigned char」。
    // unsigned char = 1 byte，所以之後就能一個 Byte 一個 Byte 處理。
    const unsigned char *p = (const unsigned char *)data;
    // 先反相。
    // 第一次呼叫 crc32_compute() 時傳入 crc=0，
    // 所以 ~0 = 0xFFFFFFFF，這就是常見 CRC32 初始值。
    crc = ~crc;
    // len 代表還有幾個 Byte 要處理。
    while (len--) {
         // 取目前這一個 Byte 和 CRC 做 XOR，
        // 然後 p++ 移到下一個 Byte。
        crc ^= *p++;
         // 一個 Byte = 8 bits，
        // 所以每個 Byte 要做 8 次 bit-level 運算。
        for (int k = 0; k < 8; ++k)
            // 這一行是「沒有寫 if 的版本」。
            //
            // 它等價於：
            //
            // if (crc & 1)
            // crc = (crc >> 1) ^ 0xEDB88320;
            // else
            // crc = crc >> 1;
            //
            // crc & 1：看最右邊 bit 是 0 還是 1。
            // 0xEDB88320：反射形式的 CRC-32 Polynomial。
            crc = (crc >> 1) ^ (0xEDB88320u & (-(int32_t)(crc & 1u)));
    }
    // 全部資料算完後再反相一次。
    // 這相當於標準 CRC32 的 Final XOR / XorOut = 0xFFFFFFFF。
    return ~crc;
}

// crc32_compute：從「一段全新的資料」開始算 CRC32。
//
// 這裡把初始 crc 傳 0，
// crc32_update() 進去後第一件事是 ~crc，
// 所以實際初始狀態會變成 0xFFFFFFFF。
uint32_t crc32_compute(const void *data, size_t len) {
    return crc32_update(0, data, len);
}
