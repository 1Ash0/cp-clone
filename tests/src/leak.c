// Leaks memory steadily: about 20 MB a second, every page touched so it counts.
// Runs until something stops it (the time limit).
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void)
{
    for (;;)
    {
        size_t chunk = 4u << 20;
        char *p = malloc(chunk);
        if (!p)
            return 3;
        memset(p, 1, chunk);
        usleep(200 * 1000);
    }
}
