// Username rule shared by the client and the scheduler.

#include "protocol_defs.h"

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

int main(void)
{
    CHECK(username_valid("lordz"));
    CHECK(username_valid("a"));
    CHECK(username_valid("Dev_User-2"));
    CHECK(username_valid("first.last"));

    CHECK(!username_valid(""));
    CHECK(!username_valid("has space"));
    CHECK(!username_valid("semi;colon"));
    CHECK(!username_valid("../etc"));

    /* 31 chars is the longest that still fits with the NUL. */
    char name[MAX_USERNAME + 1];
    memset(name, 'x', sizeof name);
    name[MAX_USERNAME - 1] = '\0';
    CHECK(username_valid(name));
    name[MAX_USERNAME - 1] = 'x';
    name[MAX_USERNAME] = '\0';
    CHECK(!username_valid(name));

    puts("test_username: ok");
    return 0;
}
