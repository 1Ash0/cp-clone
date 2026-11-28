// Phase 0 "done when" test. Build (from the repo root):
//   cc -std=c11 -D_GNU_SOURCE -Wall -Wextra -pthread -fsanitize=address,undefined
//      -Iinfra/include tests/test_framing.c infra/src/*.c -o test_framing

#include "protocol_defs.h"
#include "log.h"
#include "net.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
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

/* 1. framed message over real TCP on localhost */
static void test_tcp_roundtrip(void)
{
    int lfd = tcp_listen(0);
    CHECK(lfd >= 0);
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    CHECK(getsockname(lfd, (struct sockaddr *)&sa, &sl) == 0);
    uint16_t port = ntohs(sa.sin_port);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0)
    { /* sender */
        int fd = tcp_connect("127.0.0.1", port);
        if (fd < 0)
            _exit(2);
        login_t l;
        memset(&l, 0, sizeof l);
        strcpy(l.username, "lordz");
        if (send_msg(fd, MSG_LOGIN, 7, &l, sizeof l) < 0)
            _exit(3);

        log_data_hdr_t h = {htonl(42)};
        if (send_msg2(fd, MSG_LOG_DATA, 0, &h, sizeof h, "hello\n", 6) < 0)
            _exit(4);
        close(fd);
        _exit(0);
    }

    int fd = tcp_accept(lfd, NULL);
    CHECK(fd >= 0);
    msg_hdr_t hdr;
    uint8_t buf[512];

    CHECK(recv_msg(fd, &hdr, buf, sizeof buf) == 0);
    CHECK(hdr.type == MSG_LOGIN && hdr.req_id == 7 && hdr.length == sizeof(login_t));
    login_t l;
    memcpy(&l, buf, sizeof l);
    log_line("TEST", "got %s from user '%s'", msg_type_str(hdr.type), l.username);
    CHECK(strcmp(l.username, "lordz") == 0);

    CHECK(recv_msg(fd, &hdr, buf, sizeof buf) == 0);
    CHECK(hdr.type == MSG_LOG_DATA && hdr.length == sizeof(log_data_hdr_t) + 6);
    log_data_hdr_t h;
    memcpy(&h, buf, sizeof h);
    CHECK(ntohl(h.job_id) == 42);
    CHECK(memcmp(buf + sizeof h, "hello\n", 6) == 0);

    CHECK(recv_msg(fd, &hdr, buf, sizeof buf) == -1); /* peer closed */
    close(fd);
    close(lfd);
    int st;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    puts("ok  tcp roundtrip");
}

/* 2. incremental parser: byte-by-byte feed, and oversize rejection */
static void test_frame_extract(void)
{
    outq_t q;
    outq_init(&q);
    cancel_req_t c = {htonl(9)};
    CHECK(outq_push_msg(&q, MSG_CANCEL_REQ, 5, &c, sizeof c, NULL, 0) == 0);

    uint8_t acc[64];
    size_t have = 0;
    msg_hdr_t hdr;
    const uint8_t *pl;
    size_t used;
    for (size_t i = 0; i < q.len; i++)
    {
        acc[have++] = q.buf[i];
        int r = frame_extract(acc, have, &hdr, &pl, &used);
        if (i + 1 < q.len)
            CHECK(r == 0);
        else
            CHECK(r == 1);
    }
    CHECK(hdr.type == MSG_CANCEL_REQ && hdr.req_id == 5 && used == have);
    cancel_req_t got;
    memcpy(&got, pl, sizeof got);
    CHECK(ntohl(got.job_id) == 9);

    msg_hdr_t bad;
    bad.type = htons(MSG_LOGIN);
    bad.req_id = 0;
    bad.length = htonl(MAX_PAYLOAD + 1);
    CHECK(frame_extract((uint8_t *)&bad, sizeof bad, &hdr, &pl, &used) == -1);

    CHECK(send_msg2(-1, MSG_LOG_DATA, 0, NULL, MAX_PAYLOAD, "x", 1) == -1);
    outq_free(&q);
    puts("ok  frame_extract + oversize rejection");
}

/* 3. output queue under backpressure: nothing lost, nothing blocks */
static void test_outq_backpressure(void)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(set_nonblocking(sv[0]) == 0 && set_nonblocking(sv[1]) == 0);

    enum
    {
        NFRAMES = 60,
        CHUNK = 64 * 1024
    };
    uint8_t *chunk = malloc(CHUNK);
    memset(chunk, 0xAB, CHUNK);

    outq_t q;
    outq_init(&q);
    for (int i = 0; i < NFRAMES; i++)
    {
        binary_chunk_hdr_t h = {htonl(1), pack64((uint64_t)i * CHUNK), i == NFRAMES - 1};
        CHECK(outq_push_msg(&q, MSG_BINARY_CHUNK, 0, &h, sizeof h, chunk, CHUNK) == 0);
    }

    size_t rcap = 1 << 20, rlen = 0;
    uint8_t *rbuf = malloc(rcap);
    int frames = 0, saw_pending = 0;

    while (frames < NFRAMES)
    {
        CHECK(outq_flush(&q, sv[0]) == 0);
        if (outq_pending(&q) > 0)
            saw_pending = 1; /* socket buffer was full */

        ssize_t r = recv(sv[1], rbuf + rlen, rcap - rlen, 0);
        if (r > 0)
            rlen += (size_t)r;

        msg_hdr_t hdr;
        const uint8_t *pl;
        size_t used;
        while (frame_extract(rbuf, rlen, &hdr, &pl, &used) == 1)
        {
            CHECK(hdr.type == MSG_BINARY_CHUNK);
            CHECK(hdr.length == sizeof(binary_chunk_hdr_t) + CHUNK);
            frames++;
            memmove(rbuf, rbuf + used, rlen - used);
            rlen -= used;
        }
    }
    CHECK(saw_pending);
    CHECK(outq_pending(&q) == 0);
    free(chunk);
    free(rbuf);
    outq_free(&q);
    close(sv[0]);
    close(sv[1]);
    puts("ok  outq backpressure (60 x 64KB, partial writes seen)");
}

int main(void)
{
    test_tcp_roundtrip();
    test_frame_extract();
    test_outq_backpressure();
    puts("ALL PASSED");
    return 0;
}