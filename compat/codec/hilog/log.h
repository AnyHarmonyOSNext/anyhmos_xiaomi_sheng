#ifndef OPD2404_CODEC_HILOG_SHIM_H
#define OPD2404_CODEC_HILOG_SHIM_H

#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LOG_CORE = 3,
} LogType;

typedef enum {
    LOG_DEBUG = 3,
    LOG_INFO = 4,
    LOG_WARN = 5,
    LOG_ERROR = 6,
} LogLevel;

typedef int (*OpdHiLogPrintFn)(LogType type, LogLevel level, unsigned int domain,
                               const char *tag, const char *fmt, ...);

static inline void opd_codec_log(LogLevel lvl, unsigned int domain, const char *tag,
                                 const char *fmt, ...) {
    static OpdHiLogPrintFn s_hilog = NULL;
    static int s_init = 0;
    if (!s_init) {
        s_init = 1;
        s_hilog = (OpdHiLogPrintFn)dlsym(RTLD_DEFAULT, "HiLogPrint");
        if (!s_hilog) {
            void *h = dlopen("/system/lib64/platformsdk/libhilog.so", RTLD_LAZY | RTLD_LOCAL);
            if (!h) h = dlopen("libhilog.so", RTLD_LAZY | RTLD_LOCAL);
            if (h) s_hilog = (OpdHiLogPrintFn)dlsym(h, "HiLogPrint");
        }
    }
    // Strip %{public} / %{private} markers so vsnprintf produces clean text everywhere
    char clean_fmt[512];
    size_t di = 0;
    for (size_t si = 0; fmt[si] != '\0' && di + 1 < sizeof(clean_fmt); ) {
        if (fmt[si] == '%' && fmt[si + 1] == '{') {
            const char *end = strchr(fmt + si + 2, '}');
            if (end) {
                clean_fmt[di++] = '%';
                si = (size_t)(end - fmt) + 1;
                continue;
            }
        }
        clean_fmt[di++] = fmt[si++];
    }
    clean_fmt[di] = '\0';

    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof(msg), clean_fmt, ap);
    va_end(ap);
    if (n < 0) return;

    if (s_hilog) {
        s_hilog(LOG_CORE, lvl, domain, tag, "%{public}s", msg);
    }
    if (lvl >= LOG_WARN || (lvl == LOG_INFO && strstr(tag, "OMX_CORE") != NULL)) {
        char kbuf[600];
        int kn = snprintf(kbuf, sizeof(kbuf), "[OPD_VPU] %s: %s\n", tag, msg);
        if (kn > 0) {
            int kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
            if (kfd >= 0) {
                (void)write(kfd, kbuf, (size_t)(kn < (int)sizeof(kbuf) ? kn : (int)sizeof(kbuf)));
                close(kfd);
            }
        }
    }
}

#define HILOG_DEBUG(type, fmt, ...) ((void)0)
#define HILOG_INFO(type, fmt, ...)  opd_codec_log(LOG_INFO,  LOG_DOMAIN, LOG_TAG, fmt, ##__VA_ARGS__)
#define HILOG_WARN(type, fmt, ...)  opd_codec_log(LOG_WARN,  LOG_DOMAIN, LOG_TAG, fmt, ##__VA_ARGS__)
#define HILOG_ERROR(type, fmt, ...) opd_codec_log(LOG_ERROR, LOG_DOMAIN, LOG_TAG, fmt, ##__VA_ARGS__)

#ifdef __cplusplus
}
#endif

#endif // OPD2404_CODEC_HILOG_SHIM_H
