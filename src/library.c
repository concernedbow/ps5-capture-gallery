/* Finds the console's captures.
 *
 * They live in <root>/{photo,video}/NPXS40087/<title id>/<batch>/<file>, next
 * to a .dat file that holds "<game name>_<YYYYMMDDHHMMSS>" at offset 0x44. The
 * layout isn't documented, so the walk only relies on photo/ and video/ and
 * treats everything else as a hint. */
#include "app.h"

#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define MAX_DEPTH 8
#define DAT_NAME_OFFSET 0x44

typedef struct {
    Item *items; /* sorted by path */
    size_t count, cap;
} List;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t scan_lock = PTHREAD_MUTEX_INITIALIZER;
static List current;
static time_t last_scan;

static bool is_title_id(const char *s, size_t len)
{
    if (len != 9) return false;
    for (int i = 0; i < 4; i++) if (!isupper((unsigned char)s[i])) return false;
    for (int i = 4; i < 9; i++) if (!isdigit((unsigned char)s[i])) return false;
    return strncmp(s, "NPXS", 4) != 0; /* system apps, the capture app itself included */
}

static void find_title_id(const char *path, char out[16])
{
    out[0] = 0;
    for (const char *p = path; *p;) {
        size_t n = strcspn(p, "/");
        if (is_title_id(p, n)) snprintf(out, 16, "%.*s", (int)n, p);
        p += n;
        while (*p == '/') p++;
    }
}

static bool parse_stamp(const char *s, int64_t *out)
{
    struct tm tm = {0};
    if (strlen(s) != 14 || strspn(s, "0123456789") != 14) return false;
    if (sscanf(s, "%4d%2d%2d%2d%2d%2d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour,
               &tm.tm_min, &tm.tm_sec) != 6)
        return false;
    if (tm.tm_year < 2013 || tm.tm_mon < 1 || tm.tm_mon > 12) return false;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    *out = (int64_t)timegm(&tm);
    return true;
}

static void read_dat(Item *it)
{
    char path[540], raw[sizeof it->title + 16] = {0};
    const char *dot = strrchr(it->path, '.');
    snprintf(path, sizeof path, "%.*s.dat", (int)(dot - it->path), it->path);
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(path, sizeof path, "%s.dat", it->path);
        f = fopen(path, "rb");
    }
    if (!f) return;
    size_t n = 0;
    if (fseek(f, DAT_NAME_OFFSET, SEEK_SET) == 0) n = fread(raw, 1, sizeof raw - 1, f);
    fclose(f);
    raw[n] = 0;

    char *us = strrchr(raw, '_');
    int64_t stamp;
    if (!us || !parse_stamp(us + 1, &stamp)) return; /* not the layout we know */
    *us = 0;
    if (raw[0]) snprintf(it->title, sizeof it->title, "%s", raw);
    /* The stamp has no time zone, so the file time is better unless the file
     * was copied or restored at some later date. */
    int64_t diff = it->mtime - stamp;
    if (diff > 26 * 3600 || diff < -26 * 3600) it->taken = stamp;
}

static bool wanted(const char *ext, Kind kind)
{
    static const char *photo[] = {"jpg", "jpeg", "png", "jxr", NULL};
    static const char *video[] = {"mp4", "webm", NULL};
    for (const char **e = kind == KIND_PHOTO ? photo : video; *e; e++)
        if (!strcmp(ext, *e)) return true;
    return false;
}

static int by_path(const void *a, const void *b)
{
    return strcmp(((const Item *)a)->path, ((const Item *)b)->path);
}

static void walk(const char *dir, Kind kind, int depth, const List *old, List *out)
{
    DIR *d = opendir(dir);
    if (!d) return;
    for (struct dirent *e; (e = readdir(d));) {
        if (e->d_name[0] == '.') continue;
        Item it = {.kind = kind};
        struct stat st;
        int n = snprintf(it.path, sizeof it.path, "%s/%s", dir, e->d_name);
        if (n < 0 || (size_t)n >= sizeof it.path || lstat(it.path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth < MAX_DEPTH) walk(it.path, kind, depth + 1, old, out);
            continue;
        }
        const char *dot = strrchr(e->d_name, '.');
        if (!S_ISREG(st.st_mode) || st.st_size == 0 || !dot || strlen(dot + 1) >= sizeof it.ext)
            continue;
        for (int i = 0; dot[i + 1]; i++) it.ext[i] = (char)tolower((unsigned char)dot[i + 1]);
        if (!wanted(it.ext, kind)) continue;

        it.size = (uint64_t)st.st_size;
        it.mtime = it.taken = (int64_t)st.st_mtime;
        const Item *known = old->count
            ? bsearch(&it, old->items, old->count, sizeof it, by_path) : NULL;
        if (known && known->size == it.size && known->mtime == it.mtime) {
            it = *known;
        } else {
            uint64_t h = 14695981039346656037ull;
            for (const char *p = it.path + strlen(g_media_root); *p; p++)
                h = (h ^ (unsigned char)*p) * 1099511628211ull;
            snprintf(it.id, sizeof it.id, "%016llx", (unsigned long long)h);
            find_title_id(it.path + strlen(g_media_root), it.title_id);
            read_dat(&it);
        }
        if (out->count == out->cap) {
            size_t cap = out->cap ? out->cap * 2 : 256;
            Item *p = realloc(out->items, cap * sizeof *p);
            if (!p) break;
            out->items = p;
            out->cap = cap;
        }
        out->items[out->count++] = it;
    }
    closedir(d);
}

void library_refresh(bool force)
{
    pthread_mutex_lock(&scan_lock);
    if (force || time(NULL) - last_scan >= 3 || time(NULL) < last_scan) {
        /* Only this function replaces the list, so reading it here is safe. */
        List fresh = {0};
        char dir[300];
        snprintf(dir, sizeof dir, "%s/photo", g_media_root);
        walk(dir, KIND_PHOTO, 0, &current, &fresh);
        snprintf(dir, sizeof dir, "%s/video", g_media_root);
        walk(dir, KIND_VIDEO, 0, &current, &fresh);
        if (fresh.count) qsort(fresh.items, fresh.count, sizeof(Item), by_path);

        pthread_mutex_lock(&lock);
        List old = current;
        current = fresh;
        pthread_mutex_unlock(&lock);
        free(old.items);
        last_scan = time(NULL);
    }
    pthread_mutex_unlock(&scan_lock);
}

bool library_find(const char *id, Item *out)
{
    bool found = false;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < current.count && !found; i++) {
        if (strcmp(current.items[i].id, id)) continue;
        *out = current.items[i];
        found = true;
    }
    pthread_mutex_unlock(&lock);
    return found;
}

void library_json(Buf *out)
{
    pthread_mutex_lock(&lock);
    buf_str(out, "[");
    for (size_t i = 0; i < current.count; i++) {
        const Item *it = &current.items[i];
        buf_fmt(out, "%s{\"id\":\"%s\",\"kind\":\"%s\",\"ext\":\"%s\",\"size\":%llu,\"mtime\":%lld,"
                "\"taken\":%lld,\"titleId\":\"%s\",\"title\":",
                i ? "," : "", it->id, it->kind == KIND_PHOTO ? "photo" : "video", it->ext,
                (unsigned long long)it->size, (long long)it->mtime, (long long)it->taken,
                it->title_id);
        buf_json(out, it->title);
        buf_str(out, "}");
    }
    buf_str(out, "]");
    pthread_mutex_unlock(&lock);
}

/* "ASTRO's PLAYROOM 2026-03-19 21.14.11.jpg", safe in a header and on any OS. */
void item_filename(const Item *it, const char *ext, char *out, size_t size)
{
    char name[100];
    const char *src = it->title[0] ? it->title : it->title_id[0] ? it->title_id : "PS5 capture";
    size_t n = 0;
    for (const char *p = src; *p && n < sizeof name - 1; p++) {
        unsigned char c = (unsigned char)*p;
        if (c >= 0x80 || c < 0x20 || strchr("\"\\/:*?<>|%;", c)) continue;
        name[n++] = (char)c;
    }
    while (n && name[n - 1] == ' ') n--;
    name[n] = 0;
    time_t t = (time_t)it->taken;
    struct tm tm;
    gmtime_r(&t, &tm);
    char when[32];
    strftime(when, sizeof when, "%Y-%m-%d %H.%M.%S", &tm);
    snprintf(out, size, "%s %s.%s", n ? name : "PS5 capture", when, ext);
}
