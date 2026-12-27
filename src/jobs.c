/* One conversion runs at a time (it already uses every core), others queue. */
#include "app.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <utime.h>

#define MAX_JOBS 128
#define KEEP_FREE (2ull << 30)

typedef enum { FREE, QUEUED, RUNNING, FAILED } State;

typedef struct {
    State state;
    unsigned seq;
    Item item;
    ConvertOpts opts;
    ConvertCtl ctl;
    const char *error;
} Job;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t added = PTHREAD_COND_INITIALIZER;
static Job jobs[MAX_JOBS];
static unsigned next_seq;

bool convert_opts_parse(const char *mode, const char *height, ConvertOpts *out)
{
    out->max_height = 0;
    if (!strcmp(mode, "copy")) {
        out->mode = MODE_COPY;
        return true;
    }
    if (*mode && strcmp(mode, "h264")) return false;
    out->mode = MODE_H264;
    if (!*height || !strcmp(height, "0")) return true;
    out->max_height = atoi(height);
    return out->max_height == 1080 || out->max_height == 720;
}

void mp4_path(const Item *it, ConvertOpts o, char *out, size_t size)
{
    snprintf(out, size, "%s/mp4/%s-%llx-%s%d.mp4", g_data_root, it->id,
             (unsigned long long)it->mtime ^ (it->size << 20), o.mode == MODE_COPY ? "copy" : "h264-",
             o.max_height);
}

static Job *find(const char *id, ConvertOpts o)
{
    for (int i = 0; i < MAX_JOBS; i++)
        if (jobs[i].state != FREE && !strcmp(jobs[i].item.id, id) && jobs[i].opts.mode == o.mode &&
            jobs[i].opts.max_height == o.max_height)
            return &jobs[i];
    return NULL;
}

const char *job_submit(const Item *it, ConvertOpts o)
{
    char path[700];
    const char *err = NULL;
    mp4_path(it, o, path, sizeof path);
    if (file_exists(path)) {
        utime(path, NULL); /* wanted again, so keep it longer */
        return NULL;
    }
    if (free_space(g_data_root) < it->size * 2 + KEEP_FREE)
        return "The console doesn't have enough free space to convert this clip.";
    pthread_mutex_lock(&lock);
    Job *j = find(it->id, o), *slot = j;
    if (!j || j->state == FAILED) {
        for (int i = 0; i < MAX_JOBS && !slot; i++) if (jobs[i].state == FREE) slot = &jobs[i];
        for (int i = 0; i < MAX_JOBS && !slot; i++) if (jobs[i].state == FAILED) slot = &jobs[i];
        if (slot) {
            memset(slot, 0, sizeof *slot);
            slot->item = *it;
            slot->opts = o;
            slot->seq = next_seq++;
            slot->state = QUEUED;
            pthread_cond_signal(&added);
        } else {
            err = "Too many conversions are waiting.";
        }
    }
    pthread_mutex_unlock(&lock);
    return err;
}

void job_cancel(const char *id, ConvertOpts o)
{
    pthread_mutex_lock(&lock);
    Job *j = find(id, o);
    if (j && j->state == RUNNING) j->ctl.cancel = true;
    else if (j) j->state = FREE;
    pthread_mutex_unlock(&lock);
}

void job_status_json(const Item *it, ConvertOpts o, Buf *out)
{
    char path[700];
    mp4_path(it, o, path, sizeof path);
    pthread_mutex_lock(&lock);
    Job *j = find(it->id, o);
    if (j && j->state == QUEUED) {
        int ahead = 0;
        for (int i = 0; i < MAX_JOBS; i++)
            ahead += jobs[i].state == RUNNING || (jobs[i].state == QUEUED && jobs[i].seq < j->seq);
        buf_fmt(out, "{\"state\":\"queued\",\"ahead\":%d}", ahead);
    } else if (j && j->state == RUNNING) {
        buf_fmt(out, "{\"state\":\"running\",\"progress\":%.3f}", j->ctl.permille / 1000.0);
    } else if (j && j->state == FAILED) {
        buf_str(out, "{\"state\":\"failed\",\"error\":");
        buf_json(out, j->error);
        buf_str(out, "}");
    } else {
        buf_fmt(out, "{\"state\":\"%s\"}", file_exists(path) ? "done" : "none");
    }
    pthread_mutex_unlock(&lock);
}

static void *worker(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&lock);
    for (;;) {
        Job *j = NULL;
        for (int i = 0; i < MAX_JOBS; i++)
            if (jobs[i].state == QUEUED && (!j || jobs[i].seq < j->seq)) j = &jobs[i];
        if (!j) {
            pthread_cond_wait(&added, &lock);
            continue;
        }
        j->state = RUNNING;
        pthread_mutex_unlock(&lock);

        /* A running job's slot is only ever touched through ctl. */
        char path[700], part[720], dir[300];
        mp4_path(&j->item, j->opts, path, sizeof path);
        snprintf(part, sizeof part, "%s.part", path);
        snprintf(dir, sizeof dir, "%s/mp4", g_data_root);
        make_dirs(dir);
        cleanup_run(); /* make room first */
        const char *err = convert_file(j->item.path, part, j->opts, &j->ctl);
        if (!err && !j->ctl.cancel && rename(part, path) != 0) err = "The MP4 couldn't be saved.";
        if (err || j->ctl.cancel) unlink(part);
        else cleanup_run();

        pthread_mutex_lock(&lock);
        j->error = err;
        j->state = err && !j->ctl.cancel ? FAILED : FREE;
    }
    return NULL;
}

void jobs_start(void) { thread_start(worker, NULL); }
