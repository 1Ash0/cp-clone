#pragma once
/*
 * A look inside a running process: how much memory it holds, how much CPU time
 * it has used, how many page faults it has caused. getrusage(RUSAGE_CHILDREN)
 * only knows children that have already exited, so a live process has to be
 * asked: /proc on Linux, proc_pidinfo() on macOS.
 */

#include <stdint.h>
#include <sys/types.h>

typedef struct
{
    uint64_t ram_bytes;   /* memory it holds in RAM right now */
    uint64_t vsize_bytes; /* its whole address space (Linux; 0 where it is not read) */
    uint64_t page_faults; /* minor + major, since it started */
    uint64_t cpu_ms;      /* user + system CPU time so far */
} proc_sample_t;

/* 0 and *out filled in, or -1 if the process cannot be read (it is gone). */
int proc_sample(pid_t pid, proc_sample_t *out);

/* Linux: take CPU time and page faults out of one line of /proc/<pid>/stat.
 * The process name (field 2) may hold spaces and parentheses, so the fields are
 * counted from the last ')'. 0 ok, -1 if the line is malformed. Exposed so the
 * parsing can be tested without a process. */
int procstat_parse(const char *line, long clock_ticks_per_sec,
                   uint64_t *cpu_ms, uint64_t *page_faults);
