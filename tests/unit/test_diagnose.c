// Crash diagnosis: wait statuses in, plain words out.
// A wait status for "exited with code N" is N << 8; for "killed by signal S" it is S.

#include "diagnose.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static const char *say(int status)
{
    static char buf[160];
    diagnose_status(status, buf, sizeof buf);
    return buf;
}

int main(void)
{
    CHECK(strcmp(say(0 << 8), "Exited with code 0") == 0);
    CHECK(strcmp(say(1 << 8), "Exited with code 1") == 0);
    CHECK(strcmp(say(127 << 8), "Exited with code 127 (command not found)") == 0);
    puts("ok  exit codes, 127 explained");

    CHECK(strstr(say(SIGSEGV), "Terminated by signal") != NULL);
    CHECK(strstr(say(SIGSEGV), "(SIGSEGV - Segmentation Fault)") != NULL); /* the number is the platform's */
    CHECK(strstr(say(SIGFPE), "SIGFPE - Floating Point Exception") != NULL);
    CHECK(strstr(say(SIGABRT), "SIGABRT - Aborted") != NULL);
    CHECK(strstr(say(SIGKILL), "SIGKILL - Killed") != NULL);
    CHECK(strstr(say(SIGBUS), "SIGBUS - Bus Error") != NULL);
    CHECK(strstr(say(SIGTERM), "SIGTERM - Terminated") != NULL);
    puts("ok  common signals named in plain words");

    CHECK(strstr(say(SIGUSR1), "Terminated by signal") != NULL); /* not in the table: still said */
    CHECK(strstr(say(0x7f), "not understood") != NULL);          /* a stopped process is not an exit */
    puts("ok  other signals and odd statuses still get a sentence");

    char buf[64];
    CHECK(strcmp(signal_describe(SIGFPE, buf, sizeof buf), "SIGFPE - Floating Point Exception") == 0);
    puts("ok  signal_describe on its own");
    return 0;
}
