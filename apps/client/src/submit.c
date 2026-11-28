#include "client.h"
#include "protocol_defs.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SUBMIT_USAGE "usage: submit <binary> -cores N -ram MB -time SEC -prio 1-3 [-gpu N]\n" \
                     "                       [-depends-on 1,2,g3] [-group N] [-every SEC] [-preemptible]"

static int parse_num(const char *s, uint32_t *out)
{
    if (!*s || *s == '-' || *s == '+') return -1;
    char *end; errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || *end || v > UINT32_MAX) return -1;
    *out = (uint32_t)v;
    return 0;
}

static void fail(char *err, size_t cap, const char *what, const char *val)
{
    snprintf(err, cap, "invalid %s '%s'\n" SUBMIT_USAGE, what, val);
}

/* "1,2,g3": job ids and groups (g<id>) this job waits for, added to `out`. The scheduler
   checks that they exist; the only limit enforced here is how many fit in a message. */
static int parse_dep_list(const char *list, submit_t *out, char *err, size_t cap)
{
    char copy[256];
    if (strlen(list) >= sizeof copy) { fail(err, cap, "-depends-on", "(too long)"); return -1; }
    snprintf(copy, sizeof copy, "%s", list);

    int tokens = 0;
    for (char *tok = strtok(copy, ","); tok; tok = strtok(NULL, ",")) {
        int is_group = tok[0] == 'g';
        uint32_t id;
        if (parse_num(tok + is_group, &id) || id == 0) { fail(err, cap, "dependency", tok); return -1; }

        /* (The arrays live in a packed struct: assign to them directly, never through a
           pointer, or the compiler's alignment assumption breaks.) */
        if ((is_group ? out->n_dep_groups : out->n_deps) >= MAX_DEPS) {
            snprintf(err, cap, "%s: at most %d job ids and %d groups per job", err_str(ERR_TOO_MANY_DEPS),
                     MAX_DEPS, MAX_DEPS);
            return -1;
        }
        if (is_group)
            out->dep_group[out->n_dep_groups++] = htonl(id);
        else
            out->dep_job[out->n_deps++] = htonl(id);
        tokens++;
    }
    if (!tokens) { fail(err, cap, "-depends-on", list); return -1; }
    return 0;
}

int parse_submit(int argc, char **argv, submit_t *out, char *err, size_t cap)
{
    if (argc < 2 || argv[1][0] == '-') { snprintf(err, cap, SUBMIT_USAGE); return -1; }
    if (strlen(argv[1]) >= sizeof out->binary) { fail(err, cap, "binary", "(too long)"); return -1; }

    memset(out, 0, sizeof *out);
    snprintf(out->binary, sizeof out->binary, "%s", argv[1]);

    uint32_t cores = 0, ram = 0, secs = 0, gpu = 0, prio = 0, group = 0, every = 0;   /* 0 = not given */
    for (int i = 2; i < argc; ) {      /* each option moves i on by one or two, below */
        if (!strcmp(argv[i], "-preemptible")) {     /* the only flag without a value */
            out->preemptible = 1;
            i += 1;
            continue;
        }
        if (!strcmp(argv[i], "-depends-on")) {
            if (i + 1 >= argc) { fail(err, cap, "-depends-on", "(missing)"); return -1; }
            if (parse_dep_list(argv[i + 1], out, err, cap) < 0) return -1;
            i += 2;
            continue;
        }

        uint32_t *dst = NULL;
        if      (!strcmp(argv[i], "-group")) dst = &group;
        else if (!strcmp(argv[i], "-every")) dst = &every;
        else if (!strcmp(argv[i], "-cores")) dst = &cores;
        else if (!strcmp(argv[i], "-ram"))   dst = &ram;
        else if (!strcmp(argv[i], "-time"))  dst = &secs;
        else if (!strcmp(argv[i], "-prio"))  dst = &prio;
        else if (!strcmp(argv[i], "-gpu"))   dst = &gpu;
        else { fail(err, cap, "option", argv[i]); return -1; }

        if (i + 1 >= argc || parse_num(argv[i + 1], dst) ||
            ((dst == &group || dst == &every) && *dst == 0)) {   /* both must be positive */
            fail(err, cap, argv[i], i + 1 < argc ? argv[i + 1] : "(missing)");
            return -1;
        }
        i += 2;
    }
    if (!cores || !ram || !secs) { snprintf(err, cap, "-cores, -ram and -time are required, all above 0"); return -1; }
    if (prio < 1 || prio > 3)    { snprintf(err, cap, "-prio is required: 1 (highest), 2 or 3 (lowest)"); return -1; }

    out->group_id = htonl(group);   /* 0: no group */
    out->every_sec = htonl(every);  /* 0: a normal job; otherwise a cron template */
    out->cores    = htonl(cores);
    out->ram_mb   = htonl(ram);
    out->time_sec = htonl(secs);
    out->gpu      = htonl(gpu);
    out->prio     = (uint8_t)prio;
    return 0;
}
