// The worker's program cache: storing under <program>.<sha1>, finding, the folder scan a
// restart does, deleted files, and what is left behind by a download that never finished.

#include "worker.h"

#include <dirent.h>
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

int main(void)
{
    test_store_and_find();
    test_names_are_made_safe();
    test_deleted_file_is_noticed();
    test_duplicate_download_keeps_one();
    test_restart_scan();
    cache_shutdown();
    return 0;
}
