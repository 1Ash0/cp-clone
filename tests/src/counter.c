// A job that takes part in checkpointing: it counts from 1 to 100, 5 numbers a second, saves
// the number it has reached in $OSN_CHECKPOINT_DIR/state (written to a temporary file and
// renamed, so nobody ever reads half a checkpoint) and, if that file exists when it starts,
// carries on from there. On SIGTERM (a migration) it saves once more and leaves.
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static volatile sig_atomic_t told_to_stop;
static void on_term(int sig) { (void)sig; told_to_stop = 1; }

static void save(const char *dir, int n)
{
    char tmp[512], final[512];
    snprintf(tmp, sizeof tmp, "%s/state.tmp", dir);
    snprintf(final, sizeof final, "%s/state", dir);
    FILE *f = fopen(tmp, "w");
    if (!f) { perror("checkpoint"); return; }
    fprintf(f, "%d\n", n);
    fclose(f);
    rename(tmp, final);
}

int main(void)
{
    const char *dir = getenv("OSN_CHECKPOINT_DIR");
    int n = 0;
    if (!dir) { puts("no OSN_CHECKPOINT_DIR"); return 2; }

    char path[512];
    snprintf(path, sizeof path, "%s/state", dir);
    FILE *f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%d", &n) != 1) n = 0;
        fclose(f);
        printf("resumed from %d\n", n);
        fflush(stdout);
    }

    signal(SIGTERM, on_term);
    while (n < 100 && !told_to_stop) {
        n++;
        printf("count %d\n", n);
        fflush(stdout);
        save(dir, n);
        usleep(200 * 1000);
    }
    if (told_to_stop) {
        save(dir, n);
        puts("stopping on SIGTERM");
        return 0;
    }
    puts("done");
    return 0;
}
