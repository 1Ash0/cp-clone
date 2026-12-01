// What does a job inherit from the worker? Checks that no descriptor above stderr is open
// (the worker's scheduler socket, say) and that stdin gives end-of-file at once instead of
// being the worker's own input. Exit 0 = clean, 1 = something leaked.
#include <poll.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
    int leaked = 0;
    for (int fd = 3; fd < 256; fd++) {
        struct stat st;
        if (fstat(fd, &st) == 0) {
            printf("descriptor %d is open: inherited from the worker\n", fd);
            leaked++;
        }
    }

    struct pollfd p = { .fd = STDIN_FILENO, .events = POLLIN };
    char c;
    if (poll(&p, 1, 300) <= 0 || read(STDIN_FILENO, &c, 1) != 0) {
        puts("stdin is not /dev/null: a read would wait for (or steal) the worker's input");
        leaked++;
    }
    if (!leaked)
        puts("nothing inherited: contained");
    return leaked ? 1 : 0;
}
