#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define APP_NAME "PS5 Capture Gallery"
#define HTTP_PORT 8690
#define HTTPS_PORT 8691

#ifndef VERSION
#define VERSION "dev"
#endif

/* ---- platform.c ---------------------------------------------------------- */

extern char g_media_root[256]; /* holds photo/ and video/ */
extern char g_data_root[256];  /* our certificate and caches */
extern int g_http_port, g_https_port;

void platform_init(void);
void platform_notify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
bool platform_local_ip(char out[16]);
int platform_cpu_count(void);
void platform_random(void *buf, size_t len);
int thread_start(void *(*fn)(void *), void *arg); /* detached */

/* ---- buf.c --------------------------------------------------------------- */

typedef struct {
    char *data;
    size_t len, cap;
    bool failed;
} Buf;

void buf_add(Buf *b, const void *data, size_t len);
void buf_str(Buf *b, const char *s);
void buf_fmt(Buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void buf_json(Buf *b, const char *s); /* quoted and escaped */
void buf_free(Buf *b);

bool make_dirs(const char *path);
bool file_exists(const char *path);
uint64_t free_space(const char *path);
/* Deletes the oldest files in dir until it holds at most max_bytes. The newest
 * one always stays, and .part files are left out. */
void trim_dir(const char *dir, uint64_t max_bytes);
uint64_t dir_size(const char *dir);

/* ---- library.c ----------------------------------------------------------- */

typedef enum { KIND_PHOTO, KIND_VIDEO } Kind;

typedef struct {
    char id[17];
    Kind kind;
    char path[512];
    char title_id[16];
    char title[160];
    char ext[8]; /* lower case, no dot */
    uint64_t size;
    int64_t mtime; /* of the file */
    int64_t taken; /* when it was captured, as best we know */
} Item;

void library_refresh(bool force);
bool library_find(const char *id, Item *out);
void library_json(Buf *out);
void item_filename(const Item *it, const char *ext, char *out, size_t size);

/* ---- tonemap.c ----------------------------------------------------------- */

struct AVFrame;
typedef struct ToneMapper ToneMapper;

/* Linear BT.709 light in nits -> display ready sRGB, 0..1. */
void tonemap_nits(float rgb[3]);
float pq_to_nits(float v);
void bt2020_to_bt709(float rgb[3]);

bool frame_is_hdr(const struct AVFrame *f);
ToneMapper *tonemapper_new(int threads, bool hlg);
/* 10 bit 4:2:0 HDR in, 8 bit 4:2:0 BT.709 out (dst must be allocated). */
void tonemapper_run(ToneMapper *t, const struct AVFrame *src, struct AVFrame *dst);
void tonemapper_free(ToneMapper *t);

/* ---- image.c / jxr.c ----------------------------------------------------- */

/* Makes (or finds cached) a JPEG of the item no larger than max_side. */
bool image_get(const Item *it, int max_side, char *path, size_t path_size);
struct AVFrame *jxr_decode(const char *path); /* RGB24 */

/* ---- convert.c ----------------------------------------------------------- */

typedef enum { MODE_H264, MODE_COPY } ConvertMode;

typedef struct {
    ConvertMode mode;
    int max_height; /* 0 keeps the original size */
} ConvertOpts;

typedef struct {
    atomic_bool cancel;
    atomic_int permille;
} ConvertCtl;

/* Returns NULL on success or a message for the user. */
const char *convert_file(const char *src, const char *dst, ConvertOpts opts, ConvertCtl *ctl);

/* ---- jobs.c -------------------------------------------------------------- */

void jobs_start(void);
bool convert_opts_parse(const char *mode, const char *height, ConvertOpts *out);
void mp4_path(const Item *it, ConvertOpts o, char *out, size_t size);
const char *job_submit(const Item *it, ConvertOpts o); /* NULL or an error */
void job_cancel(const char *id, ConvertOpts o);
void job_status_json(const Item *it, ConvertOpts o, Buf *out);

/* ---- cleanup.c ----------------------------------------------------------- */

typedef struct {
    int keep_hours; /* 0 keeps MP4s until the size limit is reached */
    int max_gb;
} Settings;

bool settings_valid(Settings s);
Settings settings_get(void);
bool settings_set(Settings s); /* also saves them */
void cleanup_run(void);
void cleanup_start(void);

/* ---- tls.c / http.c / routes.c ------------------------------------------- */

typedef struct TlsConn TlsConn;

bool tls_init(void);
bool tls_ready(void);
bool tls_ca_der(const unsigned char **der, size_t *len);
/* Issues a new server certificate if the console's address has changed. */
void tls_update_ip(const char *ip);
TlsConn *tls_accept(int fd);
long tls_read(TlsConn *c, void *buf, size_t len);
bool tls_write(TlsConn *c, const void *buf, size_t len);
void tls_close(TlsConn *c);

typedef struct {
    int fd;
    TlsConn *tls;
    char method[8];
    char path[512];   /* decoded, no query */
    char query[1024]; /* raw */
    char host[128];
    char range[64];
    char if_none_match[80];
    bool app_header; /* X-Gallery was sent, so this isn't a cross-site form */
    bool keep_alive;
} Request;

bool query_get(const Request *r, const char *key, char *out, size_t size);
bool respond(Request *r, int status, const char *type, const void *body, size_t len,
             const char *extra_headers);
bool respond_file(Request *r, const char *path, const char *type, const char *download_name,
                  bool immutable);
bool route(Request *r); /* false closes the connection */
bool http_listen(int port, bool tls);

typedef struct {
    const char *path;
    const char *type;
    const unsigned char *data;
    size_t len;
    const char *etag;
} Asset;
extern const Asset g_assets[];
extern const size_t g_asset_count;
