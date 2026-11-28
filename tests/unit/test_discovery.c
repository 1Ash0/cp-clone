// Discovery: a responder on a free UDP port answers a probe, the reply names
// the right TCP port and a usable address, junk packets are ignored, and a
// probe with nobody listening gives up. Timeouts are shortened for the test.

#include "discover.h"

#include <arpa/inet.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(c)                                \
    do                                          \
    {                                           \
        if (!(c))                               \
        {                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", \
                    __FILE__, __LINE__, #c);    \
            exit(1);                            \
        }                                       \
    } while (0)

#define FAKE_TCP_PORT 5555

static uint16_t bound_port(int fd)
{
    struct sockaddr_in a;
    socklen_t len = sizeof a;
    CHECK(getsockname(fd, (struct sockaddr *)&a, &len) == 0);
    return ntohs(a.sin_port);
}

/* Stands in for the scheduler's event loop: serve whatever arrives. */
static volatile int stop_responder;
static void *responder(void *arg)
{
    int fd = *(int *)arg;
    while (!stop_responder)
    {
        usleep(10 * 1000);
        discovery_serve(fd, FAKE_TCP_PORT, "TEST");
    }
    return NULL;
}

static void test_found(void)
{
    int fd = discovery_listen(0);
    CHECK(fd >= 0);
    uint16_t port = bound_port(fd);

    /* A stray packet first: must be ignored, not answered. */
    int junk = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(port)};
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sendto(junk, "hello", 5, 0, (struct sockaddr *)&to, sizeof to);
    usleep(20 * 1000);
    CHECK(discovery_serve(fd, FAKE_TCP_PORT, "TEST") == 0);
    close(junk);

    stop_responder = 0;
    pthread_t th;
    CHECK(pthread_create(&th, NULL, responder, &fd) == 0);

    char ip[64];
    uint16_t tcp = 0;
    int rc = discover_scheduler_ex(port, ROLE_WORKER, 500, 3, ip, sizeof ip, &tcp);
    stop_responder = 1;
    pthread_join(th, NULL);
    close(fd);

    CHECK(rc == 0);
    CHECK(tcp == FAKE_TCP_PORT);
    /* The probe reaches us by several routes (interface broadcast, loopback), so which
       address answers first varies. Any valid IPv4 address of this host will do. */
    struct in_addr parsed;
    CHECK(inet_pton(AF_INET, ip, &parsed) == 1);
    CHECK(parsed.s_addr != 0);
    puts("ok  probe is answered with the TCP port and a usable address");
}

static void test_nobody_home(void)
{
    int fd = discovery_listen(0); /* grab a free port, then close it: nobody listens there */
    uint16_t port = bound_port(fd);
    close(fd);

    char ip[64];
    uint16_t tcp = 0;
    CHECK(discover_scheduler_ex(port, ROLE_CLIENT, 100, 2, ip, sizeof ip, &tcp) == -1);
    puts("ok  no responder: gives up after the retries");
}

static void test_restart_rebinds(void)
{
    int a = discovery_listen(0);
    uint16_t port = bound_port(a);
    close(a); /* "restart" the scheduler right away */
    int b = discovery_listen(port);
    CHECK(b >= 0);
    int c = discovery_listen(port); /* SO_REUSEPORT: a second binder is allowed too */
    CHECK(c >= 0);
    close(b);
    close(c);
    puts("ok  discovery port can be rebound immediately (REUSEADDR/REUSEPORT)");
}

int main(void)
{
    test_found();
    test_nobody_home();
    test_restart_rebinds();
    return 0;
}
