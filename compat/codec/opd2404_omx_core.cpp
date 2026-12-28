/*
 * OPD2404 SM8650 Iris 3.3 V4L2 OpenMAX IL Core (libOMX_Core.z.so)
 * Adapted from Qcom-OpenHarmony SM8850 V4L2 OMX Core for Commercial HarmonyOS 7.0 (QXS-W20).
 *
 * Registers QXS hdf_default.hcb component names (OMX.hisi.video.*) as primary entries and
 * accepts OMX.qcom.video_* aliases so codec_host and av_codec_service bind directly to
 * SM8650 /dev/video32 (decoder) and /dev/video33 (encoder) with zero HCB rebuild.
 */

#include <cstring>
#include <OMX_Component.h>
#include <OMX_Core.h>
#include "hilog/log.h"
#include "opd2404_v4l2_component.h"

#ifdef LOG_DOMAIN
#undef LOG_DOMAIN
#endif
#define LOG_DOMAIN 0xD002517
#ifdef LOG_TAG
#undef LOG_TAG
#endif
#define LOG_TAG "OPD2404_OMX_CORE"

namespace {
using OHOS::SM8850::Codec::CodecKind;
using OHOS::SM8850::Codec::Sm8850V4l2Component;

struct CompEntry {
    const char *name;
    const char *alias;
    const char *role;
    CodecKind kind;
};

constexpr CompEntry kComponents[] = {
    {"OMX.hisi.video.decoder.avc",  "OMX.qcom.video_decoder.avc",  "video_decoder.avc",  CodecKind::DEC_AVC},
    {"OMX.hisi.video.decoder.hevc", "OMX.qcom.video_decoder.hevc", "video_decoder.hevc", CodecKind::DEC_HEVC},
    {"OMX.hisi.video.encoder.avc",  "OMX.qcom.video_encoder.avc",  "video_encoder.avc",  CodecKind::ENC_AVC},
    {"OMX.hisi.video.encoder.hevc", "OMX.qcom.video_encoder.hevc", "video_encoder.hevc", CodecKind::ENC_HEVC},
};
constexpr size_t kComponentCount = sizeof(kComponents) / sizeof(kComponents[0]);

const CompEntry *FindComponent(const char *name) {
    if (!name) return nullptr;
    for (size_t i = 0; i < kComponentCount; ++i) {
        if (std::strcmp(name, kComponents[i].name) == 0 ||
            std::strcmp(name, kComponents[i].alias) == 0) {
            return &kComponents[i];
        }
    }
    return nullptr;
}
} // namespace

extern "C" {

__attribute__((visibility("default")))
OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_Init(void)
{
    HILOG_INFO(LOG_CORE, "OPD2404 SM8650 Iris 3.3 V4L2 OMX_Core initialized (%{public}zu components)", kComponentCount);
    return OMX_ErrorNone;
}

__attribute__((visibility("default")))
OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_Deinit(void)
{
    HILOG_INFO(LOG_CORE, "OPD2404 SM8650 V4L2 OMX_Core deinitialized");
    return OMX_ErrorNone;
}

__attribute__((visibility("default")))
OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_ComponentNameEnum(
    OMX_STRING cComponentName, OMX_U32 nNameLength, OMX_U32 nIndex)
{
    if (cComponentName == nullptr || nNameLength == 0) {
        return OMX_ErrorBadParameter;
    }
    if (nIndex >= kComponentCount) {
        return OMX_ErrorNoMore;
    }
    std::strncpy(cComponentName, kComponents[nIndex].name, nNameLength - 1);
    cComponentName[nNameLength - 1] = '\0';
    return OMX_ErrorNone;
}

__attribute__((visibility("default")))
OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_GetHandle(
    OMX_HANDLETYPE *pHandle, OMX_STRING cComponentName,
    OMX_PTR pAppData, OMX_CALLBACKTYPE *pCallBacks)
{
    if (pHandle == nullptr || cComponentName == nullptr || pCallBacks == nullptr) {
        return OMX_ErrorBadParameter;
    }
    const CompEntry *ent = FindComponent(cComponentName);
    if (ent != nullptr) {
        auto *comp = new Sm8850V4l2Component(cComponentName, ent->kind);
        OMX_ERRORTYPE err = comp->Init(pAppData, pCallBacks);
        if (err != OMX_ErrorNone) {
            delete comp;
            return err;
        }
        *pHandle = comp->GetOmxComponent();
        return OMX_ErrorNone;
    }
    HILOG_ERROR(LOG_CORE, "OMX_GetHandle: unknown component %{public}s", cComponentName);
    return OMX_ErrorComponentNotFound;
}

__attribute__((visibility("default")))
OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_FreeHandle(OMX_HANDLETYPE hComponent)
{
    if (hComponent == nullptr) {
        return OMX_ErrorBadParameter;
    }
    auto *comp = reinterpret_cast<OMX_COMPONENTTYPE *>(hComponent);
    if (comp->ComponentDeInit != nullptr) {
        return comp->ComponentDeInit(hComponent);
    }
    return OMX_ErrorNone;
}

__attribute__((visibility("default")))
OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_GetRolesOfComponent(
    OMX_STRING compName, OMX_U32 *pNumRoles, OMX_U8 **roles)
{
    if (compName == nullptr || pNumRoles == nullptr) {
        return OMX_ErrorBadParameter;
    }
    const CompEntry *ent = FindComponent(compName);
    if (ent != nullptr) {
        if (roles == nullptr) {
            *pNumRoles = 1;
            return OMX_ErrorNone;
        }
        if (*pNumRoles >= 1 && roles[0] != nullptr) {
            std::strncpy(reinterpret_cast<char *>(roles[0]), ent->role,
                         OMX_MAX_STRINGNAME_SIZE - 1);
            roles[0][OMX_MAX_STRINGNAME_SIZE - 1] = '\0';
            *pNumRoles = 1;
            return OMX_ErrorNone;
        }
        return OMX_ErrorBadParameter;
    }
    return OMX_ErrorComponentNotFound;
}

__attribute__((visibility("default")))
OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_GetComponentsOfRole(
    OMX_STRING role, OMX_U32 *pNumComps, OMX_U8 **compNames)
{
    if (role == nullptr || pNumComps == nullptr) {
        return OMX_ErrorBadParameter;
    }
    OMX_U32 matched = 0;
    for (size_t i = 0; i < kComponentCount; ++i) {
        if (std::strcmp(role, kComponents[i].role) == 0) {
            if (compNames != nullptr && matched < *pNumComps && compNames[matched] != nullptr) {
                std::strncpy(reinterpret_cast<char *>(compNames[matched]), kComponents[i].name,
                             OMX_MAX_STRINGNAME_SIZE - 1);
                compNames[matched][OMX_MAX_STRINGNAME_SIZE - 1] = '\0';
            }
            matched++;
        }
    }
    *pNumComps = matched;
    return OMX_ErrorNone;
}

__attribute__((visibility("default")))
OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_SetupTunnel(
    OMX_HANDLETYPE, OMX_U32, OMX_HANDLETYPE, OMX_U32)
{
    return OMX_ErrorNotImplemented;
}

__attribute__((visibility("default")))
OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_GetContentPipe(OMX_HANDLETYPE *, OMX_STRING)
{
    return OMX_ErrorNotImplemented;
}

} // extern "C"
