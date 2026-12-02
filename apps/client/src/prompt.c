#include "client.h"
#include "protocol_defs.h"
#include "log.h"
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PROMPT "client> "
#define MAX_WORDS 64         /* words in one command line */
#define MAX_LINE 4096        /* characters in one command line */

static uint32_t next_req_id = 100;   /* LOGIN used 1 */

static void show_prompt(void)
{
    fputs(PROMPT, stdout);
    fflush(stdout);
}

static void print_nodes(const uint8_t *p, uint32_t len)
{
    nodes_resp_t head;
    if (len < sizeof head) { puts("bad NODES reply"); return; }
    memcpy(&head, p, sizeof head);
    uint32_t count = ntohl(head.count);
    if (len != sizeof head + (size_t)count * sizeof(node_info_t)) { puts("bad NODES reply"); return; }

    puts("--- Cluster Status ---");
    printf("%-6s %-10s %-19s %-19s %-17s %s\n", "ID", "Status",
           "Cores (Free/Total)", "RAM (Free/Total)", "GPU (Free/Total)", "Jobs");
    if (count == 0) puts("(no workers connected)");
    for (uint32_t i = 0; i < count; i++) {
        node_info_t n;
        memcpy(&n, p + sizeof head + i * sizeof n, sizeof n);

        char cores[32], ram[32], gpu[32];
        snprintf(cores, sizeof cores, "%u / %u", ntohl(n.cores_free), ntohl(n.cores_total));
        snprintf(ram,   sizeof ram,   "%u / %u", ntohl(n.ram_free_mb), ntohl(n.ram_total_mb));
        snprintf(gpu,   sizeof gpu,   "%u / %u", ntohl(n.gpu_free), ntohl(n.gpu_total));
        printf("%-6u %-10s %-19s %-19s %-17s %u\n", ntohl(n.id), worker_state_str(n.state),
               cores, ram, gpu, ntohl(n.running_jobs));
    }
    puts("----------------------");
}

static void print_submit_resp(const uint8_t *p, uint32_t len)
{
    submit_resp_t r;
    if (len != sizeof r) { puts("bad SUBMIT reply"); return; }
    memcpy(&r, p, sizeof r);
    r.message[sizeof r.message - 1] = '\0';

    if (r.err == ERR_OK && r.is_cron)
        printf("[Client] Recurring job registered.\n[Client] Cron ID assigned: %u\n", ntohl(r.id));
    else if (r.err == ERR_OK && r.state == JOB_WAITING) {
        /* "(WAITING on Job 1)", "(WAITING on Jobs 1, 2, 3)", "(WAITING on Jobs 1, 2, ...)" */
        char list[160] = "";
        size_t used = 0;
        for (unsigned i = 0; i < r.n_waiting_on && used + 12 < sizeof list; i++)
            used += (size_t)snprintf(list + used, sizeof list - used, "%s%u", i ? ", " : "", ntohl(r.waiting_on[i]));
        bool more = ntohl(r.waiting_total) > r.n_waiting_on;
        printf("[Client] Job submitted (WAITING on Job%s %s%s).\n[Client] Job ID assigned: %u\n",
               ntohl(r.waiting_total) == 1 ? "" : "s", list, more ? ", ..." : "", ntohl(r.id));
    } else if (r.err == ERR_OK && r.state == JOB_CANCELLED)
        printf("[Client] Job submitted, but it was cancelled at once: a dependency had already failed.\n"
               "[Client] Job ID assigned: %u\n", ntohl(r.id));
    else if (r.err == ERR_OK)
        printf("[Client] Job submitted.\n[Client] Job ID assigned: %u\n", ntohl(r.id));
    else if (r.err == ERR_QUEUE_FULL)
        puts("[Client] The job queue is full. Try again later.");
    else
        printf("[Client] Submit failed (%s): %s\n", err_str(r.err), r.message);
}

static void print_status(const uint8_t *p, uint32_t len)
{
    status_resp_t r;
    if (len != sizeof r) { puts("bad STATUS reply"); return; }
    memcpy(&r, p, sizeof r);
    r.user[sizeof r.user - 1] = '\0';
    r.reason[sizeof r.reason - 1] = '\0';

    uint32_t id = ntohl(r.job_id), worker = ntohl(r.worker_id);
    if (r.err != ERR_OK) {
        printf("[Job %u] %s\n", id, err_str(r.err));
        return;
    }
    printf("[Job %u] Status: %s\n", id, job_state_str(r.state));
    printf("[Job %u] User: %s\n", id, r.user);

    /* Figures exist once the job has started: live while it runs, final (peak RAM) after. */
    if (r.state == JOB_RUNNING || r.finished) {
        printf("- %s RAM: %uMB / %uMB Limit\n", r.finished ? "Peak" : "Current",
               ntohl(r.ram_used_mb), ntohl(r.ram_limit_mb));
        printf("- Page Faults: %llu\n", (unsigned long long)unpack64(r.page_faults));
        printf("- CPU Time: %.1fs\n", (double)unpack64(r.cpu_time_ms) / 1000.0);
    }
    if (r.state == JOB_WAITING) {
        printf("[Job %u] Waiting on:", id);
        for (unsigned i = 0; i < r.n_waiting_on; i++)
            printf("%s Job %u", i ? "," : "", ntohl(r.waiting_on[i]));
        if (ntohl(r.waiting_total) > r.n_waiting_on)
            printf(", and %u more", ntohl(r.waiting_total) - r.n_waiting_on);
        puts("");
    }
    if (ntohl(r.ckpt_number))
        printf("- Checkpoint: #%u, %u bytes, saved %us ago\n", ntohl(r.ckpt_number), ntohl(r.ckpt_size),
               ntohl(r.ckpt_age_sec));
    if (worker) printf("[Job %u] Assigned to: Worker %u\n", id, worker);
    else        printf("[Job %u] Assigned to: None\n", id);
    if (r.reason[0]) printf("[Job %u] Reason: %s\n", id, r.reason);
}

static void print_crons(const uint8_t *p, uint32_t len)
{
    crons_resp_t head;
    if (len < sizeof head) { puts("bad CRONS reply"); return; }
    memcpy(&head, p, sizeof head);
    uint32_t count = ntohl(head.count);
    if (len != sizeof head + (size_t)count * sizeof(cron_info_t)) { puts("bad CRONS reply"); return; }

    puts("--- Recurring Jobs ---");
    printf("%-6s %-9s %-6s %-12s %s\n", "ID", "Every", "Runs", "User", "Command");
    if (count == 0) puts("(none)");
    for (uint32_t i = 0; i < count; i++) {
        cron_info_t c;
        memcpy(&c, p + sizeof head + i * sizeof c, sizeof c);
        c.user[sizeof c.user - 1] = '\0';
        c.command[sizeof c.command - 1] = '\0';
        char every[24];
        snprintf(every, sizeof every, "%us", ntohl(c.every_sec));
        printf("%-6u %-9s %-6u %-12s %s\n", ntohl(c.id), every, ntohl(c.runs), c.user, c.command);
    }
    puts("----------------------");
}

/* The scheduler's answer to cancel and migrate: a sentence, plus an error code. */
static void print_generic(const uint8_t *p, uint32_t len)
{
    generic_resp_t r;
    if (len != sizeof r) { puts("bad reply"); return; }
    memcpy(&r, p, sizeof r);
    r.message[sizeof r.message - 1] = '\0';
    printf("[Client] %s%s\n", r.err == ERR_OK ? "" : "Not done: ", r.message);
}

/* What the client knows about `logs` replies. Requests can be sent back to back, but the
   scheduler answers one at a time, so the frames of one request arrive together: a frame
   with a new request id starts a new stream. */
static struct
{
    uint32_t stream_req;  /* the request whose frames are arriving now */
    bool got_text;        /* any output arrived for that stream */
    char last_char;       /* the last byte printed, to end the line properly */

    uint32_t follow_req;  /* request id of the follow in progress, 0 if none */
    uint32_t follow_job;
    uint32_t ignore_req;  /* a follow we left with Ctrl+C: its last frames are not wanted */
} logs;

/* Ctrl+C while following ends the follow, not the client. The handler only sets a
   flag; the loop does the work. It is installed only while following, so at the
   plain prompt Ctrl+C still quits like in any program. */
static volatile sig_atomic_t interrupted;

static void on_sigint(int sig)
{
    (void)sig;
    interrupted = 1;
}

static void catch_sigint(bool on)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on ? on_sigint : SIG_DFL; /* no SA_RESTART: poll() must wake up */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
}

/* A piece of the job's output: print it exactly as it is. No prompt: more may follow. */
static void print_log_data(const uint8_t *p, uint32_t len)
{
    if (len <= sizeof(log_data_hdr_t)) return;
    const uint8_t *text = p + sizeof(log_data_hdr_t);
    size_t n = len - sizeof(log_data_hdr_t);
    fwrite(text, 1, n, stdout);
    fflush(stdout);
    logs.got_text = true;
    logs.last_char = (char)text[n - 1];
}

static void print_log_end(const uint8_t *p, uint32_t len)
{
    log_end_t e;
    if (len != sizeof e) { puts("bad LOG_END"); return; }
    memcpy(&e, p, sizeof e);
    uint32_t id = ntohl(e.job_id);
    bool following = logs.follow_req != 0 && logs.stream_req == logs.follow_req;

    if (e.err == ERR_NO_SUCH_JOB)
        printf("[Client] No such job (%u).\n", id);
    else if (e.err != ERR_OK)
        printf("[Client] Could not read the logs of Job %u: %s\n", id, err_str(e.err));
    else if (!logs.got_text && !following)
        printf("[Client] Job %u has not written anything yet.\n", id);
    else if (logs.got_text && logs.last_char != '\n')
        puts("");                               /* the output stopped mid-line: end it */

    if (following) {
        if (e.err == ERR_OK)
            printf("-- Job %u finished --\n", id);  /* the end of a follow */
        logs.follow_req = 0;
        catch_sigint(false);
    }
}

/* Ctrl+C while following: tell the scheduler, go back to the prompt. */
static void stop_following(int fd)
{
    interrupted = 0;
    if (!logs.follow_req)
        return;
    logs.ignore_req = logs.follow_req;
    logs.follow_req = 0;
    catch_sigint(false);
    logs_stop_t st = { .job_id = htonl(logs.follow_job) };
    send_msg(fd, MSG_LOGS_STOP, next_req_id++, &st, sizeof st);
    puts("");
    show_prompt();
}

/* Events arrive whenever the scheduler likes, so start on a fresh line. */
static void print_event(const uint8_t *p, uint32_t len)
{
    event_t ev;
    if (len != sizeof ev) return;
    memcpy(&ev, p, sizeof ev);
    ev.text[sizeof ev.text - 1] = '\0';
    printf("\n%s\n", ev.text);
}

/* What a command (or a send) tells the loop to do next. */
enum { CMD_CONTINUE = 0, CMD_QUIT, CMD_DISCONNECTED };

/* Send a request and leave the prompt for the reply to bring back. */
static int send_request(int fd, uint16_t type, const void *payload, uint32_t len)
{
    if (send_msg(fd, type, next_req_id++, payload, len) < 0)
        return CMD_DISCONNECTED;
    return CMD_CONTINUE;
}

/* One command line: CMD_CONTINUE, CMD_QUIT or CMD_DISCONNECTED. */
static int run_command(int fd, char *line)
{
    char *argv[MAX_WORDS];
    int argc = 0;
    for (char *t = strtok(line, " \t\r"); t; t = strtok(NULL, " \t\r")) {
        if (argc == MAX_WORDS) {        /* never drop words silently: a lost flag changes what the command means */
            printf("Too many words on that line (the limit is %d). Nothing was sent.\n", MAX_WORDS);
            show_prompt();
            return CMD_CONTINUE;
        }
        argv[argc++] = t;
    }
    if (argc == 0) { show_prompt(); return CMD_CONTINUE; }

    const char *cmd = argv[0];
    if (!strcmp(cmd, "exit") || !strcmp(cmd, "quit"))
        return CMD_QUIT;
    if (!strcmp(cmd, "nodes"))
        return send_request(fd, MSG_NODES_REQ, NULL, 0);

    if (!strcmp(cmd, "crons"))
        return send_request(fd, MSG_CRONS_REQ, NULL, 0);
    if (!strcmp(cmd, "cancel-cron")) {
        char *end = NULL;
        unsigned long id = argc == 2 ? strtoul(argv[1], &end, 10) : 0;
        if (id == 0 || *end || id > UINT32_MAX) {
            puts("usage: cancel-cron <template_id>");
        } else {
            cancel_cron_req_t rq = { .template_id = htonl((uint32_t)id) };
            return send_request(fd, MSG_CANCEL_CRON_REQ, &rq, sizeof rq);
        }
    } else if (!strcmp(cmd, "logs")) {
        char *end = NULL;
        bool follow = argc == 3 && !strcmp(argv[2], "-f");
        unsigned long id = (argc == 2 || follow) ? strtoul(argv[1], &end, 10) : 0;
        if (id == 0 || *end || id > UINT32_MAX) {
            puts("usage: logs <job_id> [-f]");
        } else {
            if (follow) {
                logs.follow_req = next_req_id;          /* send_request() uses this number */
                logs.follow_job = (uint32_t)id;
                catch_sigint(true);
            }
            logs_req_t rq = { .job_id = htonl((uint32_t)id), .follow = follow };
            return send_request(fd, MSG_LOGS_REQ, &rq, sizeof rq);
        }
    } else if (!strcmp(cmd, "status") || !strcmp(cmd, "cancel") || !strcmp(cmd, "migrate")) {
        char *end = NULL;
        unsigned long id = argc == 2 ? strtoul(argv[1], &end, 10) : 0;
        if (id == 0 || *end || id > UINT32_MAX) {
            printf("usage: %s <job_id>\n", cmd);
        } else if (!strcmp(cmd, "status")) {
            status_req_t rq = { .job_id = htonl((uint32_t)id) };
            return send_request(fd, MSG_STATUS_REQ, &rq, sizeof rq);
        } else if (!strcmp(cmd, "migrate")) {
            migrate_req_t rq = { .job_id = htonl((uint32_t)id) };
            return send_request(fd, MSG_MIGRATE_REQ, &rq, sizeof rq);
        } else {
            cancel_req_t rq = { .job_id = htonl((uint32_t)id) };
            return send_request(fd, MSG_CANCEL_REQ, &rq, sizeof rq);
        }
    } else if (!strcmp(cmd, "submit")) {
        submit_t job;
        char err[200];
        if (parse_submit(argc, argv, &job, err, sizeof err) == 0)
            return send_request(fd, MSG_SUBMIT, &job, sizeof job);
        puts(err);
    } else if (!strcmp(cmd, "help")) {
        puts("Commands: submit, status, cancel, migrate, logs, crons, cancel-cron, nodes, help, exit");
    } else {
        printf("Unknown command '%s'. Type 'help'.\n", cmd);
    }
    show_prompt();
    return CMD_CONTINUE;
}

client_exit_t client_run(int fd)
{
    uint8_t *buf = malloc(MAX_PAYLOAD);          /* big enough for any reply */
    if (!buf) return CLIENT_QUIT;
    client_exit_t why = CLIENT_QUIT;

    char line[MAX_LINE];
    size_t llen = 0;
    bool too_long = false;
    struct pollfd pf[2] = { { .fd = STDIN_FILENO, .events = POLLIN },
                            { .fd = fd,           .events = POLLIN } };
    show_prompt();

    for (;;) {
        /* While following, wake up now and then so a Ctrl+C is noticed promptly. */
        int ready = poll(pf, 2, logs.follow_req ? 200 : -1);
        if (interrupted)
            stop_following(fd);
        if (ready < 0) continue;                 /* EINTR: just retry */

        if (pf[0].revents & (POLLIN | POLLHUP)) {
            char ch;
            ssize_t r = read(STDIN_FILENO, &ch, 1);
            if (r <= 0) break;                   /* EOF (Ctrl+D): leave */
            if (ch != '\n') {
                if (llen < sizeof line - 1) line[llen++] = ch;
                else too_long = true;
                continue;
            }
            line[llen] = '\0';
            llen = 0;
            if (too_long) {                     /* a cut-off command could mean something else: refuse it */
                too_long = false;
                printf("That line is too long (the limit is %d characters). Nothing was sent.\n", MAX_LINE - 1);
                show_prompt();
                continue;
            }
            int next = run_command(fd, line);
            if (next == CMD_QUIT) break;
            if (next == CMD_DISCONNECTED) { why = CLIENT_DISCONNECTED; break; }
        }

        if (pf[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            msg_hdr_t hdr;
            if (recv_msg(fd, &hdr, buf, MAX_PAYLOAD) < 0) {
                why = CLIENT_DISCONNECTED;
                break;
            }
            bool prompt_again = !logs.follow_req; /* no prompt in the middle of a follow */
            if (hdr.type == MSG_NODES_RESP)
                print_nodes(buf, hdr.length);
            else if (hdr.type == MSG_SUBMIT_RESP)
                print_submit_resp(buf, hdr.length);
            else if (hdr.type == MSG_STATUS_RESP)
                print_status(buf, hdr.length);
            else if (hdr.type == MSG_GENERIC_RESP)
                print_generic(buf, hdr.length);
            else if (hdr.type == MSG_CRONS_RESP)
                print_crons(buf, hdr.length);
            else if (hdr.type == MSG_LOG_DATA || hdr.type == MSG_LOG_END) {
                prompt_again = false;           /* text arrives in pieces: prompt after the last */
                if (logs.ignore_req && hdr.req_id == logs.ignore_req)
                    ;                           /* a leftover of a follow we already left */
                else {
                    if (hdr.req_id != logs.stream_req) {   /* the first frame of a new answer */
                        logs.stream_req = hdr.req_id;
                        logs.got_text = false;
                        logs.last_char = '\n';
                    }
                    if (hdr.type == MSG_LOG_DATA)
                        print_log_data(buf, hdr.length);
                    else {
                        print_log_end(buf, hdr.length);
                        prompt_again = !logs.follow_req;   /* the answer is complete: back to the prompt */
                    }
                }
            }
            else if (hdr.type == MSG_EVENT)
                print_event(buf, hdr.length);
            else
                log_line(CLIENT_LOG_TAG, "ignoring %s", msg_type_str(hdr.type));
            if (prompt_again)
                show_prompt();
        }
    }
    free(buf);
    return why;
}
