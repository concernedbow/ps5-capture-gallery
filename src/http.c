/* A small HTTP/1.1 server: one thread per connection, keep-alive, ranges. */
#include "app.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_CONNECTIONS 64
#define MAX_HEADER 8192
#define CHUNK (256 * 1024)

static atomic_int connections;

static bool conn_write(Request *r, const void *data, size_t len)
{
    if (r->tls) return tls_write(r->tls, data, len);
    for (const char *p = data; len;) {
        ssize_t n = send(r->fd, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static long conn_read(Request *r, void *buf, size_t len)
{
    if (r->tls) return tls_read(r->tls, buf, len);
    ssize_t n;
    do n = recv(r->fd, buf, len, 0); while (n < 0 && errno == EINTR);
    return n > 0 ? (long)n : -1;
}

static int hex(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10
                                                                              : -1;
}

static bool url_decode(const char *s, size_t len, char *out, size_t size)
{
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        int c = (unsigned char)s[i];
        if (c == '%') {
            int a = i + 2 < len ? hex(s[i + 1]) : -1;
            int b = a >= 0 ? hex(s[i + 2]) : -1;
            if (a < 0 || b < 0) return false;
            c = a * 16 + b;
            i += 2;
        }
        if (c == 0 || n + 1 >= size) return false;
        out[n++] = (char)c;
    }
    out[n] = 0;
    return true;
}

bool query_get(const Request *r, const char *key, char *out, size_t size)
{
    size_t klen = strlen(key);
    out[0] = 0;
    for (const char *p = r->query; *p;) {
        size_t n = strcspn(p, "&");
        if (n > klen && p[klen] == '=' && !strncmp(p, key, klen))
            return url_decode(p + klen + 1, n - klen - 1, out, size);
        p += n;
        if (*p == '&') p++;
    }
    return false;
}

static const char *reason(int status)
{
    switch (status) {
    case 200: return "OK";
    case 206: return "Partial Content";
    case 302: return "Found";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 416: return "Range Not Satisfiable";
    case 503: return "Service Unavailable";
    default: return "Error";
    }
}

static bool send_head(Request *r, int status, const char *type, uint64_t len, const char *extra)
{
    Buf b = {0};
    buf_fmt(&b, "HTTP/1.1 %d %s\r\n", status, reason(status));
    if (type) buf_fmt(&b, "Content-Type: %s\r\n", type);
    if (status != 304) buf_fmt(&b, "Content-Length: %llu\r\n", (unsigned long long)len);
    buf_str(&b, "X-Content-Type-Options: nosniff\r\nReferrer-Policy: no-referrer\r\n");
    if (extra) buf_str(&b, extra);
    buf_fmt(&b, "Connection: %s\r\n\r\n", r->keep_alive ? "keep-alive" : "close");
    bool ok = !b.failed && conn_write(r, b.data, b.len);
    buf_free(&b);
    return ok;
}

bool respond(Request *r, int status, const char *type, const void *body, size_t len,
             const char *extra)
{
    if (!send_head(r, status, type, len, extra)) return false;
    return !strcmp(r->method, "HEAD") || len == 0 || conn_write(r, body, len);
}

/* Returns 0 for no usable range, 1 for a valid one, -1 for unsatisfiable. */
static int parse_range(const char *s, uint64_t size, uint64_t *first, uint64_t *last)
{
    char *end;
    if (strncmp(s, "bytes=", 6) || strchr(s, ',')) return 0;
    s += 6;
    if (*s == '-') {
        if (!isdigit((unsigned char)s[1])) return 0;
        uint64_t n = strtoull(s + 1, &end, 10);
        if (*end) return 0;
        if (n == 0) return -1;
        *first = n >= size ? 0 : size - n;
        *last = size - 1;
        return 1;
    }
    if (!isdigit((unsigned char)*s)) return 0;
    *first = strtoull(s, &end, 10);
    if (*end != '-') return 0;
    *last = size - 1;
    if (end[1]) {
        if (!isdigit((unsigned char)end[1])) return 0;
        uint64_t n = strtoull(end + 1, &end, 10);
        if (*end || n < *first) return 0;
        if (n < *last) *last = n;
    }
    return *first < size ? 1 : -1;
}

bool respond_file(Request *r, const char *path, const char *type, const char *download_name,
                  bool immutable)
{
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        if (fd >= 0) close(fd);
        return respond(r, 404, "text/plain", "Not found", 9, NULL);
    }
    uint64_t size = (uint64_t)st.st_size, first = 0, last = size - 1;
    char etag[64], extra[512];
    /* Not the time: using an MP4 updates it, and players give up if the tag
     * changes between two ranges of one file. */
    snprintf(etag, sizeof etag, "\"%llx-%llx\"", (unsigned long long)size,
             (unsigned long long)st.st_ino);
    int n = snprintf(extra, sizeof extra, "Accept-Ranges: bytes\r\nETag: %s\r\nCache-Control: %s\r\n",
                     etag, immutable ? "private, max-age=31536000, immutable" : "no-cache");
    if (download_name)
        n += snprintf(extra + n, sizeof extra - (size_t)n,
                      "Content-Disposition: attachment; filename=\"%s\"\r\n", download_name);
    if (!strcmp(r->if_none_match, etag)) {
        close(fd);
        return respond(r, 304, NULL, NULL, 0, extra);
    }
    int status = 200, range = r->range[0] ? parse_range(r->range, size, &first, &last) : 0;
    if (range < 0) {
        close(fd);
        snprintf(extra, sizeof extra, "Content-Range: bytes */%llu\r\n", (unsigned long long)size);
        return respond(r, 416, NULL, NULL, 0, extra);
    }
    if (range > 0) {
        status = 206;
        snprintf(extra + n, sizeof extra - (size_t)n, "Content-Range: bytes %llu-%llu/%llu\r\n",
                 (unsigned long long)first, (unsigned long long)last, (unsigned long long)size);
    }
    bool ok = send_head(r, status, type, last - first + 1, extra);
    char *buf = ok && strcmp(r->method, "HEAD") ? malloc(CHUNK) : NULL;
    if (ok && !buf && strcmp(r->method, "HEAD")) ok = false;
    for (uint64_t at = first; ok && buf && at <= last;) {
        size_t want = last - at + 1 < CHUNK ? (size_t)(last - at + 1) : CHUNK;
        ssize_t got = pread(fd, buf, want, (off_t)at);
        ok = got > 0 && conn_write(r, buf, (size_t)got);
        at += got > 0 ? (uint64_t)got : 0;
    }
    free(buf);
    close(fd);
    return ok;
}

static void copy_header(char *out, size_t size, const char *v, size_t len)
{
    snprintf(out, size, "%.*s", (int)(len < size ? len : size - 1), v);
}

/* head holds the request line and headers, NUL terminated. */
static bool parse(Request *r, char *head, uint64_t *body)
{
    char *line_end = strstr(head, "\r\n"), *target, *version;
    *body = 0;
    if (!line_end) return false;
    *line_end = 0;
    if (!(target = strchr(head, ' '))) return false;
    *target++ = 0;
    if (!(version = strchr(target, ' '))) return false;
    *version++ = 0;
    if (strlen(head) >= sizeof r->method || *target != '/') return false;
    strcpy(r->method, head);
    r->keep_alive = !strcmp(version, "HTTP/1.1");
    size_t plen = strcspn(target, "?");
    if (!url_decode(target, plen, r->path, sizeof r->path)) return false;
    r->query[0] = 0;
    if (target[plen] == '?') {
        if (strlen(target + plen + 1) >= sizeof r->query) return false;
        strcpy(r->query, target + plen + 1);
    }
    r->host[0] = r->range[0] = r->if_none_match[0] = 0;
    r->app_header = false;
    for (char *p = line_end + 2; *p;) {
        char *end = strstr(p, "\r\n"), *colon;
        if (!end) break;
        *end = 0;
        if ((colon = strchr(p, ':'))) {
            *colon = 0;
            char *v = colon + 1 + strspn(colon + 1, " \t");
            size_t len = strlen(v);
            if (!strcasecmp(p, "host")) copy_header(r->host, sizeof r->host, v, len);
            else if (!strcasecmp(p, "range")) {
                if (len < sizeof r->range) strcpy(r->range, v);
            } else if (!strcasecmp(p, "if-none-match")) {
                copy_header(r->if_none_match, sizeof r->if_none_match, v, len);
            } else if (!strcasecmp(p, "x-gallery")) r->app_header = true;
            else if (!strcasecmp(p, "connection")) {
                if (!strncasecmp(v, "close", 5)) r->keep_alive = false;
            } else if (!strcasecmp(p, "content-length")) *body = strtoull(v, NULL, 10);
            else if (!strcasecmp(p, "transfer-encoding")) return false;
        }
        p = end + 2;
    }
    return true;
}

/* Addresses and local names only. A public name here means a website has
 * pointed its own domain at the console to read the gallery (DNS rebinding). */
static bool host_allowed(const char *host)
{
    char name[128];
    struct in_addr a;
    snprintf(name, sizeof name, "%.*s", (int)strcspn(host, ":"), host);
    size_t len = strlen(name);
    if (len == 0) return false;
    if (inet_pton(AF_INET, name, &a) == 1 || !strchr(name, '.')) return true;
    static const char *local[] = {".local", ".lan", ".home", ".home.arpa", ".internal"};
    for (size_t i = 0; i < sizeof local / sizeof *local; i++) {
        size_t n = strlen(local[i]);
        if (len > n && !strcasecmp(name + len - n, local[i])) return true;
    }
    return false;
}

typedef struct {
    int fd;
    bool tls;
} Accepted;

static void *serve(void *arg)
{
    Accepted a = *(Accepted *)arg;
    free(arg);
    Request *r = calloc(1, sizeof *r);
    char *buf = malloc(MAX_HEADER + 1);
    size_t have = 0;
    if (!r || !buf) goto done;
    r->fd = a.fd;
    if (a.tls && !(r->tls = tls_accept(a.fd))) goto done;
    for (;;) {
        char *end;
        buf[have] = 0;
        while (!(end = strstr(buf, "\r\n\r\n"))) {
            if (have == MAX_HEADER) goto done;
            long n = conn_read(r, buf + have, MAX_HEADER - have);
            if (n <= 0) goto done;
            have += (size_t)n;
            buf[have] = 0;
        }
        size_t used = (size_t)(end - buf) + 4;
        uint64_t body;
        char saved = buf[used];
        end[2] = 0; /* keep the last header's line ending */
        bool ok = parse(r, buf, &body);
        buf[used] = saved;
        if (!ok || body > 0) { /* nothing here takes a body */
            r->keep_alive = false;
            respond(r, 400, "text/plain", "Bad request", 11, NULL);
            break;
        }
        ok = host_allowed(r->host) ? route(r)
                                   : respond(r, 403, "text/plain", "Unknown host", 12, NULL);
        if (!ok || !r->keep_alive) break;
        have -= used;
        memmove(buf, buf + used, have);
    }
done:
    if (r && r->tls) tls_close(r->tls);
    shutdown(a.fd, SHUT_RDWR);
    close(a.fd);
    free(buf);
    free(r);
    atomic_fetch_sub(&connections, 1);
    return NULL;
}

static int open_listener(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(fd, 32) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

typedef struct {
    int fd, port;
    bool tls;
} Listener;

static void *accept_loop(void *arg)
{
    Listener *l = arg;
    for (;;) {
        int fd = l->fd < 0 ? -1 : accept(l->fd, NULL, NULL), one = 1;
        if (fd < 0) {
            if (l->fd >= 0 && (errno == EINTR || errno == ECONNABORTED)) continue;
            /* Rest mode takes the network down; start over when it's back. */
            if (l->fd >= 0) close(l->fd);
            sleep(2);
            l->fd = open_listener(l->port);
            continue;
        }
        struct timeval tv = {.tv_sec = 30};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        Accepted *a = malloc(sizeof *a);
        if (a && atomic_fetch_add(&connections, 1) < MAX_CONNECTIONS) {
            *a = (Accepted){fd, l->tls};
            if (thread_start(serve, a) == 0) continue;
        }
        if (a) atomic_fetch_sub(&connections, 1);
        free(a);
        close(fd);
    }
    return NULL;
}

bool http_listen(int port, bool tls)
{
    Listener *l = malloc(sizeof *l);
    if (!l) return false;
    *l = (Listener){open_listener(port), port, tls};
    if (l->fd < 0 || thread_start(accept_loop, l) != 0) {
        if (l->fd >= 0) close(l->fd);
        free(l);
        return false;
    }
    return true;
}
