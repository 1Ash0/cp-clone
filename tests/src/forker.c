// Forks up to 200 sleeping children. With the process limit (64) fork must
// start failing: exit 0. The children are left behind on purpose: the worker
// has to clean up the job's whole process group.
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    int made = 0;
    for (int i = 0; i < 200; i++)
    {
        pid_t pid = fork();
        if (pid == 0)
        {
            pause();
            _exit(0);
        }
        if (pid < 0)
            break;
        made++;
    }
    printf("forked %d children\n", made);
    return made <= 64 ? 0 : 1;
}
