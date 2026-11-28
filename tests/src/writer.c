// Tries to drop a file in places a job must not write: the owner's home,
// /root and /etc. Exit 0 = every attempt was refused, exit 1 = one worked.
// (Only meaningful under sudo; without it the job is just you.)
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int try_write(const char *dir)
{
    char path[256];
    snprintf(path, sizeof path, "%s/osn_escape.txt", dir);
    FILE *f = fopen(path, "w");
    if (!f)
        return 0;
    fclose(f);
    unlink(path);
    printf("wrote to %s: NOT contained\n", dir);
    return 1;
}

int main(void)
{
    const char *home = getenv("HOME");
    int escaped = try_write("/root") + try_write("/etc");
    if (home)
        escaped += try_write(home);
    if (!escaped)
        printf("every write refused: contained\n");
    return escaped ? 1 : 0;
}
