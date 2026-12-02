#include "procstat.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach_time.h>
#endif

int procstat_parse(const char *line, long clock_ticks_per_sec,
                   uint64_t *cpu_ms, uint64_t *page_faults)
{
    const char *after_name = strrchr(line, ')');
    if (!after_name || clock_ticks_per_sec <= 0)
        return -1;

    /* From field 3: state, then fields 4-9 skipped, then minflt(10), cminflt(11, skipped),
     * majflt(12), cmajflt(13, skipped), utime(14), stime(15), cutime(16), cstime(17). */
    unsigned long minflt, majflt, utime, stime;
    long cutime, cstime;
    int got = sscanf(after_name + 1, " %*c %*d %*d %*d %*d %*d %*u %lu %*u %lu %*u %lu %lu %ld %ld",
                     &minflt, &majflt, &utime, &stime, &cutime, &cstime);
    if (got != 6)
        return -1;

    /* cutime/cstime are children this process has already waited for: still its work. */
    uint64_t ticks = (uint64_t)utime + stime + (cutime > 0 ? (uint64_t)cutime : 0) +
                     (cstime > 0 ? (uint64_t)cstime : 0);
    *cpu_ms = ticks * 1000 / (uint64_t)clock_ticks_per_sec;
    *page_faults = (uint64_t)minflt + majflt;
    return 0;
}

#ifdef __linux__
int proc_sample(pid_t pid, proc_sample_t *out)
{
    char path[64], line[1024];
    FILE *f;

    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    if (!(f = fopen(path, "r")))
        return -1;
    char *got = fgets(line, sizeof line, f);
    fclose(f);
    if (!got || procstat_parse(line, sysconf(_SC_CLK_TCK), &out->cpu_ms, &out->page_faults) < 0)
        return -1;

    /* statm: size resident shared ... (all in pages): the second one is what we hold in RAM. */
    snprintf(path, sizeof path, "/proc/%d/statm", (int)pid);
    if (!(f = fopen(path, "r")))
        return -1;
    unsigned long size, resident;
    int n = fscanf(f, "%lu %lu", &size, &resident);
    fclose(f);
    if (n != 2)
        return -1;
    out->ram_bytes = (uint64_t)resident * (uint64_t)sysconf(_SC_PAGESIZE);
    out->vsize_bytes = (uint64_t)size * (uint64_t)sysconf(_SC_PAGESIZE);
    return 0;
}
#elif defined(__APPLE__)
/* Not compiled or run in the environment this was written in: needs a Mac to check. */
int proc_sample(pid_t pid, proc_sample_t *out)
{
    struct proc_taskinfo ti;
    if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof ti) != (int)sizeof ti)
        return -1;

    /* The CPU times come in "mach time" units: ticks * numer / denom is nanoseconds
     * (the two differ on Apple Silicon). */
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    uint64_t ns = (ti.pti_total_user + ti.pti_total_system) * tb.numer / tb.denom;

    out->ram_bytes = ti.pti_resident_size;
    out->vsize_bytes = 0; /* macOS: the address space is huge by design, only resident memory counts */
    out->page_faults = (uint64_t)ti.pti_faults;
    out->cpu_ms = ns / 1000000;
    return 0;
}
#else
int proc_sample(pid_t pid, proc_sample_t *out)
{
    (void)pid;
    (void)out;
    return -1; /* no way to look inside a process on this system */
}
#endif
