#include "app.h"

#include <libavutil/log.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Files that were being written when the payload last stopped. */
static void remove_partials(const char *sub)
{
    char dir[300], path[600];
    snprintf(dir, sizeof dir, "%s/%s", g_data_root, sub);
    DIR *d = opendir(dir);
    if (!d) return;
    for (struct dirent *e; (e = readdir(d));) {
        size_t n = strlen(e->d_name);
        if (n < 5 || strcmp(e->d_name + n - 5, ".part")) continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        unlink(path);
    }
    closedir(d);
}

int main(int argc, char **argv)
{
#ifndef __PROSPERO__
    if (argc > 1) snprintf(g_media_root, sizeof g_media_root, "%s", argv[1]);
    if (argc > 2) snprintf(g_data_root, sizeof g_data_root, "%s", argv[2]);
    if (argc > 3) g_https_port = (g_http_port = atoi(argv[3])) + 1;
#else
    (void)argc;
    (void)argv;
#endif
    platform_init();
    av_log_set_level(AV_LOG_ERROR);
    make_dirs(g_data_root);
    remove_partials("images");
    remove_partials("mp4");

    if (!http_listen(g_http_port, false)) {
        platform_notify(APP_NAME " couldn't start: port %d is in use.", g_http_port);
        return 1;
    }
    jobs_start();
    cleanup_start();
    bool https = tls_init();
    char shown[16] = "";
    for (bool started = false;; sleep(15)) {
        char ip[16];
        if (!platform_local_ip(ip)) continue;
        if (https) {
            tls_update_ip(ip);
            if (!started && !http_listen(g_https_port, true)) https = false;
            started = true;
        }
        if (strcmp(ip, shown)) {
            platform_notify(APP_NAME "\nOpen http://%s:%d on your phone", ip, g_http_port);
            snprintf(shown, sizeof shown, "%s", ip);
        }
    }
}
