// The worker's program cache: storing under <program>.<sha1>, finding, the folder scan a
// restart does, deleted files, and what is left behind by a download that never finished.

#include "worker.h"

#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

static char dir[64];

/* A fresh empty cache folder. */
static void fresh_cache(uint64_t limit)
{
    snprintf(dir, sizeof dir, "/tmp/cachetest_XXXXXX");
    CHECK(mkdtemp(dir) != NULL);
    /* The cache works with the real path of its folder (cache_init_at calls realpath). On macOS
     * /tmp is a link to /private/tmp, so compare against the resolved name, not the one we made. */
    char resolved[PATH_MAX];
    CHECK(realpath(dir, resolved) != NULL && strlen(resolved) < sizeof dir);
    memcpy(dir, resolved, strlen(resolved) + 1); /* (length checked just above) */
    CHECK(cache_init_at(dir, limit) == 0);
}

static void write_file(const char *path, size_t bytes, char fill)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    for (size_t i = 0; i < bytes; i++)
        fputc(fill, f);
    fclose(f);
}

/* Put a "program" of the given size into the cache the way a finished download does. */
static const char *store(const char *name, const char *hash, size_t bytes)
{
    char part[256];
    CHECK(cache_part_path(hash, 7, part, sizeof part) == 0);
    write_file(part, bytes, 'x');
    const char *at = cache_store(part, name, hash, bytes);
    CHECK(at != NULL);
    return at;
}

#define H1 "1111111111111111111111111111111111111111"
#define H2 "2222222222222222222222222222222222222222"

static void test_store_and_find(void)
{
    fresh_cache(1 << 20);
    CHECK(cache_find(H1) == NULL);

    const char *at = store("./tests/bin/hello", H1, 1000);
    char want[300];
    snprintf(want, sizeof want, "%s/hello." H1, dir); /* named by file name and hash */
    CHECK(strcmp(at, want) == 0);

    const char *found = cache_find(H1);
    CHECK(found && strcmp(found, want) == 0);
    struct stat st;
    CHECK(stat(want, &st) == 0 && (st.st_mode & 0100) && st.st_size == 1000); /* executable, right size */
    CHECK(cache_count() == 1 && cache_bytes() == 1000);

    CHECK(cache_find(H2) == NULL); /* a different hash is a different program, whatever its name */
    puts("ok  cache: stored as <program>.<sha1>, found by hash");
}

static void test_names_are_made_safe(void)
{
    fresh_cache(1 << 20);
    const char *at = store("/some/dir/we ird;na$me", H1, 10);
    CHECK(strchr(at + strlen(dir) + 1, '/') == NULL); /* still directly inside the cache folder */
    CHECK(strstr(at, "we_ird_na_me." H1) != NULL);
    puts("ok  cache: a program's name cannot escape the folder or hurt a shell");
}

static void test_deleted_file_is_noticed(void)
{
    fresh_cache(1 << 20);
    const char *at = store("hello", H1, 100);
    char path[300];
    snprintf(path, sizeof path, "%s", at);
    CHECK(cache_find(H1) != NULL);

    CHECK(unlink(path) == 0); /* someone deletes it behind our back */
    CHECK(cache_find(H1) == NULL);
    CHECK(cache_count() == 0); /* and the index forgot it */
    puts("ok  cache: a file that disappeared is reported as not cached");
}

static void test_duplicate_download_keeps_one(void)
{
    fresh_cache(1 << 20);
    store("hello", H1, 100);
    store("hello", H1, 100); /* the same program arrives twice */
    CHECK(cache_count() == 1);

    int files = 0;
    DIR *d = opendir(dir);
    for (struct dirent *e; (e = readdir(d));)
        if (e->d_name[0] != '.')
            files++;
    closedir(d);
    CHECK(files == 1);
    puts("ok  cache: the same program stored twice leaves one copy");
}

static void test_restart_scan(void)
{
    fresh_cache(1 << 20);
    store("alpha", H1, 100);
    store("beta", H2, 200);

    char rubbish[300]; /* a download that never finished */
    snprintf(rubbish, sizeof rubbish, "%s/." H1 ".9.part", dir);
    write_file(rubbish, 50, 'y');
    char other[300]; /* a file that is not ours */
    snprintf(other, sizeof other, "%s/notes.txt", dir);
    write_file(other, 5, 'z');

    CHECK(cache_init_at(dir, 1 << 20) == 0); /* "restart": same folder, empty index */
    CHECK(cache_count() == 2 && cache_bytes() == 300);
    CHECK(cache_find(H1) != NULL && cache_find(H2) != NULL);
    CHECK(access(rubbish, F_OK) != 0); /* the unfinished download is deleted... */
    CHECK(access(other, F_OK) == 0);   /* ...a stranger's file is left alone and not counted */

    sha1_hex_t hashes[8];
    size_t n = cache_hashes(hashes, 8);
    CHECK(n == 2);
    CHECK((strcmp(hashes[0].hex, H1) == 0 && strcmp(hashes[1].hex, H2) == 0) ||
          (strcmp(hashes[0].hex, H2) == 0 && strcmp(hashes[1].hex, H1) == 0));
    puts("ok  cache: a restart finds what is in the folder again and cleans up half downloads");
}

#define H3 "3333333333333333333333333333333333333333"

static int on_disk(const char *hash)
{
    return cache_find(hash) != NULL;
}

static void test_least_recently_used_goes_first(void)
{
    fresh_cache(2000);                       /* room for two of the three 700-byte programs */
    store("a", H1, 700);
    store("b", H2, 700);
    CHECK(cache_evict(H2) == 0);             /* 1400 bytes: under the limit */

    cache_touch(H1);                         /* a job starts from A: A is the recent one now */
    store("c", H3, 700);                     /* 2100 bytes: over the limit */
    CHECK(cache_evict(H3) == 1);

    CHECK(on_disk(H1) && on_disk(H3));       /* A (used lately) and C (just stored) stay... */
    CHECK(!on_disk(H2));                     /* ...B, the least recently used, goes */
    CHECK(cache_bytes() == 1400 && cache_count() == 2);
    puts("ok  eviction: the least recently used program goes, a touched one is spared");
}

static void test_evicted_file_is_really_deleted(void)
{
    fresh_cache(500);
    const char *old = store("old", H1, 400);
    char path[300];
    snprintf(path, sizeof path, "%s", old);
    store("new", H2, 400);
    CHECK(cache_evict(H2) == 1);
    CHECK(access(path, F_OK) != 0);
    puts("ok  eviction: the file is deleted from the folder, not just forgotten");
}

static void test_just_stored_and_pinned_programs_are_safe(void)
{
    fresh_cache(1000);
    store("big", H1, 3000);                  /* larger than the whole limit by itself */
    CHECK(cache_evict(H1) == 0 && on_disk(H1)); /* the one just stored is never evicted */

    fresh_cache(1000);
    store("running", H1, 600);
    cache_pin(H1);                           /* a running job uses it */
    store("other", H2, 600);
    CHECK(cache_evict(H2) == 0);             /* over the limit, but both are protected */
    CHECK(on_disk(H1) && on_disk(H2));

    cache_unpin(H1);                         /* the job ends: now it may go */
    store("third", H3, 100);
    CHECK(cache_evict(H3) == 1 && !on_disk(H1));
    puts("ok  eviction: the program just stored and any program a running job uses are never evicted");
}

static void test_eviction_keeps_going_until_it_fits(void)
{
    fresh_cache(1000);
    store("a", H1, 400);
    store("b", H2, 400);
    store("c", H3, 400);                     /* 1200 */
    CHECK(cache_evict(H3) == 1);             /* one is enough */
    CHECK(cache_bytes() == 800);

    store("d", "4444444444444444444444444444444444444444", 900);   /* 1700: two have to go */
    CHECK(cache_evict("4444444444444444444444444444444444444444") == 2);
    CHECK(cache_count() == 1);
    puts("ok  eviction: it goes on until the folder fits again");
}

static void test_a_relative_folder_becomes_absolute(void)
{
    /* The default folder is "cache", relative to where the worker was started. A job's child
       process changes directory before it copies its program, so every path handed out must
       be absolute. */
    char rel[64];
    snprintf(rel, sizeof rel, "cachetest_rel_%d", (int)getpid());
    CHECK(cache_init_at(rel, 1 << 20) == 0);

    char part[300];
    CHECK(cache_part_path(H1, 1, part, sizeof part) == 0);
    write_file(part, 10, 'x');
    const char *at = cache_store(part, "prog", H1, 10);
    CHECK(at != NULL && at[0] == '/');
    CHECK(access(at, F_OK) == 0);

    unlink(at);
    rmdir(rel);
    puts("ok  cache: a relative cache folder is turned into an absolute path");
}

int main(void)
{
    test_a_relative_folder_becomes_absolute();
    test_least_recently_used_goes_first();
    test_evicted_file_is_really_deleted();
    test_just_stored_and_pinned_programs_are_safe();
    test_eviction_keeps_going_until_it_fits();
    test_store_and_find();
    test_names_are_made_safe();
    test_deleted_file_is_noticed();
    test_duplicate_download_keeps_one();
    test_restart_scan();
    cache_shutdown();
    return 0;
}
