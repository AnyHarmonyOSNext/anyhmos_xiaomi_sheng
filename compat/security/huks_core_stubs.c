/* Minimal C stubs for standalone OpenHarmony 5.0.0 pure-SW RKC HUKS core engine.
 * Keeps DT_NEEDED strictly to libc.so and libcrypto_openssl.z.so.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

#include "hks_type.h"

/* HiLog stub: forward warnings/errors via dlsym(RTLD_NEXT, "HiLogPrint") */
#include <dlfcn.h>
typedef int (*HiLogPrintFn)(int, int, unsigned int, const char *, const char *, ...);

int HiLogPrint(int type, int level, unsigned int domain, const char *tag,
               const char *fmt, ...)
{
    if (level < 5 || fmt == NULL) {
        return 0;
    }
    static HiLogPrintFn s_real = NULL;
    static int s_resolved = 0;
    if (!s_resolved) {
        void *sym = dlsym(RTLD_NEXT, "HiLogPrint");
        if (sym != NULL && sym != (void *)HiLogPrint) {
            s_real = (HiLogPrintFn)sym;
        }
        s_resolved = 1;
    }
    if (s_real == NULL) {
        return 0;
    }
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = '\0';
    return s_real(type, level, domain, tag ? tag : "HUKS_CORE", "%{public}s", buf);
}

/* Mock UserIAM / password check for pure-SW HUKS without Kirin TEE */
int32_t HksCoreIsPasswordSet(uint32_t userId, bool *isSet)
{
    (void)userId;
    if (isSet != NULL) {
        *isSet = false;
    }
    return HKS_SUCCESS;
}

int32_t HksCoreGetSecUid(uint32_t userId, uint64_t *secUid)
{
    (void)userId;
    (void)secUid;
    return HKS_ERROR_NOT_SUPPORTED;
}

/* HuksHdi 1.2 extras expected by huks_hdi_service_sw.c */
int32_t HuksHdiGetErrorInfo(struct HksBlob *errorInfo)
{
    if (errorInfo != NULL) {
        errorInfo->size = 0;
    }
    return HKS_SUCCESS;
}

int32_t HuksHdiGetStatInfo(struct HksBlob *statInfo)
{
    if (statInfo != NULL) {
        statInfo->size = 0;
    }
    return HKS_SUCCESS;
}

int32_t HuksHdiEncapsulate(const void *key, const void *paramSet, void *result)
{
    (void)key;
    (void)paramSet;
    (void)result;
    return HKS_ERROR_NOT_SUPPORTED;
}

int32_t HuksHdiDecapsulate(const void *key, const void *paramSet,
                           const struct HksBlob *cipher, struct HksBlob *shared)
{
    (void)key;
    (void)paramSet;
    (void)cipher;
    (void)shared;
    return HKS_ERROR_NOT_SUPPORTED;
}

/* RKC & storage helper stubs (mirrors hks_get_udid / hks_get_process_info_passthrough) */
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

#ifndef SHENG_HUKS_UDID
#define SHENG_HUKS_UDID "00000000000000000000000000000000"
#endif

int32_t HksGetHardwareUdid(uint8_t *udid, uint32_t udidLen)
{
    static const char kUdid[] = SHENG_HUKS_UDID;
    if (udid == NULL || udidLen == 0) {
        return HKS_ERROR_INVALID_ARGUMENT;
    }
    uint32_t n = udidLen < (sizeof(kUdid) - 1) ? udidLen : (uint32_t)(sizeof(kUdid) - 1);
    memcpy(udid, kUdid, n);
    if (n < udidLen) {
        memset(udid + n, 0, udidLen - n);
    }
    return HKS_SUCCESS;
}

int32_t HksGetUserId(char **userId)
{
    static char kUid[] = "0";
    if (userId == NULL) {
        return HKS_ERROR_INVALID_ARGUMENT;
    }
    *userId = kUid;
    return HKS_SUCCESS;
}

int32_t HksGetProcessName(char **processName)
{
    static char kName[] = "huks_service";
    if (processName == NULL) {
        return HKS_ERROR_INVALID_ARGUMENT;
    }
    *processName = kName;
    return HKS_SUCCESS;
}

int32_t HuksAccessGenerateRandom(const struct HksParamSet *paramSet, struct HksBlob *random)
{
    (void)paramSet;
    if (random == NULL || random->data == NULL || random->size == 0) {
        return HKS_ERROR_INVALID_ARGUMENT;
    }
    size_t done = 0;
    while (done < random->size) {
        ssize_t n = getrandom(random->data + done, random->size - done, 0);
        if (n <= 0) {
            return HKS_ERROR_CRYPTO_ENGINE_ERROR;
        }
        done += (size_t)n;
    }
    return HKS_SUCCESS;
}
