/* Async local attestation shim for HarmonyOS 7.0 huks_service.
 * Replaces libdevice_cert_mgr_sdk.z.so dlopen target so DcmAnonymousAttestKey
 * delivers the locally generated 4-cert chain back through huks_service's
 * async IPC callback after huks_service finishes registering requestId.
 */
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct DcmBlob {
    uint32_t size;
    uint32_t pad;
    uint8_t *data;
};

struct DcmCertChain {
    struct DcmBlob *certs;
    uint32_t certsCount;
    uint32_t pad;
};

struct DcmAnonymousRequest {
    uint32_t size;
    uint32_t pad;
    uint8_t *data;
    uint64_t requestId;
};

struct DcmAnonymousResponse {
    uint64_t requestId;
    int32_t errCode;
    uint32_t pad0;
    struct DcmBlob errInfo;
    struct DcmCertChain *certChain;
};

typedef void (*DcmAnonymousCallback)(struct DcmAnonymousResponse *resp);

_Static_assert(sizeof(struct DcmBlob) == 16, "DcmBlob size must be 16");
_Static_assert(offsetof(struct DcmCertChain, certsCount) == 8, "DcmCertChain.certsCount offset must be 8");
_Static_assert(offsetof(struct DcmAnonymousRequest, requestId) == 16, "DcmAnonymousRequest.requestId offset must be 16");
_Static_assert(offsetof(struct DcmAnonymousResponse, errCode) == 8, "DcmAnonymousResponse.errCode offset must be 8");
_Static_assert(offsetof(struct DcmAnonymousResponse, certChain) == 32, "DcmAnonymousResponse.certChain offset must be 32");

struct DcmAsyncJob {
    uint64_t id;
    DcmAnonymousCallback cb;
    struct DcmBlob *certs;
    uint32_t count;
};

static uint64_t g_next_id = 1000;

static void free_job(struct DcmAsyncJob *job) {
    if (!job) return;
    if (job->certs) {
        for (uint32_t i = 0; i < job->count; i++) {
            free(job->certs[i].data);
        }
        free(job->certs);
    }
    free(job);
}

static void *dcm_async_worker(void *arg) {
    struct DcmAsyncJob *job = (struct DcmAsyncJob *)arg;
    /* Let huks_service register (remoteObject, requestId) and unlock its mutex */
    usleep(3000);
    struct DcmCertChain chain = { job->certs, job->count, 0 };
    struct DcmAnonymousResponse resp = {
        .requestId = job->id,
        .errCode = 0,
        .pad0 = 0,
        .errInfo = { 0, 0, NULL },
        .certChain = &chain,
    };
    job->cb(&resp);
    free_job(job);
    return NULL;
}

__attribute__((visibility("default")))
int32_t DcmAnonymousAttestKey(struct DcmAnonymousRequest *req, DcmAnonymousCallback cb) {
    if (!req || !req->data || req->size < 8 || !cb) {
        return -10001;
    }

    const uint8_t *buf = req->data;
    uint32_t rem = req->size;
    uint32_t count = 0;
    memcpy(&count, buf, 4);
    buf += 4;
    rem -= 4;

    if (count < 1 || count > 4) {
        return -10002;
    }

    struct DcmBlob *certs = (struct DcmBlob *)calloc(count, sizeof(struct DcmBlob));
    if (!certs) {
        return -10003;
    }

    uint32_t parsed = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (rem < 4) {
            goto fail;
        }
        uint32_t len = 0;
        memcpy(&len, buf, 4);
        buf += 4;
        rem -= 4;
        if (len < 1 || len > 4096 || len > rem) {
            goto fail;
        }
        uint8_t *copy = (uint8_t *)malloc(len);
        if (!copy) {
            goto fail;
        }
        memcpy(copy, buf, len);
        certs[i].size = len;
        certs[i].pad = 0;
        certs[i].data = copy;
        parsed++;

        uint32_t step = (len + 3U) & ~3U;
        if (step > rem) {
            if (i + 1 < count) {
                goto fail;
            }
            rem = 0;
        } else {
            buf += step;
            rem -= step;
        }
    }

    /* HarmonyOS OUCS anonymous attestation expects 3 certs (leaf, dev, ca; omit root). */
    if (parsed == 4) {
        free(certs[3].data);
        certs[3].data = NULL;
        certs[3].size = 0;
        parsed = 3;
    }

    struct DcmAsyncJob *job = (struct DcmAsyncJob *)calloc(1, sizeof(struct DcmAsyncJob));
    if (!job) {
        goto fail;
    }
    uint64_t id = __atomic_add_fetch(&g_next_id, 1ULL, __ATOMIC_RELAXED);
    job->id = id;
    job->cb = cb;
    job->certs = certs;
    job->count = parsed;
    req->requestId = id;

    pthread_attr_t attr;
    pthread_t tid;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&tid, &attr, dcm_async_worker, job);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        free_job(job);
        return -10004;
    }
    return 0;

fail:
    for (uint32_t i = 0; i < parsed; i++) {
        free(certs[i].data);
    }
    free(certs);
    return -10005;
}
