#include "app.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

void buf_add(Buf *b, const void *data, size_t len)
{
    if (b->failed) return;
    if (b->len + len + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 1024;
        while (cap < b->len + len + 1) cap *= 2;
        char *p = realloc(b->data, cap);
        if (!p) {
            b->failed = true;
            return;
        }
        b->data = p;
        b->cap = cap;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    b->data[b->len] = 0;
}

void buf_str(Buf *b, const char *s) { buf_add(b, s, strlen(s)); }

void buf_fmt(Buf *b, const char *fmt, ...)
{
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof tmp) {
        b->failed = true;
        return;
    }
    buf_add(b, tmp, (size_t)n);
}

/* Length of the valid UTF-8 sequence at s, or 0. */
static int utf8_len(const unsigned char *s)
{
    int n = s[0] < 0x80 ? 1 : (s[0] & 0xe0) == 0xc0 ? 2 : (s[0] & 0xf0) == 0xe0 ? 3
          : (s[0] & 0xf8) == 0xf0 ? 4 : 0;
    for (int i = 1; i < n; i++)
        if ((s[i] & 0xc0) != 0x80) return 0;
    return n;
}

void buf_json(Buf *b, const char *str)
{
    buf_str(b, "\"");
    for (const unsigned char *s = (const unsigned char *)str; *s;) {
        int n = utf8_len(s);
        if (n == 0) { /* a broken byte would make the whole document unreadable */
            buf_str(b, "?");
            s++;
        } else if (*s == '"' || *s == '\\') {
            char esc[2] = {'\\', (char)*s++};
            buf_add(b, esc, 2);
        } else if (*s < 0x20) {
            buf_fmt(b, "\\u%04x", *s++);
        } else {
            buf_add(b, s, (size_t)n);
            s += n;
        }
    }
    buf_str(b, "\"");
}

void buf_free(Buf *b)
{
    free(b->data);
    memset(b, 0, sizeof *b);
}

bool make_dirs(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        mkdir(tmp, 0755);
        *p = '/';
    }
    return mkdir(tmp, 0755) == 0 || errno == EEXIST;
}

bool file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

uint64_t free_space(const char *path)
{
    struct statvfs v;
    if (statvfs(path, &v) != 0) return UINT64_MAX;
    return (uint64_t)v.f_bavail * (v.f_frsize ? v.f_frsize : v.f_bsize);
}

static uint64_t scan_dir(const char *dir, char *oldest, size_t oldest_size, int *count)
{
    uint64_t total = 0;
    time_t oldest_time = 0;
    *count = 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    for (struct dirent *e; (e = readdir(d));) {
        char path[768];
        struct stat st;
        size_t len = strlen(e->d_name);
        if (len > 5 && !strcmp(e->d_name + len - 5, ".part")) continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        total += (uint64_t)st.st_size;
        if ((*count)++ == 0 || st.st_mtime < oldest_time) {
            if (oldest) snprintf(oldest, oldest_size, "%s", path);
            oldest_time = st.st_mtime;
        }
    }
    closedir(d);
    return total;
}

uint64_t dir_size(const char *dir)
{
    int count;
    return scan_dir(dir, NULL, 0, &count);
}

void trim_dir(const char *dir, uint64_t max_bytes)
{
    for (int i = 0; i < 1000; i++) {
        char oldest[768] = "";
        int count;
        if (scan_dir(dir, oldest, sizeof oldest, &count) <= max_bytes || count < 2) return;
        if (unlink(oldest) != 0) return;
    }
}
