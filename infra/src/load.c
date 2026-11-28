#include "load.h"

#include <stdlib.h>
#include <unistd.h>

uint8_t load_percent(double load1, long cores)
{
    if (cores < 1)
        cores = 1;
    if (!(load1 > 0)) /* zero, negative, or NaN */
        return 0;
    double pct = load1 / (double)cores * 100.0;
    return pct >= 100.0 ? 100 : (uint8_t)(pct + 0.5);
}

uint8_t cpu_load_now(void)
{
    double avg[1];
    if (getloadavg(avg, 1) < 1)
        return 0; /* unknown: report "not busy" rather than fail the heartbeat */
    return load_percent(avg[0], sysconf(_SC_NPROCESSORS_ONLN));
}
