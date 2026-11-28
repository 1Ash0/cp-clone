#include "discover.h"

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "log.h"
#include "net.h"

/* ---------- scheduler side ---------- */

int discovery_listen(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT /* Linux 3.9+ and macOS */
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif

    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || set_nonblocking(fd) < 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

int discovery_serve(int fd, uint16_t tcp_port, const char *tag)
{
    int answered = 0;
    for (;;)
    {
        discover_req_t req;
        struct sockaddr_in from;
        socklen_t flen = sizeof from;
        ssize_t n = recvfrom(fd, &req, sizeof req, 0, (struct sockaddr *)&from, &flen);
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            break; /* EAGAIN: nothing more waiting */
        }
        if (n != sizeof req || ntohl(req.magic) != DISCOVERY_MAGIC)
            continue; /* someone else's traffic on this port */

        discover_reply_t rep;
        memset(&rep, 0, sizeof rep);
        rep.magic = htonl(DISCOVERY_MAGIC);
        rep.ip = 0; /* "use the address you got this from" */
        rep.tcp_port = htons(tcp_port);
        sendto(fd, &rep, sizeof rep, 0, (struct sockaddr *)&from, flen);

        char ip[INET_ADDRSTRLEN] = "?";
        inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
        log_line(tag, "Discovery request from %s (%s): replied with TCP port %u", ip,
                 req.role == ROLE_WORKER ? "worker" : req.role == ROLE_CLIENT ? "client" : "unknown",
                 tcp_port);
        answered++;
    }
    return answered;
}

/* ---------- worker / client side ---------- */

static void send_to(int fd, in_addr_t addr, uint16_t port, const discover_req_t *req)
{
    struct sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    to.sin_addr.s_addr = addr;
    sendto(fd, req, sizeof *req, 0, (struct sockaddr *)&to, sizeof to); /* a dead route is fine */
}

/* One request, sent three ways, because no single one works everywhere:
 *  1. each interface's own broadcast address (255.255.255.255 alone can
 *     leave through the wrong interface, macOS especially),
 *  2. the global broadcast address,
 *  3. this machine, so a scheduler on the same host answers even with no
 *     network up at all. */
static void send_probe(int fd, uint16_t port, const discover_req_t *req)
{
    struct ifaddrs *list;
    if (getifaddrs(&list) == 0)
    {
        for (struct ifaddrs *i = list; i; i = i->ifa_next)
        {
            int usable = (i->ifa_flags & IFF_UP) && (i->ifa_flags & IFF_BROADCAST);
            if (usable && i->ifa_addr && i->ifa_addr->sa_family == AF_INET && i->ifa_broadaddr)
                send_to(fd, ((struct sockaddr_in *)i->ifa_broadaddr)->sin_addr.s_addr, port, req);
        }
        freeifaddrs(list);
    }
    send_to(fd, htonl(INADDR_BROADCAST), port, req);
    send_to(fd, htonl(INADDR_LOOPBACK), port, req);
}

static long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

/* Wait up to timeout_ms for a valid reply. 0 = got one, -1 = timed out. */
static int wait_reply(int fd, int timeout_ms, char *ip, size_t ip_cap, uint16_t *tcp_port)
{
    long deadline = now_ms() + timeout_ms;
    for (;;)
    {
        long left = deadline - now_ms();
        if (left <= 0)
            return -1;
        struct pollfd pf = {.fd = fd, .events = POLLIN};
        int r = poll(&pf, 1, (int)left);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return -1;

        discover_reply_t rep;
        struct sockaddr_in from;
        socklen_t flen = sizeof from;
        ssize_t n = recvfrom(fd, &rep, sizeof rep, 0, (struct sockaddr *)&from, &flen);
        if (n != sizeof rep || ntohl(rep.magic) != DISCOVERY_MAGIC || rep.tcp_port == 0)
            continue; /* not a reply for us: keep waiting */

        struct in_addr who = {.s_addr = rep.ip ? rep.ip : from.sin_addr.s_addr};
        if (!inet_ntop(AF_INET, &who, ip, (socklen_t)ip_cap))
            continue;
        *tcp_port = ntohs(rep.tcp_port);
        return 0;
    }
}

int discover_scheduler_ex(uint16_t discovery_port, role_t role, int timeout_ms, int retries,
                          char *ip, size_t ip_cap, uint16_t *tcp_port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);

    discover_req_t req;
    memset(&req, 0, sizeof req);
    req.magic = htonl(DISCOVERY_MAGIC);
    req.role = (uint8_t)role;

    int rc = -1;
    for (int attempt = 0; attempt < retries && rc < 0; attempt++)
    {
        send_probe(fd, discovery_port, &req);
        rc = wait_reply(fd, timeout_ms, ip, ip_cap, tcp_port);
    }
    close(fd);
    return rc;
}

int discover_scheduler(uint16_t discovery_port, role_t role,
                       char *ip, size_t ip_cap, uint16_t *tcp_port)
{
    return discover_scheduler_ex(discovery_port, role, DISCOVERY_TIMEOUT_SEC * 1000,
                                 DISCOVERY_RETRIES, ip, ip_cap, tcp_port);
}

int locate_scheduler(const char *tag, role_t role, uint16_t discovery_port,
                     const char *fallback_ip, uint16_t fallback_port,
                     char *ip, size_t ip_cap, uint16_t *port)
{
    log_line(tag, "Looking for scheduler via UDP discovery (port %u)...", discovery_port);
    if (discover_scheduler(discovery_port, role, ip, ip_cap, port) == 0)
    {
        log_line(tag, "Scheduler found at %s:%u.", ip, *port);
        return 0;
    }
    if (fallback_ip)
    {
        snprintf(ip, ip_cap, "%s", fallback_ip);
        *port = fallback_port;
        log_line(tag, "No discovery reply, using fallback %s:%u", ip, *port);
        return 0;
    }
    log_line(tag, "ERROR: no discovery reply and no fallback address given");
    return -1;
}
