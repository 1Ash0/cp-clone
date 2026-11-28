// Like chatter, but goes on for a minute: something to follow and then walk away from.
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    for (int i = 1; i <= 120; i++)
    {
        printf("tick %d\n", i);
        fflush(stdout);
        usleep(500 * 1000);
    }
    return 0;
}
