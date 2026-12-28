// Pure-software HUKS HDI 1.2 passthrough implementation for OPD2404 HarmonyOS 7.0.
// Matches the exact 30-slot (0xf0-byte) QXS-W20 207.0.0.130(SP12) struct IHuks vtable
// verified by disassembly of vendor/lib64/passthrough/libhuks_hdi_service_1.2.z.so,
// and delegates directly to libhuks_engine_core_standard.z.so via dlsym() so there
// is zero Kirin TEE (/dev/tc_ns_client) dependency and zero HuksHdi struct-offset drift.
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Exact QXS HDI types (verified at HuksImplGetInstance+0x15c / 0x2ab0):
//   struct HuksBlob     { uint8_t *data; uint32_t dataLen; }
//   struct HuksParamSet { uint8_t *data; uint32_t dataLen; }
//   struct HksBlob      { uint32_t size; uint8_t *data; }
struct HuksBlob {
    uint8_t *data;
    uint32_t dataLen;
};

struct HuksParamSet {
    uint8_t *data;
    uint32_t dataLen;
};

struct HuksEncapsulationResult {
    struct HuksBlob encapsulatedData;
    struct HuksBlob sharedSecret;
};

struct HksBlob {
    uint32_t size;
    uint8_t *data;
};

struct HksParamSet {
    uint32_t paramSetSize;
    uint32_t paramsCnt;
};

struct HksEncapsulationResult {
    struct HksBlob encapsulatedData;
    struct HksBlob sharedSecret;
};

enum {
    HUKS_SUCCESS = 0,
    HUKS_ERROR_NOT_SUPPORTED = -4,
    HUKS_ERROR_NULL_POINTER = -14,
};

struct IHuks {
    int32_t (*ModuleInit)(struct IHuks *self);                                                        // 0x00
    int32_t (*ModuleDestroy)(struct IHuks *self);                                                     // 0x08
    int32_t (*GenerateKey)(struct IHuks *self, const struct HuksBlob *keyAlias,
                           const struct HuksParamSet *paramSet, const struct HuksBlob *keyIn,
                           struct HuksBlob *encKeyOut);                                               // 0x10
    int32_t (*ImportKey)(struct IHuks *self, const struct HuksBlob *keyAlias,
                         const struct HuksBlob *key, const struct HuksParamSet *paramSet,
                         struct HuksBlob *encKeyOut);                                                 // 0x18
    int32_t (*ImportWrappedKey)(struct IHuks *self, const struct HuksBlob *wrappingKeyAlias,
                                const struct HuksBlob *wrappingEncKey,
                                const struct HuksBlob *wrappedKeyData,
                                const struct HuksParamSet *paramSet, struct HuksBlob *encKeyOut);     // 0x20
    int32_t (*ExportPublicKey)(struct IHuks *self, const struct HuksBlob *encKey,
                               const struct HuksParamSet *paramSet, struct HuksBlob *keyOut);         // 0x28
    int32_t (*Init)(struct IHuks *self, const struct HuksBlob *encKey,
                    const struct HuksParamSet *paramSet, struct HuksBlob *handle,
                    struct HuksBlob *token);                                                          // 0x30
    int32_t (*Update)(struct IHuks *self, const struct HuksBlob *handle,
                      const struct HuksParamSet *paramSet, const struct HuksBlob *inData,
                      struct HuksBlob *outData);                                                      // 0x38
    int32_t (*Finish)(struct IHuks *self, const struct HuksBlob *handle,
                      const struct HuksParamSet *paramSet, const struct HuksBlob *inData,
                      struct HuksBlob *outData);                                                      // 0x40
    int32_t (*Abort)(struct IHuks *self, const struct HuksBlob *handle,
                     const struct HuksParamSet *paramSet);                                            // 0x48
    int32_t (*CheckKeyValidity)(struct IHuks *self, const struct HuksParamSet *paramSet,
                                const struct HuksBlob *encKey);                                       // 0x50
    int32_t (*AttestKey)(struct IHuks *self, const struct HuksBlob *encKey,
                         const struct HuksParamSet *paramSet, struct HuksBlob *certChain);            // 0x58
    int32_t (*GenerateRandom)(struct IHuks *self, const struct HuksParamSet *paramSet,
                              struct HuksBlob *random);                                               // 0x60
    int32_t (*Sign)(struct IHuks *self, const struct HuksBlob *encKey,
                    const struct HuksParamSet *paramSet, const struct HuksBlob *srcData,
                    struct HuksBlob *signature);                                                      // 0x68
    int32_t (*Verify)(struct IHuks *self, const struct HuksBlob *encKey,
                      const struct HuksParamSet *paramSet, const struct HuksBlob *srcData,
                      const struct HuksBlob *signature);                                              // 0x70
    int32_t (*Encrypt)(struct IHuks *self, const struct HuksBlob *encKey,
                       const struct HuksParamSet *paramSet, const struct HuksBlob *plainText,
                       struct HuksBlob *cipherText);                                                  // 0x78
    int32_t (*Decrypt)(struct IHuks *self, const struct HuksBlob *encKey,
                       const struct HuksParamSet *paramSet, const struct HuksBlob *cipherText,
                       struct HuksBlob *plainText);                                                   // 0x80
    int32_t (*AgreeKey)(struct IHuks *self, const struct HuksParamSet *paramSet,
                        const struct HuksBlob *encPrivateKey, const struct HuksBlob *peerPublicKey,
                        struct HuksBlob *agreedKey);                                                  // 0x88
    int32_t (*DeriveKey)(struct IHuks *self, const struct HuksParamSet *paramSet,
                         const struct HuksBlob *encKdfKey, struct HuksBlob *derivedKey);              // 0x90
    int32_t (*Mac)(struct IHuks *self, const struct HuksBlob *encKey,
                   const struct HuksParamSet *paramSet, const struct HuksBlob *srcData,
                   struct HuksBlob *mac);                                                             // 0x98
    int32_t (*UpgradeKey)(struct IHuks *self, const struct HuksBlob *encOldKey,
                          const struct HuksParamSet *paramSet, struct HuksBlob *encNewKey);           // 0xa0
    int32_t (*ExportChipsetPlatformPublicKey)(struct IHuks *self, const struct HuksBlob *salt,
                                              uint32_t scene, struct HuksBlob *publicKey);            // 0xa8
    int32_t (*GetErrorInfo)(struct IHuks *self, struct HuksBlob *errorInfo);                          // 0xb0
    int32_t (*GetStatInfo)(struct IHuks *self, struct HuksBlob *statInfo);                            // 0xb8
    int32_t (*GetVersion)(struct IHuks *self, uint32_t *majorVer, uint32_t *minorVer);                // 0xc0
    int32_t (*Encapsulate)(struct IHuks *self, const struct HuksParamSet *paramSet,
                           const struct HuksParamSet *sharedKeyParamSet,
                           struct HuksEncapsulationResult *encapResult);                              // 0xc8
    int32_t (*Decapsulate)(struct IHuks *self, const struct HuksParamSet *paramSet,
                           const struct HuksParamSet *sharedKeyParamSet,
                           const struct HuksBlob *encapsulatedData, struct HuksBlob *sharedSecret);   // 0xd0
    int32_t (*WrapKey)(struct IHuks *self, const struct HuksBlob *key,
                       const struct HuksParamSet *paramSet, struct HuksBlob *wrappedKey);             // 0xd8
    int32_t (*UnwrapKey)(struct IHuks *self, const struct HuksParamSet *paramSet,
                         const struct HuksBlob *wrappedKey, struct HuksBlob *keyOut);                 // 0xe0
    int32_t (*GetVersionV1_1)(struct IHuks *self, uint32_t *majorVer, uint32_t *minorVer);            // 0xe8
};

_Static_assert(sizeof(struct IHuks) == 0xf0, "struct IHuks must match QXS 0xf0 ABI size");

typedef struct {
    int32_t (*ModuleInit)(void);
    int32_t (*ModuleDestroy)(void);
    int32_t (*GenerateKey)(const struct HksBlob *, const struct HksParamSet *, const struct HksBlob *, struct HksBlob *);
    int32_t (*ImportKey)(const struct HksBlob *, const struct HksBlob *, const struct HksParamSet *, struct HksBlob *);
    int32_t (*ImportWrappedKey)(const struct HksBlob *, const struct HksBlob *, const struct HksBlob *, const struct HksParamSet *, struct HksBlob *);
    int32_t (*ExportPublicKey)(const struct HksBlob *, const struct HksParamSet *, struct HksBlob *);
    int32_t (*Init)(const struct HksBlob *, const struct HksParamSet *, struct HksBlob *, struct HksBlob *);
    int32_t (*Update)(const struct HksBlob *, const struct HksParamSet *, const struct HksBlob *, struct HksBlob *);
    int32_t (*Finish)(const struct HksBlob *, const struct HksParamSet *, const struct HksBlob *, struct HksBlob *);
    int32_t (*Abort)(const struct HksBlob *, const struct HksParamSet *);
    int32_t (*GetKeyProperties)(const struct HksParamSet *, const struct HksBlob *);
    int32_t (*AttestKey)(const struct HksBlob *, const struct HksParamSet *, struct HksBlob *);
    int32_t (*GenerateRandom)(const struct HksParamSet *, struct HksBlob *);
    int32_t (*Sign)(const struct HksBlob *, const struct HksParamSet *, const struct HksBlob *, struct HksBlob *);
    int32_t (*Verify)(const struct HksBlob *, const struct HksParamSet *, const struct HksBlob *, const struct HksBlob *);
    int32_t (*Encrypt)(const struct HksBlob *, const struct HksParamSet *, const struct HksBlob *, struct HksBlob *);
    int32_t (*Decrypt)(const struct HksBlob *, const struct HksParamSet *, const struct HksBlob *, struct HksBlob *);
    int32_t (*AgreeKey)(const struct HksParamSet *, const struct HksBlob *, const struct HksBlob *, struct HksBlob *);
    int32_t (*DeriveKey)(const struct HksParamSet *, const struct HksBlob *, struct HksBlob *);
    int32_t (*Mac)(const struct HksBlob *, const struct HksParamSet *, const struct HksBlob *, struct HksBlob *);
    int32_t (*UpgradeKey)(const struct HksBlob *, const struct HksParamSet *, struct HksBlob *);
    int32_t (*GetErrorInfo)(struct HksBlob *);
    int32_t (*GetStatInfo)(struct HksBlob *);
    int32_t (*Encapsulate)(const struct HksParamSet *, const struct HksParamSet *, struct HksEncapsulationResult *);
    int32_t (*Decapsulate)(const struct HksParamSet *, const struct HksParamSet *, const struct HksBlob *, struct HksBlob *);
} CoreFns;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_dl = NULL;
static CoreFns g_fn;
static int g_loaded = 0;

static int ensure_core(void) {
    if (g_loaded) return HUKS_SUCCESS;
    pthread_mutex_lock(&g_lock);
    if (!g_loaded) {
        const char *paths[] = {
            "/compat/lib64/libhuks_engine_core_standard.z.so",
            "libhuks_engine_core_standard.z.so",
            "/vendor/lib64/passthrough/libhuks_engine_core_standard.z.so",
            "/system/lib64/chipset-sdk-sp/libhuks_engine_core_standard.z.so",
            "/system/lib64/libhuks_engine_core_standard.z.so",
        };
        for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]) && !g_dl; i++) {
            g_dl = dlopen(paths[i], RTLD_NOW);
        }
        if (g_dl) {
            #define LOAD_SYM(field, sym) g_fn.field = dlsym(g_dl, sym)
            LOAD_SYM(ModuleInit, "HuksHdiModuleInit");
            LOAD_SYM(ModuleDestroy, "HuksHdiModuleDestroy");
            LOAD_SYM(GenerateKey, "HuksHdiGenerateKey");
            LOAD_SYM(ImportKey, "HuksHdiImportKey");
            LOAD_SYM(ImportWrappedKey, "HuksHdiImportWrappedKey");
            LOAD_SYM(ExportPublicKey, "HuksHdiExportPublicKey");
            LOAD_SYM(Init, "HuksHdiInit");
            LOAD_SYM(Update, "HuksHdiUpdate");
            LOAD_SYM(Finish, "HuksHdiFinish");
            LOAD_SYM(Abort, "HuksHdiAbort");
            LOAD_SYM(GetKeyProperties, "HuksHdiGetKeyProperties");
            LOAD_SYM(AttestKey, "HuksHdiAttestKey");
            LOAD_SYM(GenerateRandom, "HuksHdiGenerateRandom");
            LOAD_SYM(Sign, "HuksHdiSign");
            LOAD_SYM(Verify, "HuksHdiVerify");
            LOAD_SYM(Encrypt, "HuksHdiEncrypt");
            LOAD_SYM(Decrypt, "HuksHdiDecrypt");
            LOAD_SYM(AgreeKey, "HuksHdiAgreeKey");
            LOAD_SYM(DeriveKey, "HuksHdiDeriveKey");
            LOAD_SYM(Mac, "HuksHdiMac");
            LOAD_SYM(UpgradeKey, "HuksHdiUpgradeKey");
            LOAD_SYM(GetErrorInfo, "HuksHdiGetErrorInfo");
            LOAD_SYM(GetStatInfo, "HuksHdiGetStatInfo");
            LOAD_SYM(Encapsulate, "HuksHdiEncapsulate");
            LOAD_SYM(Decapsulate, "HuksHdiDecapsulate");
            #undef LOAD_SYM
            g_loaded = 1;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return g_loaded ? HUKS_SUCCESS : HUKS_ERROR_NULL_POINTER;
}

static inline struct HksBlob *in_blob(const struct HuksBlob *src, struct HksBlob *dst) {
    if (!src) return NULL;
    dst->size = src->dataLen;
    dst->data = src->data;
    return dst;
}

static inline void out_blob(const struct HksBlob *src, struct HuksBlob *dst) {
    if (!dst) return;
    dst->data = src->data;
    dst->dataLen = src->size;
}

static inline const struct HksParamSet *in_ps(const struct HuksParamSet *ps) {
    if (!ps || !ps->data || ps->dataLen < sizeof(struct HksParamSet)) return NULL;
    return (const struct HksParamSet *)ps->data;
}

static int32_t sw_ModuleInit(struct IHuks *self) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.ModuleInit) return HUKS_ERROR_NULL_POINTER;
    return g_fn.ModuleInit();
}

static int32_t sw_ModuleDestroy(struct IHuks *self) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.ModuleDestroy) return HUKS_ERROR_NULL_POINTER;
    return g_fn.ModuleDestroy();
}

static int32_t sw_GenerateKey(struct IHuks *self, const struct HuksBlob *a, const struct HuksParamSet *ps,
                              const struct HuksBlob *in, struct HuksBlob *out) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.GenerateKey) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob ba, bi, bo;
    int32_t r = g_fn.GenerateKey(in_blob(a, &ba), in_ps(ps), in_blob(in, &bi), in_blob(out, &bo));
    out_blob(&bo, out);

    return r;
}

static int32_t sw_ImportKey(struct IHuks *self, const struct HuksBlob *a, const struct HuksBlob *k,
                            const struct HuksParamSet *ps, struct HuksBlob *out) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.ImportKey) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob ba, bk, bo;
    int32_t r = g_fn.ImportKey(in_blob(a, &ba), in_blob(k, &bk), in_ps(ps), in_blob(out, &bo));
    out_blob(&bo, out);
    return r;
}

static int32_t sw_ImportWrappedKey(struct IHuks *self, const struct HuksBlob *wa, const struct HuksBlob *wk,
                                   const struct HuksBlob *wd, const struct HuksParamSet *ps, struct HuksBlob *out) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.ImportWrappedKey) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob bwa, bwk, bwd, bo;
    int32_t r = g_fn.ImportWrappedKey(in_blob(wa, &bwa), in_blob(wk, &bwk), in_blob(wd, &bwd), in_ps(ps), in_blob(out, &bo));
    out_blob(&bo, out);
    return r;
}

static int32_t sw_ExportPublicKey(struct IHuks *self, const struct HuksBlob *k, const struct HuksParamSet *ps,
                                  struct HuksBlob *out) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.ExportPublicKey) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob bk, bo;
    int32_t r = g_fn.ExportPublicKey(in_blob(k, &bk), in_ps(ps), in_blob(out, &bo));
    out_blob(&bo, out);
    return r;
}

static int32_t sw_Init(struct IHuks *self, const struct HuksBlob *k, const struct HuksParamSet *ps,
                       struct HuksBlob *h, struct HuksBlob *tok) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.Init) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob bk, bh, bt;
    int32_t r = g_fn.Init(in_blob(k, &bk), in_ps(ps), in_blob(h, &bh), in_blob(tok, &bt));
    out_blob(&bh, h);
    out_blob(&bt, tok);
    return r;
}

static int32_t sw_Update(struct IHuks *self, const struct HuksBlob *h, const struct HuksParamSet *ps,
                         const struct HuksBlob *in, struct HuksBlob *out) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.Update) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob bh, bi, bo;
    int32_t r = g_fn.Update(in_blob(h, &bh), in_ps(ps), in_blob(in, &bi), in_blob(out, &bo));
    out_blob(&bo, out);
    return r;
}

static int32_t sw_Finish(struct IHuks *self, const struct HuksBlob *h, const struct HuksParamSet *ps,
                         const struct HuksBlob *in, struct HuksBlob *out) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.Finish) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob bh, bi, bo;
    int32_t r = g_fn.Finish(in_blob(h, &bh), in_ps(ps), in_blob(in, &bi), in_blob(out, &bo));
    out_blob(&bo, out);
    return r;
}

static int32_t sw_Abort(struct IHuks *self, const struct HuksBlob *h, const struct HuksParamSet *ps) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.Abort) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob bh;
    return g_fn.Abort(in_blob(h, &bh), in_ps(ps));
}

static int32_t sw_CheckKeyValidity(struct IHuks *self, const struct HuksParamSet *ps, const struct HuksBlob *k) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.GetKeyProperties) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob bk;
    return g_fn.GetKeyProperties(in_ps(ps), in_blob(k, &bk));
}

static void sw_log_err(const char *fmt, int32_t r, uint32_t in_len, uint32_t out_len) {
    typedef int (*HiLogPrintFn)(int, int, unsigned int, const char *, const char *, ...);
    static HiLogPrintFn s_hilog = NULL;
    static int s_tried = 0;
    if (!s_tried) {
        s_hilog = (HiLogPrintFn)dlsym(RTLD_DEFAULT, "HiLogPrint");
        s_tried = 1;
    }
    if (s_hilog) {
        char buf[160];
        snprintf(buf, sizeof(buf), fmt, r, in_len, out_len);
        buf[sizeof(buf) - 1] = '\0';
        s_hilog(0, 6, 0xD002F06U, "HUKS_SW", "%{public}s", buf);
    }
}

static int32_t sw_AttestKey(struct IHuks *self, const struct HuksBlob *k, const struct HuksParamSet *ps,
                            struct HuksBlob *cert) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.AttestKey) return HUKS_ERROR_NULL_POINTER;
    uint32_t in_len = cert ? cert->dataLen : 0;
    struct HksBlob bk, bc;
    int32_t r = g_fn.AttestKey(in_blob(k, &bk), in_ps(ps), in_blob(cert, &bc));
    out_blob(&bc, cert);
    if (r != 0) {
        sw_log_err("sw_AttestKey fail r=%d in_len=%u out_len=%u", r, in_len, cert ? cert->dataLen : 0);
    }
    return r;
}

static int32_t sw_GenerateRandom(struct IHuks *self, const struct HuksParamSet *ps, struct HuksBlob *rnd) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.GenerateRandom) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob br;
    int32_t r = g_fn.GenerateRandom(in_ps(ps), in_blob(rnd, &br));
    out_blob(&br, rnd);
    return r;
}

static int32_t sw_Sign(struct IHuks *self, const struct HuksBlob *k, const struct HuksParamSet *ps,
                       const struct HuksBlob *src, struct HuksBlob *sig) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.Sign) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob bk, bs, bo;
    int32_t r = g_fn.Sign(in_blob(k, &bk), in_ps(ps), in_blob(src, &bs), in_blob(sig, &bo));
    out_blob(&bo, sig);
    return r;
}

static int32_t sw_Verify(struct IHuks *self, const struct HuksBlob *k, const struct HuksParamSet *ps,
                         const struct HuksBlob *src, const struct HuksBlob *sig) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.Verify) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob bk, bs, bsig;
    return g_fn.Verify(in_blob(k, &bk), in_ps(ps), in_blob(src, &bs), in_blob(sig, &bsig));
}

static int32_t sw_Encrypt(struct IHuks *self, const struct HuksBlob *k, const struct HuksParamSet *ps,
                          const struct HuksBlob *pt, struct HuksBlob *ct) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.Encrypt) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob bk, bpt, bct;
    int32_t r = g_fn.Encrypt(in_blob(k, &bk), in_ps(ps), in_blob(pt, &bpt), in_blob(ct, &bct));
    out_blob(&bct, ct);
    return r;
}

static int32_t sw_Decrypt(struct IHuks *self, const struct HuksBlob *k, const struct HuksParamSet *ps,
                          const struct HuksBlob *ct, struct HuksBlob *pt) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.Decrypt) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob bk, bct, bpt;
    int32_t r = g_fn.Decrypt(in_blob(k, &bk), in_ps(ps), in_blob(ct, &bct), in_blob(pt, &bpt));
    out_blob(&bpt, pt);
    return r;
}

static int32_t sw_AgreeKey(struct IHuks *self, const struct HuksParamSet *ps, const struct HuksBlob *priv,
                           const struct HuksBlob *pub, struct HuksBlob *out) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.AgreeKey) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob bpr, bpu, bo;
    int32_t r = g_fn.AgreeKey(in_ps(ps), in_blob(priv, &bpr), in_blob(pub, &bpu), in_blob(out, &bo));
    out_blob(&bo, out);
    return r;
}

static int32_t sw_DeriveKey(struct IHuks *self, const struct HuksParamSet *ps, const struct HuksBlob *k,
                            struct HuksBlob *out) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.DeriveKey) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob bk, bo;
    int32_t r = g_fn.DeriveKey(in_ps(ps), in_blob(k, &bk), in_blob(out, &bo));
    out_blob(&bo, out);
    return r;
}

static int32_t sw_Mac(struct IHuks *self, const struct HuksBlob *k, const struct HuksParamSet *ps,
                      const struct HuksBlob *src, struct HuksBlob *mac) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.Mac) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob bk, bs, bm;
    int32_t r = g_fn.Mac(in_blob(k, &bk), in_ps(ps), in_blob(src, &bs), in_blob(mac, &bm));
    out_blob(&bm, mac);
    return r;
}

static int32_t sw_UpgradeKey(struct IHuks *self, const struct HuksBlob *oldk, const struct HuksParamSet *ps,
                             struct HuksBlob *newk) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.UpgradeKey) return HUKS_ERROR_NULL_POINTER;
    struct HksBlob bo, bn;
    int32_t r = g_fn.UpgradeKey(in_blob(oldk, &bo), in_ps(ps), in_blob(newk, &bn));
    out_blob(&bn, newk);
    return r;
}

static int32_t sw_ExportChipsetPlatformPublicKey(struct IHuks *self, const struct HuksBlob *salt,
                                                 uint32_t scene, struct HuksBlob *pub) {
    (void)self; (void)salt; (void)scene; (void)pub;
    return HUKS_ERROR_NOT_SUPPORTED;
}

static int32_t sw_GetErrorInfo(struct IHuks *self, struct HuksBlob *info) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.GetErrorInfo) return HUKS_ERROR_NOT_SUPPORTED;
    struct HksBlob bi;
    int32_t r = g_fn.GetErrorInfo(in_blob(info, &bi));
    out_blob(&bi, info);
    return r;
}

static int32_t sw_GetStatInfo(struct IHuks *self, struct HuksBlob *info) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.GetStatInfo) return HUKS_ERROR_NOT_SUPPORTED;
    struct HksBlob bi;
    int32_t r = g_fn.GetStatInfo(in_blob(info, &bi));
    out_blob(&bi, info);
    return r;
}

static int32_t sw_GetVersion(struct IHuks *self, uint32_t *maj, uint32_t *min) {
    (void)self;
    if (maj) *maj = 1;
    if (min) *min = 2;
    return HUKS_SUCCESS;
}

static int32_t sw_Encapsulate(struct IHuks *self, const struct HuksParamSet *ps,
                              const struct HuksParamSet *skps, struct HuksEncapsulationResult *res) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.Encapsulate) return HUKS_ERROR_NOT_SUPPORTED;
    struct HksEncapsulationResult core = {{0, NULL}, {0, NULL}};
    if (res) {
        in_blob(&res->encapsulatedData, &core.encapsulatedData);
        in_blob(&res->sharedSecret, &core.sharedSecret);
    }
    int32_t r = g_fn.Encapsulate(in_ps(ps), in_ps(skps), res ? &core : NULL);
    if (res) {
        out_blob(&core.encapsulatedData, &res->encapsulatedData);
        out_blob(&core.sharedSecret, &res->sharedSecret);
    }
    return r;
}

static int32_t sw_Decapsulate(struct IHuks *self, const struct HuksParamSet *ps,
                              const struct HuksParamSet *skps, const struct HuksBlob *enc,
                              struct HuksBlob *sec) {
    (void)self;
    if (ensure_core() != HUKS_SUCCESS || !g_fn.Decapsulate) return HUKS_ERROR_NOT_SUPPORTED;
    struct HksBlob be, bs = {0, NULL};
    int32_t r = g_fn.Decapsulate(in_ps(ps), in_ps(skps), in_blob(enc, &be), sec ? &bs : NULL);
    out_blob(&bs, sec);
    return r;
}

static int32_t sw_WrapKey(struct IHuks *self, const struct HuksBlob *k, const struct HuksParamSet *ps,
                          struct HuksBlob *wk) {
    (void)self; (void)k; (void)ps; (void)wk;
    return HUKS_ERROR_NOT_SUPPORTED;
}

static int32_t sw_UnwrapKey(struct IHuks *self, const struct HuksParamSet *ps, const struct HuksBlob *wk,
                            struct HuksBlob *out) {
    (void)self; (void)ps; (void)wk; (void)out;
    return HUKS_ERROR_NOT_SUPPORTED;
}

__attribute__((visibility("default")))
struct IHuks *HuksImplGetInstance(void) {
    struct IHuks *h = (struct IHuks *)calloc(1, sizeof(struct IHuks));
    if (!h) return NULL;
    h->ModuleInit = sw_ModuleInit;
    h->ModuleDestroy = sw_ModuleDestroy;
    h->GenerateKey = sw_GenerateKey;
    h->ImportKey = sw_ImportKey;
    h->ImportWrappedKey = sw_ImportWrappedKey;
    h->ExportPublicKey = sw_ExportPublicKey;
    h->Init = sw_Init;
    h->Update = sw_Update;
    h->Finish = sw_Finish;
    h->Abort = sw_Abort;
    h->CheckKeyValidity = sw_CheckKeyValidity;
    h->AttestKey = sw_AttestKey;
    h->GenerateRandom = sw_GenerateRandom;
    h->Sign = sw_Sign;
    h->Verify = sw_Verify;
    h->Encrypt = sw_Encrypt;
    h->Decrypt = sw_Decrypt;
    h->AgreeKey = sw_AgreeKey;
    h->DeriveKey = sw_DeriveKey;
    h->Mac = sw_Mac;
    h->UpgradeKey = sw_UpgradeKey;
    h->ExportChipsetPlatformPublicKey = sw_ExportChipsetPlatformPublicKey;
    h->GetErrorInfo = sw_GetErrorInfo;
    h->GetStatInfo = sw_GetStatInfo;
    h->GetVersion = sw_GetVersion;
    h->Encapsulate = sw_Encapsulate;
    h->Decapsulate = sw_Decapsulate;
    h->WrapKey = sw_WrapKey;
    h->UnwrapKey = sw_UnwrapKey;
    h->GetVersionV1_1 = sw_GetVersion;
    return h;
}

__attribute__((visibility("default")))
void HuksImplRelease(struct IHuks *instance) {
    free(instance);
}
