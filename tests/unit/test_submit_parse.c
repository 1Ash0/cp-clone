// The client's `submit` command line: flags in, wire struct out, helpful errors.

#include "client.h"

#include <arpa/inet.h>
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

/* Parse a command line given as one string ("submit ls -cores 1 ..."). */
static int parse(const char *line, submit_t *out, char *err, size_t cap)
{
    char copy[512];
    snprintf(copy, sizeof copy, "%s", line);
    char *argv[32];
    int argc = 0;
    for (char *t = strtok(copy, " "); t && argc < 32; t = strtok(NULL, " "))
        argv[argc++] = t;
    return parse_submit(argc, argv, out, err, cap);
}

#define BASE "submit ls -cores 1 -ram 100 -time 5 -prio 2"

static void test_basics(void)
{
    submit_t j;
    char err[300];
    CHECK(parse(BASE, &j, err, sizeof err) == 0);
    CHECK(strcmp(j.binary, "ls") == 0 && ntohl(j.cores) == 1 && ntohl(j.ram_mb) == 100);
    CHECK(ntohl(j.time_sec) == 5 && j.prio == 2 && ntohl(j.gpu) == 0);
    CHECK(j.n_deps == 0 && j.n_dep_groups == 0 && ntohl(j.group_id) == 0);

    CHECK(parse("submit ls -cores 1 -ram 100 -time 5", &j, err, sizeof err) == -1); /* -prio is required */
    CHECK(strstr(err, "-prio is required") != NULL);
    puts("ok  the basic flags, and -prio is required");
}

static void test_dependencies(void)
{
    submit_t j;
    char err[300];

    CHECK(parse(BASE " -depends-on 1", &j, err, sizeof err) == 0);
    CHECK(j.n_deps == 1 && ntohl(j.dep_job[0]) == 1 && j.n_dep_groups == 0);

    CHECK(parse(BASE " -depends-on 1,2,g3,40 -group 9", &j, err, sizeof err) == 0);
    CHECK(j.n_deps == 3 && ntohl(j.dep_job[0]) == 1 && ntohl(j.dep_job[1]) == 2 && ntohl(j.dep_job[2]) == 40);
    CHECK(j.n_dep_groups == 1 && ntohl(j.dep_group[0]) == 3);
    CHECK(ntohl(j.group_id) == 9);

    CHECK(parse(BASE " -depends-on 1 -depends-on g2", &j, err, sizeof err) == 0); /* repeating adds */
    CHECK(j.n_deps == 1 && j.n_dep_groups == 1);
    puts("ok  -depends-on takes job ids and g<group>, -group sets the group");
}

static void test_bad_dependencies(void)
{
    submit_t j;
    char err[300];
    const char *bad[] = {" -depends-on", " -depends-on x", " -depends-on 0", " -depends-on g",
                         " -depends-on gx", " -depends-on -3", " -depends-on 1,x", " -depends-on ,",
                         " -group", " -group 0", " -group -1", " -group abc"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
    {
        char line[200];
        snprintf(line, sizeof line, BASE "%s", bad[i]);
        CHECK(parse(line, &j, err, sizeof err) == -1);
        CHECK(strlen(err) > 0);
    }
    puts("ok  malformed dependency lists and group ids are refused");
}

static void test_every(void)
{
    submit_t j;
    char err[300];
    CHECK(parse(BASE, &j, err, sizeof err) == 0 && ntohl(j.every_sec) == 0); /* a normal job */
    CHECK(parse(BASE " -every 30", &j, err, sizeof err) == 0 && ntohl(j.every_sec) == 30);
    CHECK(parse(BASE " -every 0", &j, err, sizeof err) == -1);
    CHECK(parse(BASE " -every x", &j, err, sizeof err) == -1);
    CHECK(parse(BASE " -every", &j, err, sizeof err) == -1);
    /* the other flags still work next to it: they apply to every copy */
    CHECK(parse(BASE " -every 10 -group 4 -gpu 1", &j, err, sizeof err) == 0);
    CHECK(ntohl(j.every_sec) == 10 && ntohl(j.group_id) == 4 && ntohl(j.gpu) == 1);
    puts("ok  -every makes a cron template request, 0 and junk are refused");
}

static void test_preemptible(void)
{
    submit_t j;
    char err[300];
    CHECK(parse(BASE, &j, err, sizeof err) == 0 && j.preemptible == 0);
    CHECK(parse(BASE " -preemptible", &j, err, sizeof err) == 0 && j.preemptible == 1);
    /* a flag without a value in the middle must not swallow the next option */
    CHECK(parse("submit ls -preemptible -cores 2 -ram 100 -time 5 -prio 3 -gpu 1", &j, err, sizeof err) == 0);
    CHECK(j.preemptible == 1 && ntohl(j.cores) == 2 && j.prio == 3 && ntohl(j.gpu) == 1);
    CHECK(parse(BASE " -preemptible -every 30 -group 2", &j, err, sizeof err) == 0);
    CHECK(j.preemptible == 1 && ntohl(j.every_sec) == 30 && ntohl(j.group_id) == 2);
    puts("ok  -preemptible is a flag without a value and does not disturb the other options");
}

static void test_too_many(void)
{
    submit_t j;
    char err[300];
    char line[512] = BASE " -depends-on 1";
    for (int i = 2; i <= MAX_DEPS; i++) /* exactly MAX_DEPS job ids: fine */
        snprintf(line + strlen(line), sizeof line - strlen(line), ",%d", i);
    CHECK(parse(line, &j, err, sizeof err) == 0 && j.n_deps == MAX_DEPS);

    snprintf(line + strlen(line), sizeof line - strlen(line), ",%d", MAX_DEPS + 1); /* one more */
    CHECK(parse(line, &j, err, sizeof err) == -1);
    CHECK(strstr(err, "TOO_MANY_DEPS") != NULL);

    char groups[512] = BASE " -depends-on g1"; /* groups have their own limit */
    for (int i = 2; i <= MAX_DEPS + 1; i++)
        snprintf(groups + strlen(groups), sizeof groups - strlen(groups), ",g%d", i);
    CHECK(parse(groups, &j, err, sizeof err) == -1 && strstr(err, "TOO_MANY_DEPS") != NULL);
    puts("ok  more than MAX_DEPS job ids (or groups) is TOO_MANY_DEPS, on the client");
}

int main(void)
{
    test_basics();
    test_dependencies();
    test_bad_dependencies();
    test_every();
    test_preemptible();
    test_too_many();
    return 0;
}
