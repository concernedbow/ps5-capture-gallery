#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <utime.h>

static bool json(Request *r, Buf *b)
{
    bool ok = b->failed ? respond(r, 503, "text/plain", "Out of memory", 13, NULL)
                        : respond(r, 200, "application/json", b->data, b->len,
                                  "Cache-Control: no-store\r\n");
    buf_free(b);
    return ok;
}

static bool error(Request *r, int status, const char *msg)
{
    Buf b = {0};
    buf_str(&b, "{\"error\":");
    buf_json(&b, msg);
    buf_str(&b, "}");
    bool ok = respond(r, status, "application/json", b.data, b.len, "Cache-Control: no-store\r\n");
    buf_free(&b);
    return ok;
}

static const char *mime(const Item *it)
{
    static const char *map[][2] = {{"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"},
                                   {"png", "image/png"}, {"jxr", "image/vnd.ms-photo"},
                                   {"mp4", "video/mp4"}, {"webm", "video/webm"}};
    for (size_t i = 0; i < sizeof map / sizeof *map; i++)
        if (!strcmp(map[i][0], it->ext)) return map[i][1];
    return "application/octet-stream";
}

static bool send_library(Request *r)
{
    Buf b = {0};
    char force[4], ip[16] = "";
    query_get(r, "refresh", force, sizeof force);
    library_refresh(force[0] == '1');
    platform_local_ip(ip);
    buf_fmt(&b, "{\"version\":\"%s\",\"ip\":\"%s\",\"httpPort\":%d,\"httpsPort\":%d,\"items\":",
            VERSION, ip, g_http_port, tls_ready() ? g_https_port : 0);
    library_json(&b);
    buf_str(&b, "}");
    return json(r, &b);
}

static bool send_settings(Request *r)
{
    char hours[8], gb[8], dir[300];
    if (!strcmp(r->method, "POST")) {
        if (!r->app_header) return error(r, 403, "Missing X-Gallery header.");
        query_get(r, "keepHours", hours, sizeof hours);
        query_get(r, "maxGb", gb, sizeof gb);
        Settings s = {atoi(hours), atoi(gb)};
        if (!hours[0] || hours[strspn(hours, "0123456789")] || !settings_valid(s))
            return error(r, 400, "Those settings aren't valid.");
        if (!settings_set(s)) return error(r, 503, "The settings couldn't be saved on the console.");
        cleanup_run();
    }
    Settings s = settings_get();
    Buf b = {0};
    snprintf(dir, sizeof dir, "%s/mp4", g_data_root);
    buf_fmt(&b, "{\"keepHours\":%d,\"maxGb\":%d,\"used\":%llu}", s.keep_hours, s.max_gb,
            (unsigned long long)dir_size(dir));
    return json(r, &b);
}

static bool send_convert(Request *r, const Item *it, const char *action)
{
    char mode[8], height[8], dl[4], path[700];
    ConvertOpts o;
    query_get(r, "mode", mode, sizeof mode);
    query_get(r, "height", height, sizeof height);
    if (it->kind != KIND_VIDEO || !strcmp(it->ext, "mp4") || !convert_opts_parse(mode, height, &o))
        return error(r, 400, "This clip can't be converted.");
    if (!strcmp(action, "mp4")) {
        char name[160];
        mp4_path(it, o, path, sizeof path);
        utime(path, NULL); /* cleanup.c goes by last use */
        item_filename(it, "mp4", name, sizeof name);
        query_get(r, "dl", dl, sizeof dl);
        return respond_file(r, path, "video/mp4", dl[0] == '1' ? name : NULL, false);
    }
    if (strcmp(r->method, "GET") && strcmp(r->method, "HEAD")) {
        if (!r->app_header) return error(r, 403, "Missing X-Gallery header.");
        if (!strcmp(r->method, "POST")) {
            const char *err = job_submit(it, o);
            if (err) return error(r, 503, err);
        } else {
            job_cancel(it->id, o);
        }
    }
    Buf b = {0};
    job_status_json(it, o, &b);
    return json(r, &b);
}

static bool send_item(Request *r, const char *action, const char *id)
{
    Item it;
    char path[700], name[160], dl[4];
    if (!library_find(id, &it)) {
        library_refresh(false);
        if (!library_find(id, &it)) return error(r, 404, "This capture is no longer on the console.");
    }
    if (!strcmp(action, "convert") || !strcmp(action, "mp4")) return send_convert(r, &it, action);
    query_get(r, "dl", dl, sizeof dl);
    if (!strcmp(action, "file")) {
        item_filename(&it, it.ext, name, sizeof name);
        return respond_file(r, it.path, mime(&it), dl[0] == '1' ? name : NULL, false);
    }
    bool thumb = !strcmp(action, "thumb");
    if (!thumb && strcmp(action, "jpeg")) return error(r, 404, "Not found.");
    if (!image_get(&it, thumb ? 480 : 8192, path, sizeof path))
        return error(r, 503, "This capture couldn't be read.");
    item_filename(&it, "jpg", name, sizeof name);
    return respond_file(r, path, "image/jpeg", dl[0] == '1' ? name : NULL, true);
}

static bool send_asset(Request *r, const char *path)
{
    if (!strcmp(path, "/")) path = "/index.html";
    if (!strcmp(path, "/setup")) path = "/setup.html";
    if (!strcmp(path, "/settings")) path = "/settings.html";
    for (size_t i = 0; i < g_asset_count; i++) {
        const Asset *a = &g_assets[i];
        if (strcmp(a->path, path)) continue;
        char extra[500];
        snprintf(extra, sizeof extra,
                 "Cache-Control: no-cache\r\nETag: %s\r\n"
                 "Content-Security-Policy: default-src 'self'; img-src 'self' blob: data:; "
                 "media-src 'self' blob:; connect-src 'self' https:; frame-ancestors 'none'\r\n", a->etag);
        if (!strcmp(r->if_none_match, a->etag)) return respond(r, 304, NULL, NULL, 0, extra);
        return respond(r, 200, a->type, a->data, a->len, extra);
    }
    return respond(r, 404, "text/plain", "Not found", 9, NULL);
}

bool route(Request *r)
{
    char action[16], id[20];
    bool read = !strcmp(r->method, "GET") || !strcmp(r->method, "HEAD");
    bool change = !strcmp(r->method, "POST") || !strcmp(r->method, "DELETE");
    if (!strcmp(r->path, "/api/settings") && strcmp(r->method, "DELETE")) return send_settings(r);
    if (!read && !(change && !strncmp(r->path, "/api/convert/", 13)))
        return error(r, 405, "Method not allowed.");
    if (!strcmp(r->path, "/api/library")) return send_library(r);
    if (!strcmp(r->path, "/api/ping")) return respond(r, 200, "text/plain", "ok", 2,
                                                       "Cache-Control: no-store\r\n");
    if (sscanf(r->path, "/api/%15[a-z0-9]/%16[0-9a-f]", action, id) == 2)
        return send_item(r, action, id);
    if (!strcmp(r->path, "/capture-gallery.crt")) {
        const unsigned char *der;
        size_t len;
        if (!tls_ca_der(&der, &len)) return error(r, 404, "HTTPS isn't available.");
        return respond(r, 200, "application/x-x509-ca-cert", der, len, "Cache-Control: no-store\r\n");
    }
    return send_asset(r, r->path);
}
