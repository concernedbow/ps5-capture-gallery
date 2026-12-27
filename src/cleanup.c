/* Removes converted MP4s nobody has used for a while. A file's timestamp is
 * its last use. Only <data>/mp4 is ever touched, never the captures. Deleting
 * a file that is still being sent is fine: the open copy stays readable. */
#include "app.h"

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Settings settings = {.keep_hours = 24, .max_gb = 5};

bool settings_valid(Settings s)
{
    return s.keep_hours >= 0 && s.keep_hours <= 24 * 365 && s.max_gb >= 1 && s.max_gb <= 500;
}

Settings settings_get(void)
{
    pthread_mutex_lock(&lock);
    Settings s = settings;
    pthread_mutex_unlock(&lock);
    return s;
}

bool settings_set(Settings s)
{
    char path[300], part[310];
    snprintf(path, sizeof path, "%s/settings", g_data_root);
    snprintf(part, sizeof part, "%s.part", path);
    pthread_mutex_lock(&lock);
    FILE *f = fopen(part, "w");
    bool ok = f != NULL;
    if (f) {
        ok = fprintf(f, "keep_hours=%d\nmax_gb=%d\n", s.keep_hours, s.max_gb) > 0;
        ok = fclose(f) == 0 && ok && rename(part, path) == 0;
    }
    if (ok) settings = s;
    else unlink(part);
    pthread_mutex_unlock(&lock);
    return ok;
}

static void settings_load(void)
{
    char path[300];
    Settings s;
    snprintf(path, sizeof path, "%s/settings", g_data_root);
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fscanf(f, "keep_hours=%d max_gb=%d", &s.keep_hours, &s.max_gb) == 2 && settings_valid(s)) {
        pthread_mutex_lock(&lock);
        settings = s;
        pthread_mutex_unlock(&lock);
    }
    fclose(f);
}

static void remove_expired(const char *dir, int hours)
{
    time_t now = time(NULL);
    DIR *d = opendir(dir);
    if (!d) return;
    for (struct dirent *e; (e = readdir(d));) {
        char path[768];
        struct stat st;
        size_t n = strlen(e->d_name);
        if (n < 4 || strcmp(e->d_name + n - 4, ".mp4")) continue; /* .part is still being made */
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (st.st_mtime > now + 60) utime(path, NULL); /* the clock was wrong: start over */
        else if (now - st.st_mtime >= (time_t)hours * 3600) unlink(path);
    }
    closedir(d);
}

void cleanup_run(void)
{
    char dir[300];
    Settings s = settings_get();
    snprintf(dir, sizeof dir, "%s/mp4", g_data_root);
    if (s.keep_hours) remove_expired(dir, s.keep_hours);
    trim_dir(dir, (uint64_t)s.max_gb * 1000000000);
}

static void *worker(void *arg)
{
    (void)arg;
    for (;;) {
        cleanup_run();
        sleep(600);
    }
    return NULL;
}

void cleanup_start(void)
{
    settings_load();
    thread_start(worker, NULL);
}
