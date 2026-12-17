// 這支檔案負責把很長、很麻煩的 Socket API 包成幾個簡單函式：
// - socket_set_timeouts()
// - tcp_listen()
// - tcp_connect()
// - send_all()
// - recv_all()
//
// Client 和 Server 都會用，所以它會被包進 libbanknet.a。
#define _POSIX_C_SOURCE 200809L
#include "socket_wrapper.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

// socket_set_timeouts：設定這條 Socket 最多等多久。
//
// SO_RCVTIMEO：recv 最多等多久
// SO_SNDTIMEO：send 最多等多久
int socket_set_timeouts(int fd, int timeout_sec) {
    // timeval 表示秒 + 微秒。
    struct timeval tv = { .tv_sec = timeout_sec, .tv_usec = 0 };
    // 設 Receive Timeout。
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) return -1;
    // 設 Send Timeout。
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0) return -1;
    return 0;
}

// tcp_listen：Server 用。
//
// 它把：socket -> setsockopt -> bind -> listen
// 全部包成一個函式。
int tcp_listen(const char *ip, int port, int backlog) {
    // 建一個 IPv4 + TCP Socket。
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    // SO_REUSEADDR：Server 重開時，可以比較快重新使用同一個 Port，
    // 不容易被 TIME_WAIT 狀態卡住。
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    // 準備 IPv4 位址。
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    // IPv4。
    addr.sin_family = AF_INET;
    // Port 轉成 Network Byte Order。
    addr.sin_port = htons((uint16_t)port);
    // 如果 IP 是 NULL 或 0.0.0.0，代表監聽所有網路介面。
    if (!ip || strcmp(ip, "0.0.0.0") == 0) addr.sin_addr.s_addr = htonl(INADDR_ANY);
        // IP 字串格式錯誤。
    else if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) { close(fd); return -1; }
    // bind：把這個 Socket 綁到指定 IP + Port。
    // listen：把 Socket 變成 Listening Socket。
    // 任一失敗都關 fd。
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(fd, backlog) < 0) { close(fd); return -1; }
    // 回傳 Listening Socket FD。
    return fd;
}

// tcp_connect：Client 用。
//
// 這裡特別做「有 Timeout 的 Connect」。
// 一般 blocking connect 有可能等很久，所以先改成 Non-blocking。
int tcp_connect(const char *ip, int port, int timeout_sec) {
     // 建 IPv4 TCP Socket。
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    // 先記住原本的 File Status Flags。
    int flags = fcntl(fd, F_GETFL, 0);
    // 暫時加 O_NONBLOCK，讓 connect 不要卡死。
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    
    // 準備 Server 位址。
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    // 把 "127.0.0.1" 這種字串 IP 轉成 binary address。
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) { close(fd); return -1; }
    
    // 開始 connect。
    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    
    // Non-blocking connect 常見情況：
    // connect() 先回 -1，errno = EINPROGRESS，表示「還在連」。
    // 這不是失敗。
    if (rc < 0 && errno != EINPROGRESS) { close(fd); return -1; }
    // 如果目前還在連線中，就用 select 等 Socket 變成可寫。
    if (rc < 0) {
        fd_set wfds;
        FD_ZERO(&wfds); FD_SET(fd, &wfds);
        // select 最多等 timeout_sec 秒。
        struct timeval tv = { .tv_sec = timeout_sec, .tv_usec = 0 };
        rc = select(fd + 1, NULL, &wfds, NULL, &tv);
        // 0 = Timeout；負數 = Error。
        if (rc <= 0) { close(fd); return -1; }
        // Socket 變可寫不代表一定成功連上，
        // 還要用 SO_ERROR 問 Kernel connect 結果。
        int err = 0; socklen_t len = sizeof(err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
        if (err != 0) { close(fd); return -1; }
    }
    // Connect 成功後，把 Socket 恢復原本 blocking 模式。
    fcntl(fd, F_SETFL, flags);
    // 再設定正常收送資料的 Timeout。
    socket_set_timeouts(fd, timeout_sec);
    return fd;
}
// send_all：保證把指定 len bytes 全部送完。
//
// 為什麼不能只 send() 一次？
// 因為 TCP 的 send() 不保證一次送完你要求的所有 bytes。
int send_all(int fd, const void *buf, int len) {
    // 用 char* 方便做 byte 位移。
    const char *p = (const char *)buf;

    // 已經成功送了幾 bytes。
    int sent = 0;

    // 還沒送滿 len 就繼續。
    while (sent < len) {
        // 從 p + sent 開始，送剩下 len - sent bytes。
        // MSG_NOSIGNAL：避免對方斷線時觸發 SIGPIPE 把程式炸掉。
        ssize_t n = send(fd, p + sent, (size_t)(len - sent), MSG_NOSIGNAL);
        // send 失敗或回 0。
        if (n <= 0) return -1;
        // 累加這次真的送出去的 byte 數。
        sent += (int)n;
    }
    // 全部送完。
    return 0;
}

// recv_all：保證收到指定 len bytes。
// TCP 也不保證 recv() 一次就拿到完整資料。
int recv_all(int fd, void *buf, int len) {
    // 用 char* 方便一 byte 一 byte 位移。
    char *p = (char *)buf;

    // 已經收到幾 bytes。
    int got = 0;
    while (got < len) {
        // 從 p + got 開始，把剩下的資料收進來。
        ssize_t n = recv(fd, p + got, (size_t)(len - got), 0);
        // recv 回 0 代表對方正常關閉連線。
        if (n == 0)
            return 0;

        // 負數代表 Error 或 Timeout。
        if (n < 0)
            return -1;

        // 累加這次收到的 bytes。
        got += (int)n;
    }
    // 完整收滿指定長度。
    return 1;
}
