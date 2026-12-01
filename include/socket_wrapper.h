#ifndef SOCKET_WRAPPER_H
#define SOCKET_WRAPPER_H

int tcp_listen(const char *ip, int port, int backlog);
int tcp_connect(const char *ip, int port, int timeout_sec);
int socket_set_timeouts(int fd, int timeout_sec);
int send_all(int fd, const void *buf, int len);
int recv_all(int fd, void *buf, int len);

#endif
