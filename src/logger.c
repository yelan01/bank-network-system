// 功能：把 Server log 印成統一格式：
// 時間 + INFO/ERROR + PID + 訊息
//
// 例如：
// 14:41:33.842 [INFO] pid=4049906 Bank server listening ...
#define _POSIX_C_SOURCE 200809L
#include "logger.h"
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

// vlog：真正負責把一行 Log 印出來的內部函式。
//
// level："INFO" 或 "ERROR"
// fmt   ：printf 那種格式字串
// ap    ：可變數量參數
static void vlog(const char *level, const char *fmt, va_list ap) {
    // 取得目前真實時間。
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    // 把 Unix timestamp 轉成年月日時分秒結構。
    struct tm tmv;
    localtime_r(&ts.tv_sec, &tmv);
    // 先印 Log 前綴：
    // HH:MM:SS.mmm [LEVEL] pid=xxxxx
    //
    // PID 在 Multi-Process Server 很重要，
    // 可以知道是哪一個 Process 印的。
    fprintf(stderr, "%02d:%02d:%02d.%03ld [%s] pid=%ld ",
            tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ts.tv_nsec / 1000000,
            level, (long)getpid());
    // 用 vfprintf 把真正訊息印出來。
    vfprintf(stderr, fmt, ap);
    // 一行結束。
    fputc('\n', stderr);
}

// log_info：外面呼叫這個，就會印 [INFO]。
// 用法和 printf 很像，可以傳任意數量參數。
void log_info(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vlog("INFO", fmt, ap); va_end(ap);
}

// log_error：和上面一樣，但會印 [ERROR]。
void log_error(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vlog("ERROR", fmt, ap); va_end(ap);
}
