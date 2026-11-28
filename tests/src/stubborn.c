/* A job that ignores SIGTERM: the worker has to use SIGKILL (migration: after 2 s). */
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    signal(SIGTERM, SIG_IGN);
    puts("stubborn: ignoring SIGTERM");
    fflush(stdout);
    for (;;)
        sleep(1);
}
