// CPU load as a percentage: load average divided by cores, times 100, capped.

#include "load.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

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

int main(void)
{
    CHECK(load_percent(0.0, 4) == 0);
    CHECK(load_percent(1.0, 4) == 25);
    CHECK(load_percent(0.5, 4) == 13);  /* 12.5 rounds up */
    CHECK(load_percent(4.0, 4) == 100);
    CHECK(load_percent(9.7, 4) == 100); /* capped: an overloaded machine is "100%", not 242% */
    puts("ok  load average / cores, as a capped percentage");

    CHECK(load_percent(-1.0, 4) == 0);  /* nonsense in, idle out */
    CHECK(load_percent(NAN, 4) == 0);
    CHECK(load_percent(2.0, 0) == 100); /* zero cores counts as one */
    puts("ok  odd inputs do not break it");

    uint8_t now = cpu_load_now();       /* the real thing: just must be a valid percentage */
    CHECK(now <= 100);
    puts("ok  this machine's load is readable");
    return 0;
}
