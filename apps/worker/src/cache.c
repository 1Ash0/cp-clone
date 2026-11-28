#include "worker.h"
#include "log.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

/* One program in the cache. */
typedef struct
{
    char hash[HASH_HEX_LEN];
    char path[512];
    uint64_t size;
    uint64_t last_used; /* from a counter, so order is exact even within one second */
    uint32_t pinned;    /* running jobs that were started from it */
} entry_t;

static struct
{
    char dir[256];
    uint64_t limit_bytes;
    entry_t *entries;
    size_t n, cap;
    uint64_t clock;
} cache;

/* ---------- the index ---------- */

static entry_t *find_entry(const char *hash)
{
    for (size_t i = 0; i < cache.n; i++)
        if (strcmp(cache.entries[i].hash, hash) == 0)
            return &cache.entries[i];
    return NULL;
}

static entry_t *add_entry(const char *hash, const char *path, uint64_t size)
{
    if (cache.n == cache.cap) {
        size_t ncap = cache.cap ? cache.cap * 2 : 16;
        entry_t *ne = realloc(cache.entries, ncap * sizeof *ne);
        if (!ne) return NULL;
        cache.entries = ne;
        cache.cap = ncap;
    }
    entry_t *e = &cache.entries[cache.n++];
    memset(e, 0, sizeof *e);
    snprintf(e->hash, sizeof e->hash, "%s", hash);
    snprintf(e->path, sizeof e->path, "%s", path);
    e->size = size;
    e->last_used = ++cache.clock;
    return e;
}

static void drop_entry(entry_t *e)
{
    *e = cache.entries[--cache.n];          /* order in the array does not matter */
}

/* ---------- start-up: the folder, and what a restart finds in it ---------- */

static int is_hash(const char *s)
{
    if (strlen(s) != HASH_HEX_LEN - 1) return 0;
    for (int i = 0; i < HASH_HEX_LEN - 1; i++)
        if (!isxdigit((unsigned char)s[i])) return 0;
    return 1;
}

typedef struct { char hash[HASH_HEX_LEN]; char path[512]; uint64_t size; time_t mtime; } found_t;

static int by_mtime(const void *a, const void *b)
{
    const found_t *x = a, *y = b;
    return (x->mtime > y->mtime) - (x->mtime < y->mtime);
}

/* Files are named <program>.<sha1>. Whatever follows that pattern is in the cache again;
   the oldest modification time becomes the least recently used (using a program touches
   its file, so the order survives a restart). Half-received downloads are rubbish. */
static void scan_folder(void)
{
    DIR *d = opendir(cache.dir);
    if (!d) return;

    found_t *found = NULL;
    size_t nfound = 0, cfound = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s", cache.dir, de->d_name);
        if (de->d_name[0] == '.') {
            if (strstr(de->d_name, ".part")) unlink(path);       /* a download that never finished */
            continue;
        }
        const char *dot = strrchr(de->d_name, '.');
        struct stat st;
        if (!dot || !is_hash(dot + 1) || stat(path, &st) < 0 || !S_ISREG(st.st_mode))
            continue;
        if (nfound == cfound) {
            cfound = cfound ? cfound * 2 : 16;
            found_t *nf = realloc(found, cfound * sizeof *nf);
            if (!nf) break;
            found = nf;
        }
        snprintf(found[nfound].hash, HASH_HEX_LEN, "%s", dot + 1);
        snprintf(found[nfound].path, sizeof found[nfound].path, "%s", path);
        found[nfound].size = (uint64_t)st.st_size;
        found[nfound].mtime = st.st_mtime;
        nfound++;
    }
    closedir(d);

    if (nfound > 0)                         /* (qsort on NULL is undefined, even for zero items) */
        qsort(found, nfound, sizeof *found, by_mtime);
    for (size_t i = 0; i < nfound; i++)
        if (!find_entry(found[i].hash))
            add_entry(found[i].hash, found[i].path, found[i].size);
    free(found);
}

int cache_init_at(const char *dir, uint64_t limit_bytes)
{
    free(cache.entries);
    memset(&cache, 0, sizeof cache);
    snprintf(cache.dir, sizeof cache.dir, "%s", dir);
    cache.limit_bytes = limit_bytes;

    if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
        log_line("WORKER", "ERROR: cannot create the cache folder '%s': %s", dir, strerror(errno));
        return -1;
    }

    /* Always work with the absolute path: a job's child process changes into the job's own
       directory before it copies its program, and a relative "cache/..." would be lost there. */
    char absolute[sizeof cache.dir];
    if (realpath(dir, absolute))
        snprintf(cache.dir, sizeof cache.dir, "%s", absolute);
    scan_folder();
    return 0;
}

int cache_init(void)
{
    const char *dir = getenv(ENV_CACHE_DIR);
    const char *mb = getenv(ENV_CACHE_SIZE_MB);
    uint64_t limit_mb = DEFAULT_CACHE_MB;
    if (mb && *mb) {
        char *end;
        unsigned long long v = strtoull(mb, &end, 10);
        if (*end == '\0' && v > 0) limit_mb = v;
        else log_line("WORKER", "WARNING: %s='%s' is not a size in MB, using %d", ENV_CACHE_SIZE_MB, mb, DEFAULT_CACHE_MB);
    }
    if (cache_init_at(dir && *dir ? dir : CACHE_DIR_DEFAULT, limit_mb << 20) < 0)
        return -1;
    log_line("WORKER", "Cache folder '%s', limit %lluMB, %zu program(s) already in it.",
             cache.dir, (unsigned long long)limit_mb, cache.n);
    return 0;
}

void cache_shutdown(void)
{
    free(cache.entries);
    memset(&cache, 0, sizeof cache);
}

/* ---------- using it ---------- */

const char *cache_find(const char *hash)
{
    entry_t *e = find_entry(hash);
    if (!e) return NULL;
    struct stat st;
    if (stat(e->path, &st) < 0) {           /* someone deleted it behind our back */
        log_line("WORKER", "Cached program %.8s... has disappeared from the cache folder", hash);
        drop_entry(e);
        return NULL;
    }
    return e->path;
}

void cache_touch(const char *hash)
{
    entry_t *e = find_entry(hash);
    if (!e) return;
    e->last_used = ++cache.clock;
    utimes(e->path, NULL);                  /* so the order is still known after a restart */
}

void cache_pin(const char *hash)   { entry_t *e = find_entry(hash); if (e) e->pinned++; }
void cache_unpin(const char *hash) { entry_t *e = find_entry(hash); if (e && e->pinned) e->pinned--; }

int cache_part_path(const char *hash, uint32_t job_id, char *out, size_t cap)
{
    return snprintf(out, cap, "%s/.%s.%u.part", cache.dir, hash, job_id) < (int)cap ? 0 : -1;
}

/* A file name that cannot do harm: the program's own name with odd characters replaced. */
static void safe_name(const char *program, char *out, size_t cap)
{
    const char *base = strrchr(program, '/');
    base = base ? base + 1 : program;
    size_t n = 0;
    for (; *base && n < cap - 1 && n < 100; base++)
        out[n++] = (isalnum((unsigned char)*base) || *base == '.' || *base == '-' || *base == '_') ? *base : '_';
    out[n] = '\0';
    if (n == 0) snprintf(out, cap, "program");
}

const char *cache_store(const char *part_path, const char *program, const char *hash, uint64_t size)
{
    entry_t *have = find_entry(hash);
    if (have && cache_find(hash)) {          /* two downloads of the same program finished: keep one */
        unlink(part_path);
        return have->path;
    }

    char name[128], path[512];
    safe_name(program, name, sizeof name);
    snprintf(path, sizeof path, "%s/%s.%s", cache.dir, name, hash);
    chmod(part_path, 0755);
    if (rename(part_path, path) < 0) {
        log_line("WORKER", "ERROR: cannot store '%s': %s", path, strerror(errno));
        unlink(part_path);
        return NULL;
    }
    entry_t *e = add_entry(hash, path, size);
    return e ? e->path : NULL;
}

size_t cache_hashes(sha1_hex_t *out, size_t max)
{
    size_t n = 0;
    for (size_t i = 0; i < cache.n && n < max; i++)
        snprintf(out[n++].hex, sizeof out[0].hex, "%s", cache.entries[i].hash);
    return n;
}

size_t cache_evict(const char *keep_hash)
{
    size_t evicted = 0;
    while (cache_bytes() > cache.limit_bytes)
    {
        /* The least recently used program that may go: not the one just stored, and not one
           that a running job was started from. */
        entry_t *victim = NULL;
        for (size_t i = 0; i < cache.n; i++)
        {
            entry_t *e = &cache.entries[i];
            if (e->pinned || (keep_hash && strcmp(e->hash, keep_hash) == 0))
                continue;
            if (!victim || e->last_used < victim->last_used)
                victim = e;
        }
        if (!victim)
            break;                          /* everything left is protected: stay over the limit */

        log_line("WORKER", "Cache over its limit (%lluMB of %lluMB): evicting %s",
                 (unsigned long long)(cache_bytes() >> 20), (unsigned long long)(cache.limit_bytes >> 20), victim->path);
        unlink(victim->path);
        drop_entry(victim);
        evicted++;
    }
    return evicted;
}

uint64_t cache_bytes(void)
{
    uint64_t total = 0;
    for (size_t i = 0; i < cache.n; i++)
        total += cache.entries[i].size;
    return total;
}

size_t cache_count(void) { return cache.n; }
