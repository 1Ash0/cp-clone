// Looking inside a process: the /proc/<pid>/stat parser on a made-up line, and
// a real sample of this very process (memory climbs when we use memory).

#include "procstat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static void test_parse(void)
{
    /* pid (name) state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime cutime cstime ...
       The name has spaces and parentheses in it on purpose. */
    const char *line = "1234 (my (odd) prog) S 1 1234 1234 0 -1 4194304 500 0 20 0 150 50 3 2 20 0 1 0 100 1000";
    uint64_t cpu_ms, faults;

    CHECK(procstat_parse(line, 100, &cpu_ms, &faults) == 0);
    CHECK(faults == 520);      /* 500 minor + 20 major */
    CHECK(cpu_ms == 2050);     /* (150 + 50 + 3 + 2) ticks at 100 per second */

    CHECK(procstat_parse("garbage without a closing paren", 100, &cpu_ms, &faults) == -1);
    CHECK(procstat_parse("1 (x) S 1 2", 100, &cpu_ms, &faults) == -1); /* cut short */
    CHECK(procstat_parse(line, 0, &cpu_ms, &faults) == -1);             /* nonsense tick rate */
    puts("ok  /proc/<pid>/stat: CPU time and page faults, odd names, bad lines");
}

static void test_real_process(void)
{
    proc_sample_t before;
#if defined(__linux__) || defined(__APPLE__)
    CHECK(proc_sample(getpid(), &before) == 0);
    CHECK(before.ram_bytes > 0);

    size_t n = 40u << 20; /* use 40 MB, and the CPU, a little */
    volatile char *mem = malloc(n);
    CHECK(mem != NULL);
    for (size_t i = 0; i < n; i += 4096)
        mem[i] = 1;
    volatile unsigned long spin = 0;
    for (unsigned long i = 0; i < 200000000UL; i++)
        spin += i;

    proc_sample_t after;
    CHECK(proc_sample(getpid(), &after) == 0);
    CHECK(after.ram_bytes >= before.ram_bytes + (30u << 20)); /* touched pages count */
    CHECK(after.page_faults > before.page_faults);
    CHECK(after.cpu_ms > before.cpu_ms);
    free((void *)mem);
    puts("ok  a live process: memory, page faults and CPU time all moved");
#else
    CHECK(proc_sample(getpid(), &before) == -1);
    puts("ok  unsupported system: reports that it cannot look");
#endif
    CHECK(proc_sample(999999, &before) == -1); /* a pid that does not exist */
    puts("ok  a missing process is an error, not garbage");
}

int main(void)
{
    test_parse();
    test_real_process();
    return 0;
}
