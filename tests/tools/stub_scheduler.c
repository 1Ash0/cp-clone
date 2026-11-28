#include "protocol_defs.h"
#include "net.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s <port> [close|silent]\n", argv[0]); return 2; }
    const char *mode = argc > 2 ? argv[2] : "ok";
    signal(SIGPIPE, SIG_IGN);

    int lfd = tcp_listen((uint16_t)atoi(argv[1]));
    if (lfd < 0) { perror("tcp_listen"); return 1; }
    int fd = tcp_accept(lfd, NULL);
    if (fd < 0) { perror("accept"); return 1; }

    msg_hdr_t h;
    register_req_t req;
    if (recv_msg(fd, &h, &req, sizeof req) != 0 || h.type != MSG_REGISTER ||
        h.length != sizeof req) {
        fprintf(stderr, "[stub] bad REGISTER\n");
        return 1;
    }
    printf("[stub] REGISTER req_id=%u cores=%u ram=%u gpu=%u n_hashes=%u\n",
           (unsigned)h.req_id, (unsigned)ntohl(req.cores), (unsigned)ntohl(req.ram_mb),
           (unsigned)ntohl(req.gpu), (unsigned)ntohs(req.n_hashes));

    if (!strcmp(mode, "close"))  { close(fd); return 0; }
    if (!strcmp(mode, "silent")) { sleep(30); return 0; }

    register_resp_t resp;
    memset(&resp, 0, sizeof resp);
    resp.err       = ERR_OK;
    resp.worker_id = htonl(1001);
    send_msg(fd, MSG_REGISTER_RESP, h.req_id, &resp, sizeof resp);

    /* mode "job <command>": hand the worker one job, print what comes back, stop at the result. */
    int one_job = !strcmp(mode, "job") && argc > 3;
    if (one_job) {
        assign_job_t a;
        memset(&a, 0, sizeof a);
        a.job_id   = htonl(1);
        a.attempt  = 1;
        a.cores    = htonl(1);
        a.ram_mb   = htonl(256);
        a.time_sec = htonl(5);
        a.binary_mode = BIN_PATH_COMMAND;
        snprintf(a.command, sizeof a.command, "%s", argv[3]);
        send_msg(fd, MSG_ASSIGN_JOB, 0, &a, sizeof a);
    }

    static char buf[64 * 1024];
    while (recv_msg(fd, &h, buf, sizeof buf) == 0) { /* hold open until the worker exits */
        if (h.type == MSG_JOB_OUTPUT && h.length >= sizeof(output_hdr_t)) {
            size_t n = h.length - sizeof(output_hdr_t);
            printf("[stub] JOB_OUTPUT %zu bytes\n", n);
            fwrite(buf + sizeof(output_hdr_t), 1, n, stdout);
        } else if (h.type == MSG_JOB_RESULT && h.length == sizeof(job_result_t)) {
            job_result_t r;
            memcpy(&r, buf, sizeof r);
            printf("[stub] JOB_RESULT outcome=%u reason=%u diagnosis=\"%s\"\n",
                   r.outcome, r.reason, r.diagnosis);
            if (one_job) break;
        }
    }
    printf("[stub] worker disconnected\n");
    return 0;
}