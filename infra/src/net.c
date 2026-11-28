#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <string.h>
#include <unistd.h>

void net_prepare_socket(int fd)
{
    int one = 1;
#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
}

int set_nonblocking(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0)
        return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

int tcp_listen(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);

    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 128) < 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

int tcp_connect(const char *ip, uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &a.sin_addr) != 1)
    {
        close(fd);
        return -1;
    }
    net_prepare_socket(fd);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

int tcp_accept(int listen_fd, struct sockaddr_in *peer)
{
    struct sockaddr_in tmp;
    socklen_t len = sizeof tmp;
    int fd;
    do
    {
        fd = accept(listen_fd, (struct sockaddr *)&tmp, &len);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
        return -1;
    net_prepare_socket(fd);
    if (peer)
        *peer = tmp;
    return fd;
}