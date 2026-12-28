/*
 * Copyright (c) 2026 OnePlus Pad 3 Pro OpenHarmony Port
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef SM8850_V4L2_COMPONENT_H
#define SM8850_V4L2_COMPONENT_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <OMX_Component.h>
#include <OMX_Core.h>
#include <OMX_IVCommon.h>
#include <OMX_Index.h>
#include <OMX_IndexExt.h>
#include <OMX_Video.h>
#include <OMX_VideoExt.h>
#include <codec_omx_ext.h>

namespace OHOS::SM8850::Codec {

enum class CodecKind {
    DEC_AVC,
    DEC_HEVC,
    ENC_AVC,
    ENC_HEVC,
};

struct BufferSlot {
    OMX_BUFFERHEADERTYPE header {};
    uint32_t portIndex = 0;
    uint32_t v4l2Index = 0;
    bool allocatedByComp = false;
    bool isHandleMode = false;
    bool isDynamicHandle = false;

    // Backing DMA-BUF owned by component (for bitstream ports or staging YUV)
    int dmaFd = -1;
    void *dmaMap = nullptr;
    size_t dmaSize = 0;

    // External handle tracking (when UseBuffer receives BufferHandle* or DynamicBuffer*)
    void *origPBuffer = nullptr;
    int activeV4l2Fd = -1;
    bool usedDirectFd = false;
    bool inDriver = false;
    bool ownedByComp = false;
};

struct PortState {
    OMX_PARAM_PORTDEFINITIONTYPE def {};
    uint32_t codecColorFormat = 24; // PIXEL_FMT_YCBCR_420_SP (NV12)
    uint32_t bufferType = CODEC_BUFFER_TYPE_AVSHARE_MEM_FD;
    bool enabled = true;
    bool populated = false;
    std::vector<BufferSlot *> slots;

    // V4L2 queue geometry
    uint32_t v4l2PixFmt = 0;
    uint32_t v4l2Width = 0;
    uint32_t v4l2Height = 0;
    uint32_t v4l2Bpl = 0;
    uint32_t v4l2SizeImage = 0;
    uint32_t v4l2BufCount = 0;
    bool reqbufsDone = false;
    bool streaming = false;
};

class Sm8850V4l2Component {
public:
    Sm8850V4l2Component(const std::string &name, CodecKind kind);
    ~Sm8850V4l2Component();

    OMX_ERRORTYPE Init(OMX_PTR appData, OMX_CALLBACKTYPE *callbacks);
    OMX_COMPONENTTYPE *GetOmxComponent() { return &omxComp_; }
    const std::string &GetName() const { return name_; }
    bool IsEncoder() const { return kind_ == CodecKind::ENC_AVC || kind_ == CodecKind::ENC_HEVC; }
    bool IsHevc() const { return kind_ == CodecKind::DEC_HEVC || kind_ == CodecKind::ENC_HEVC; }

private:
    // OMX_COMPONENTTYPE static trampolines
    static OMX_ERRORTYPE GetComponentVersion(OMX_HANDLETYPE h, OMX_STRING name,
        OMX_VERSIONTYPE *compVer, OMX_VERSIONTYPE *specVer, OMX_UUIDTYPE *uuid);
    static OMX_ERRORTYPE SendCommand(OMX_HANDLETYPE h, OMX_COMMANDTYPE cmd,
        OMX_U32 param1, OMX_PTR cmdData);
    static OMX_ERRORTYPE GetParameter(OMX_HANDLETYPE h, OMX_INDEXTYPE idx, OMX_PTR param);
    static OMX_ERRORTYPE SetParameter(OMX_HANDLETYPE h, OMX_INDEXTYPE idx, OMX_PTR param);
    static OMX_ERRORTYPE GetConfig(OMX_HANDLETYPE h, OMX_INDEXTYPE idx, OMX_PTR cfg);
    static OMX_ERRORTYPE SetConfig(OMX_HANDLETYPE h, OMX_INDEXTYPE idx, OMX_PTR cfg);
    static OMX_ERRORTYPE GetExtensionIndex(OMX_HANDLETYPE h, OMX_STRING paramName, OMX_INDEXTYPE *idx);
    static OMX_ERRORTYPE GetState(OMX_HANDLETYPE h, OMX_STATETYPE *state);
    static OMX_ERRORTYPE ComponentTunnelRequest(OMX_HANDLETYPE h, OMX_U32 port,
        OMX_HANDLETYPE tunComp, OMX_U32 tunPort, OMX_TUNNELSETUPTYPE *setup);
    static OMX_ERRORTYPE UseBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE **bufHdr,
        OMX_U32 portIndex, OMX_PTR appPrivate, OMX_U32 sizeBytes, OMX_U8 *buffer);
    static OMX_ERRORTYPE AllocateBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE **bufHdr,
        OMX_U32 portIndex, OMX_PTR appPrivate, OMX_U32 sizeBytes);
    static OMX_ERRORTYPE FreeBuffer(OMX_HANDLETYPE h, OMX_U32 portIndex, OMX_BUFFERHEADERTYPE *buf);
    static OMX_ERRORTYPE EmptyThisBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *buf);
    static OMX_ERRORTYPE FillThisBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *buf);
    static OMX_ERRORTYPE SetCallbacks(OMX_HANDLETYPE h, OMX_CALLBACKTYPE *cbs, OMX_PTR appData);
    static OMX_ERRORTYPE ComponentDeInit(OMX_HANDLETYPE h);
    static OMX_ERRORTYPE UseEGLImage(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE **bufHdr,
        OMX_U32 portIndex, OMX_PTR appPrivate, void *eglImage);
    static OMX_ERRORTYPE ComponentRoleEnum(OMX_HANDLETYPE h, OMX_U8 *role, OMX_U32 index);

    // Instance methods
    OMX_ERRORTYPE HandleSendCommand(OMX_COMMANDTYPE cmd, OMX_U32 param1);
    OMX_ERRORTYPE HandleGetParameter(OMX_INDEXTYPE idx, OMX_PTR param);
    OMX_ERRORTYPE HandleSetParameter(OMX_INDEXTYPE idx, OMX_PTR param);
    OMX_ERRORTYPE HandleGetConfig(OMX_INDEXTYPE idx, OMX_PTR cfg);
    OMX_ERRORTYPE HandleSetConfig(OMX_INDEXTYPE idx, OMX_PTR cfg);
    OMX_ERRORTYPE HandleUseBuffer(OMX_BUFFERHEADERTYPE **bufHdr, OMX_U32 portIndex,
        OMX_PTR appPrivate, OMX_U32 sizeBytes, OMX_U8 *buffer);
    OMX_ERRORTYPE HandleAllocateBuffer(OMX_BUFFERHEADERTYPE **bufHdr, OMX_U32 portIndex,
        OMX_PTR appPrivate, OMX_U32 sizeBytes);
    OMX_ERRORTYPE HandleFreeBuffer(OMX_U32 portIndex, OMX_BUFFERHEADERTYPE *buf);
    OMX_ERRORTYPE HandleEmptyThisBuffer(OMX_BUFFERHEADERTYPE *buf);
    OMX_ERRORTYPE HandleFillThisBuffer(OMX_BUFFERHEADERTYPE *buf);

    // V4L2 lifecycle & worker
    bool OpenV4l2DeviceLocked();
    void CloseV4l2DeviceLocked();
    bool ConfigureV4l2FormatsLocked();
    bool ApplyEncoderControlsLocked();
    bool ApplyDecoderControlsLocked();
    bool EnsureV4l2OutReadyLocked();
    bool EnsureV4l2CapReadyLocked();
    void StreamOffQueueLocked(PortState &port, uint32_t v4l2Type);
    void ReturnPendingBuffersLocked(uint32_t portIndex,
        std::vector<OMX_BUFFERHEADERTYPE *> &outEbd,
        std::vector<OMX_BUFFERHEADERTYPE *> &outFbd);
    void TryCompletePendingTransitionLocked(std::vector<std::tuple<OMX_EVENTTYPE, OMX_U32, OMX_U32>> &events);
    void DispatchEvents(const std::vector<std::tuple<OMX_EVENTTYPE, OMX_U32, OMX_U32>> &events);
    void DispatchBufferCallbacks(const std::vector<OMX_BUFFERHEADERTYPE *> &ebds,
        const std::vector<OMX_BUFFERHEADERTYPE *> &fbds);

    void WakeWorker();
    void WorkerLoop();
    void ProcessPendingQueuesLocked(std::vector<OMX_BUFFERHEADERTYPE *> &ebds,
        std::vector<OMX_BUFFERHEADERTYPE *> &fbds,
        std::vector<std::tuple<OMX_EVENTTYPE, OMX_U32, OMX_U32>> &events);
    void HandleSourceChangeLocked(std::vector<OMX_BUFFERHEADERTYPE *> &fbds,
        std::vector<std::tuple<OMX_EVENTTYPE, OMX_U32, OMX_U32>> &events);
    void DrainOutputDqbufLocked(std::vector<OMX_BUFFERHEADERTYPE *> &ebds);
    void DrainCaptureDqbufLocked(std::vector<OMX_BUFFERHEADERTYPE *> &fbds,
        std::vector<std::tuple<OMX_EVENTTYPE, OMX_U32, OMX_U32>> &events);
    bool EnsureSlotBackingDmaLocked(BufferSlot *slot, size_t minSize);
    void FreeSlotResources(BufferSlot *slot);
    void UpdatePortGeometryLocked(PortState &port);

    // Static helpers
    static int AllocDmaBuf(size_t size);
    static void SyncDmaBuf(int fd, bool start, bool read, bool write);
    static uint32_t AlignUp(uint32_t val, uint32_t align);
    static uint32_t GraphicFmtToV4l2(uint32_t graphicFmt);

    std::string name_;
    CodecKind kind_;
    OMX_COMPONENTTYPE omxComp_ {};
    OMX_CALLBACKTYPE callbacks_ {};
    OMX_PTR appData_ = nullptr;

    std::mutex mutex_;
    OMX_STATETYPE state_ = OMX_StateLoaded;
    OMX_STATETYPE pendingState_ = OMX_StateInvalid;
    bool pendingPortDisable_[2] = {false, false};
    bool pendingPortEnable_[2] = {false, false};

    PortState ports_[2]; // 0 = input (V4L2 OUTPUT_MPLANE), 1 = output (V4L2 CAPTURE_MPLANE)
    std::deque<BufferSlot *> pendingIn_;
    std::deque<BufferSlot *> pendingOut_;

    // Decoder crop & DRC state
    OMX_CONFIG_RECTTYPE cropRect_ {};
    bool drcSeen_ = false;
    bool waitingPortReconfig_ = false;
    bool inputEosSent_ = false;
    bool outputEosEmitted_ = false;
    bool gotAnyDecodedFrame_ = false;
    bool decLowLatency_ = false;
    bool decIsP010_ = false;

    // Encoder parameters
    uint32_t encBitrate_ = 4000000;
    uint32_t encBitrateMode_ = 2; // VBR
    uint32_t encFramerateFps_ = 30;
    uint32_t encGopSize_ = 30;
    uint32_t encProfile_ = 0;
    uint32_t encLevel_ = 0;
    uint32_t encQuality_ = 50;
    bool encForceKeyFrame_ = false;

    // Color aspects
    CodecVideoColorspace colorAspects_ {};

    // V4L2 & worker thread
    int v4l2Fd_ = -1;
    bool v4l2Faulted_ = false;
    int wakeFd_ = -1;
    std::atomic<bool> workerStop_ {false};
    std::thread worker_;
};

} // namespace OHOS::SM8850::Codec

#endif // SM8850_V4L2_COMPONENT_H
