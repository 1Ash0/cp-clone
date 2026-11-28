// Prints ten numbered lines, 0.4 s apart (flushed, so they reach output.log at once).
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    for (int i = 1; i <= 10; i++)
    {
        printf("tick %d\n", i);
        fflush(stdout);
        usleep(400 * 1000);
    }
    return 0;
}
