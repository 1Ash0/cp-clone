#pragma once

#include <stdint.h>
#include <sys/socket.h>
#include <netinet/in.h>

/* macOS has no MSG_NOSIGNAL; SO_NOSIGPIPE (set in net_prepare_socket)
 * covers it there. */
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* TCP_NODELAY, SO_KEEPALIVE, and SO_NOSIGPIPE where it exists. */
void net_prepare_socket(int fd);

/* Returns 0 on success, -1 on error. */
int set_nonblocking(int fd);

/* Listening socket on 0.0.0.0:port with SO_REUSEADDR. port 0 picks a free
 * port (read it back with getsockname). Returns fd or -1. */
int tcp_listen(uint16_t port);

/* Blocking connect to a dotted-quad IPv4 address. Returns fd or -1. */
int tcp_connect(const char *ip, uint16_t port);

/* accept() plus net_prepare_socket(). peer may be NULL. Returns fd or -1. */
int tcp_accept(int listen_fd, struct sockaddr_in *peer);