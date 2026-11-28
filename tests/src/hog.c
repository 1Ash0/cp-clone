// Grabs memory 1 MB at a time. With a RAM limit, malloc must fail: exit 3.
// Gives up at 1 GB on its own so a missing limit cannot hurt the machine.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void)
{
    for (int mb = 1; mb <= 1024; mb++)
    {
        char *p = malloc(1 << 20);
        if (!p)
        {
            printf("malloc failed after %d MB: contained\n", mb - 1);
            return 3;
        }
        memset(p, 1, 1 << 20); /* touch it so it is really used */
    }
    printf("got 1024 MB: NOT contained\n");
    return 0;
}
