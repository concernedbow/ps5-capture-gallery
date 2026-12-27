#include "app.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __PROSPERO__
#include <sys/syscall.h>
#include <sys/sysctl.h>

#include <ps5/kernel.h>

#define PROCESS_NAME "capture-gallery"

char g_media_root[256] = "/user/av_contents";
char g_data_root[256] = "/data/capture-gallery";
#else
char g_media_root[256] = "test-media";
char g_data_root[256] = "test-data";
#endif

int g_http_port = HTTP_PORT, g_https_port = HTTPS_PORT;

int thread_start(void *(*fn)(void *), void *arg)
{
    pthread_t t;
    int r = pthread_create(&t, NULL, fn, arg);
    if (r == 0) pthread_detach(t);
    return r;
}

void platform_random(void *buf, size_t len) { arc4random_buf(buf, len); }

int platform_cpu_count(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n < 1 ? 8 : n > 16 ? 16 : (int)n;
}

bool platform_local_ip(char out[16])
{
    struct ifaddrs *list;
    bool found = false;
#ifndef __PROSPERO__
    const char *fixed = getenv("GALLERY_IP"); /* for tests */
    if (fixed) return snprintf(out, 16, "%s", fixed) < 16;
#endif
    if (getifaddrs(&list) != 0) return false;
    for (struct ifaddrs *i = list; i && !found; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !strncmp(i->ifa_name, "lo", 2))
            continue;
        const struct sockaddr_in *in = (const struct sockaddr_in *)i->ifa_addr;
        if ((ntohl(in->sin_addr.s_addr) >> 24) == 0) continue;
        found = inet_ntop(AF_INET, &in->sin_addr, out, 16) != NULL;
    }
    freeifaddrs(list);
    return found;
}

#ifdef __PROSPERO__

typedef struct {
    char unused[45];
    char message[3075];
} NotifyRequest;

int sceKernelSendNotificationRequest(int, NotifyRequest *, size_t, int);

void platform_notify(const char *fmt, ...)
{
    NotifyRequest r;
    va_list ap;
    memset(&r, 0, sizeof r);
    va_start(ap, fmt);
    vsnprintf(r.message, sizeof r.message, fmt, ap);
    va_end(ap);
    puts(r.message);
    sceKernelSendNotificationRequest(0, &r, sizeof r, 0);
}

/* The codec libraries create threads with default attributes and expect a
 * desktop sized stack. The linker sends every pthread_create through here. */
int __real_pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
int __wrap_pthread_create(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg)
{
    pthread_attr_t mine;
    if (attr) return __real_pthread_create(t, attr, fn, arg);
    pthread_attr_init(&mine);
    pthread_attr_setstacksize(&mine, 2 << 20);
    int r = __real_pthread_create(t, &mine, fn, arg);
    pthread_attr_destroy(&mine);
    return r;
}

/* Process records are read at fixed offsets, as the SDK's own samples do,
 * because the console's layout differs from FreeBSD's headers. */
static pid_t find_other_instance(void)
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t size = 0;
    pid_t me = getpid(), found = -1;
    if (sysctl(mib, 4, NULL, &size, NULL, 0) != 0) return -1;
    size += size / 4; /* processes may start in between */
    unsigned char *buf = malloc(size);
    if (!buf) return -1;
    if (sysctl(mib, 4, buf, &size, NULL, 0) == 0) {
        for (size_t at = 0; at + 480 <= size;) {
            int len, pid;
            memcpy(&len, buf + at, 4);
            memcpy(&pid, buf + at + 72, 4);
            if (len <= 0) break;
            if (pid != me && !strncmp((char *)buf + at + 447, PROCESS_NAME, sizeof PROCESS_NAME))
                found = pid;
            at += (size_t)len;
        }
    }
    free(buf);
    return found;
}

static void on_crash(int sig)
{
    platform_notify(APP_NAME " stopped: %s", strsignal(sig));
    _exit(1);
}

void platform_init(void)
{
    static const int fatal[] = {SIGSEGV, SIGABRT, SIGFPE, SIGILL, SIGBUS, SIGTRAP, SIGSYS};
    for (size_t i = 0; i < sizeof fatal / sizeof *fatal; i++) signal(fatal[i], on_crash);
    signal(SIGPIPE, SIG_IGN);

    /* Loading the payload again replaces the copy that is already running. */
    syscall(SYS_thr_set_name, -1, PROCESS_NAME);
    pid_t old;
    for (int i = 0; i < 5 && (old = find_other_instance()) > 0; i++) {
        kill(old, SIGKILL);
        sleep(1);
    }
}

#else

void platform_notify(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    puts("");
    fflush(stdout);
}

void platform_init(void) { signal(SIGPIPE, SIG_IGN); }

#endif
