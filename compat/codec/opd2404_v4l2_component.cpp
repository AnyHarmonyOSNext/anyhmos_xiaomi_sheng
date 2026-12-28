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

#include "opd2404_v4l2_component.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/videodev2.h>

#include "buffer_handle.h"
#include "display_type.h"
#include "hilog/log.h"

#ifdef LOG_DOMAIN
#undef LOG_DOMAIN
#endif
#define LOG_DOMAIN 0xD002517
#ifdef LOG_TAG
#undef LOG_TAG
#endif
#define LOG_TAG "OPD2404_CODEC"

#define CLOGI(fmt, ...) HILOG_INFO(LOG_CORE, "[%{public}s] " fmt, name_.c_str(), ##__VA_ARGS__)
#define CLOGW(fmt, ...) HILOG_WARN(LOG_CORE, "[%{public}s] " fmt, name_.c_str(), ##__VA_ARGS__)
#define CLOGE(fmt, ...) HILOG_ERROR(LOG_CORE, "[%{public}s] " fmt, name_.c_str(), ##__VA_ARGS__)
#define CLOGD(fmt, ...) HILOG_DEBUG(LOG_CORE, "[%{public}s] " fmt, name_.c_str(), ##__VA_ARGS__)

namespace OHOS::SM8850::Codec {

namespace {
constexpr uint32_t PORT_IN = 0;
constexpr uint32_t PORT_OUT = 1;
constexpr uint32_t DEFAULT_WIDTH = 1280;
constexpr uint32_t DEFAULT_HEIGHT = 720;
constexpr uint32_t DEFAULT_FPS = 30;
constexpr uint32_t DEFAULT_BITSTREAM_SIZE = 2 * 1024 * 1024;
constexpr uint32_t DEFAULT_IN_BUF_COUNT = 4;
constexpr uint32_t DEFAULT_DEC_OUT_BUF_COUNT = 8;
constexpr uint32_t DEFAULT_ENC_OUT_BUF_COUNT = 4;
constexpr uint32_t MAX_V4L2_SLOTS = 32;
constexpr uint32_t PIXEL_FMT_NV12 = PIXEL_FMT_YCBCR_420_SP;  // 24
constexpr uint32_t PIXEL_FMT_NV21 = PIXEL_FMT_YCRCB_420_SP;  // 25
constexpr uint32_t PIXEL_FMT_I420 = PIXEL_FMT_YCBCR_420_P;   // 28
constexpr uint32_t PIXEL_FMT_RGBA = PIXEL_FMT_RGBA_8888;     // 12

struct DynamicBufferLayout {
    int32_t type;
    BufferHandle *bufferHandle;
};

static inline uint8_t ClampU8(int v)
{
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

// Copy semi-planar NV12/NV21 between arbitrary (stride, sliceHeight) layouts
static void CopySemiPlanar420(const uint8_t *src, uint32_t srcBpl, uint32_t srcSliceH,
                              uint8_t *dst, uint32_t dstBpl, uint32_t dstSliceH,
                              uint32_t copyW, uint32_t copyH)
{
    uint32_t rowBytes = std::min({copyW, srcBpl, dstBpl});
    for (uint32_t y = 0; y < copyH; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * dstBpl,
                    src + static_cast<size_t>(y) * srcBpl, rowBytes);
    }
    const uint8_t *srcUv = src + static_cast<size_t>(srcBpl) * srcSliceH;
    uint8_t *dstUv = dst + static_cast<size_t>(dstBpl) * dstSliceH;
    uint32_t uvH = copyH / 2;
    for (uint32_t y = 0; y < uvH; ++y) {
        std::memcpy(dstUv + static_cast<size_t>(y) * dstBpl,
                    srcUv + static_cast<size_t>(y) * srcBpl, rowBytes);
    }
}

// Copy semi-planar NV12 -> NV21 (or NV21 -> NV12) by swapping U/V bytes in the chroma plane
static void CopySemiPlanar420SwapUV(const uint8_t *src, uint32_t srcBpl, uint32_t srcSliceH,
                                    uint8_t *dst, uint32_t dstBpl, uint32_t dstSliceH,
                                    uint32_t copyW, uint32_t copyH)
{
    uint32_t rowBytes = std::min({copyW, srcBpl, dstBpl});
    for (uint32_t y = 0; y < copyH; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * dstBpl,
                    src + static_cast<size_t>(y) * srcBpl, rowBytes);
    }
    const uint8_t *srcUv = src + static_cast<size_t>(srcBpl) * srcSliceH;
    uint8_t *dstUv = dst + static_cast<size_t>(dstBpl) * dstSliceH;
    uint32_t uvH = copyH / 2;
    uint32_t pairs = rowBytes / 2;
    for (uint32_t y = 0; y < uvH; ++y) {
        const uint16_t *s16 = reinterpret_cast<const uint16_t *>(srcUv + static_cast<size_t>(y) * srcBpl);
        uint16_t *d16 = reinterpret_cast<uint16_t *>(dstUv + static_cast<size_t>(y) * dstBpl);
        for (uint32_t x = 0; x < pairs; ++x) {
            d16[x] = __builtin_bswap16(s16[x]);
        }
    }
}

// Downconvert MSB-aligned 10-bit P010 (Y + UV) to 8-bit NV12 (swapUv=false) or NV21 (swapUv=true)
static void CopyP010ToSemiPlanar8(const uint8_t *src, uint32_t srcBpl, uint32_t srcSliceH,
                                  uint8_t *dst, uint32_t dstBpl, uint32_t dstSliceH,
                                  uint32_t copyW, uint32_t copyH, bool swapUv)
{
    uint32_t maxSrcW = srcBpl / 2;
    uint32_t w = std::min({copyW, maxSrcW, dstBpl});
    for (uint32_t y = 0; y < copyH; ++y) {
        const uint16_t *s16 = reinterpret_cast<const uint16_t *>(src + static_cast<size_t>(y) * srcBpl);
        uint8_t *d8 = dst + static_cast<size_t>(y) * dstBpl;
        for (uint32_t x = 0; x < w; ++x) {
            d8[x] = static_cast<uint8_t>(s16[x] >> 8);
        }
    }
    const uint8_t *srcUv = src + static_cast<size_t>(srcBpl) * srcSliceH;
    uint8_t *dstUv = dst + static_cast<size_t>(dstBpl) * dstSliceH;
    uint32_t uvH = copyH / 2;
    uint32_t pairs = w / 2;
    for (uint32_t y = 0; y < uvH; ++y) {
        const uint16_t *s16 = reinterpret_cast<const uint16_t *>(srcUv + static_cast<size_t>(y) * srcBpl);
        uint8_t *d8 = dstUv + static_cast<size_t>(y) * dstBpl;
        if (swapUv) {
            for (uint32_t x = 0; x < pairs; ++x) {
                d8[2 * x + 0] = static_cast<uint8_t>(s16[2 * x + 1] >> 8);
                d8[2 * x + 1] = static_cast<uint8_t>(s16[2 * x + 0] >> 8);
            }
        } else {
            for (uint32_t x = 0; x < pairs; ++x) {
                d8[2 * x + 0] = static_cast<uint8_t>(s16[2 * x + 0] >> 8);
                d8[2 * x + 1] = static_cast<uint8_t>(s16[2 * x + 1] >> 8);
            }
        }
    }
}

// Convert I420 (Y + U + V) to NV12 (Y + interleaved UV)
static void ConvertI420ToNv12(const uint8_t *src, uint32_t srcStride, uint32_t srcH,
                              uint8_t *dst, uint32_t dstBpl, uint32_t dstSliceH,
                              uint32_t w, uint32_t h)
{
    uint32_t copyW = std::min({w, srcStride, dstBpl});
    for (uint32_t y = 0; y < h; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * dstBpl,
                    src + static_cast<size_t>(y) * srcStride, copyW);
    }
    const uint8_t *srcU = src + static_cast<size_t>(srcStride) * srcH;
    const uint8_t *srcV = srcU + static_cast<size_t>(srcStride / 2) * (srcH / 2);
    uint8_t *dstUv = dst + static_cast<size_t>(dstBpl) * dstSliceH;
    uint32_t uvW = copyW / 2;
    uint32_t uvH = h / 2;
    for (uint32_t y = 0; y < uvH; ++y) {
        const uint8_t *uRow = srcU + static_cast<size_t>(y) * (srcStride / 2);
        const uint8_t *vRow = srcV + static_cast<size_t>(y) * (srcStride / 2);
        uint8_t *uvRow = dstUv + static_cast<size_t>(y) * dstBpl;
        for (uint32_t x = 0; x < uvW; ++x) {
            uvRow[2 * x] = uRow[x];
            uvRow[2 * x + 1] = vRow[x];
        }
    }
}

// Convert RGBA8888 to NV12 (BT.601 limited range)
static void ConvertRgbaToNv12(const uint8_t *src, uint32_t srcStrideBytes,
                              uint8_t *dst, uint32_t dstBpl, uint32_t dstSliceH,
                              uint32_t w, uint32_t h)
{
    uint8_t *dstUv = dst + static_cast<size_t>(dstBpl) * dstSliceH;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *srow = src + static_cast<size_t>(y) * srcStrideBytes;
        uint8_t *yrow = dst + static_cast<size_t>(y) * dstBpl;
        uint8_t *uvrow = ((y & 1) == 0) ? (dstUv + static_cast<size_t>(y / 2) * dstBpl) : nullptr;
        for (uint32_t x = 0; x < w; ++x) {
            int r = srow[4 * x + 0];
            int g = srow[4 * x + 1];
            int b = srow[4 * x + 2];
            yrow[x] = ClampU8(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
            if (uvrow != nullptr && (x & 1) == 0) {
                uvrow[x] = ClampU8(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
                uvrow[x + 1] = ClampU8(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
            }
        }
    }
}

static BufferHandle *ExtractBufferHandle(const BufferSlot *slot)
{
    if (slot == nullptr || slot->origPBuffer == nullptr) {
        return nullptr;
    }
    if (slot->isDynamicHandle) {
        auto *dyn = reinterpret_cast<DynamicBufferLayout *>(slot->origPBuffer);
        return dyn->bufferHandle;
    }
    if (slot->isHandleMode) {
        return reinterpret_cast<BufferHandle *>(slot->origPBuffer);
    }
    return nullptr;
}
} // namespace

uint32_t Sm8850V4l2Component::AlignUp(uint32_t val, uint32_t align)
{
    if (align == 0) {
        return val;
    }
    return (val + align - 1) / align * align;
}

uint32_t Sm8850V4l2Component::GraphicFmtToV4l2(uint32_t graphicFmt)
{
    if (graphicFmt == PIXEL_FMT_NV21) {
        return V4L2_PIX_FMT_NV21;
    }
    return V4L2_PIX_FMT_NV12;
}

int Sm8850V4l2Component::AllocDmaBuf(size_t size)
{
    size_t aligned = (size + 4095ULL) & ~4095ULL;
    if (aligned == 0) {
        aligned = 4096;
    }
    int hfd = open("/dev/dma_heap/system", O_RDWR | O_CLOEXEC);
    if (hfd < 0) {
        hfd = open("/dev/dma_heap/qcom,system", O_RDWR | O_CLOEXEC);
    }
    if (hfd < 0) {
        HILOG_ERROR(LOG_CORE, "AllocDmaBuf open dma_heap failed errno=%{public}d", errno);
        return -1;
    }
    struct dma_heap_allocation_data data {};
    data.len = aligned;
    data.fd_flags = O_RDWR | O_CLOEXEC;
    int rc = ioctl(hfd, DMA_HEAP_IOCTL_ALLOC, &data);
    int saved = errno;
    close(hfd);
    if (rc < 0) {
        HILOG_ERROR(LOG_CORE, "AllocDmaBuf ioctl failed len=%{public}zu errno=%{public}d", aligned, saved);
        return -1;
    }
    return static_cast<int>(data.fd);
}

void Sm8850V4l2Component::SyncDmaBuf(int fd, bool start, bool read, bool write)
{
    if (fd < 0) {
        return;
    }
    struct dma_buf_sync sync {};
    sync.flags = start ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END;
    if (read) {
        sync.flags |= DMA_BUF_SYNC_READ;
    }
    if (write) {
        sync.flags |= DMA_BUF_SYNC_WRITE;
    }
    while (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) < 0 && (errno == EINTR || errno == EAGAIN)) {
    }
}

Sm8850V4l2Component::Sm8850V4l2Component(const std::string &name, CodecKind kind)
    : name_(name), kind_(kind)
{
    std::memset(&omxComp_, 0, sizeof(omxComp_));
    omxComp_.nSize = sizeof(OMX_COMPONENTTYPE);
    omxComp_.nVersion.nVersion = 0x00000101;
    omxComp_.pComponentPrivate = this;
    omxComp_.GetComponentVersion = GetComponentVersion;
    omxComp_.SendCommand = SendCommand;
    omxComp_.GetParameter = GetParameter;
    omxComp_.SetParameter = SetParameter;
    omxComp_.GetConfig = GetConfig;
    omxComp_.SetConfig = SetConfig;
    omxComp_.GetExtensionIndex = GetExtensionIndex;
    omxComp_.GetState = GetState;
    omxComp_.ComponentTunnelRequest = ComponentTunnelRequest;
    omxComp_.UseBuffer = UseBuffer;
    omxComp_.AllocateBuffer = AllocateBuffer;
    omxComp_.FreeBuffer = FreeBuffer;
    omxComp_.EmptyThisBuffer = EmptyThisBuffer;
    omxComp_.FillThisBuffer = FillThisBuffer;
    omxComp_.SetCallbacks = SetCallbacks;
    omxComp_.ComponentDeInit = ComponentDeInit;
    omxComp_.UseEGLImage = UseEGLImage;
    omxComp_.ComponentRoleEnum = ComponentRoleEnum;

    OMX_VIDEO_CODINGTYPE coding = IsHevc()
        ? static_cast<OMX_VIDEO_CODINGTYPE>(CODEC_OMX_VIDEO_CodingHEVC)
        : OMX_VIDEO_CodingAVC;

    for (uint32_t p = 0; p < 2; ++p) {
        auto &ps = ports_[p];
        ps.def.nSize = sizeof(OMX_PARAM_PORTDEFINITIONTYPE);
        ps.def.nVersion.nVersion = 0x00000101;
        ps.def.nPortIndex = p;
        ps.def.eDir = (p == PORT_IN) ? OMX_DirInput : OMX_DirOutput;
        ps.def.eDomain = OMX_PortDomainVideo;
        ps.def.bEnabled = OMX_TRUE;
        ps.def.bPopulated = OMX_FALSE;
        ps.def.bBuffersContiguous = OMX_FALSE;
        ps.def.nBufferAlignment = 64;
        ps.def.format.video.nFrameWidth = DEFAULT_WIDTH;
        ps.def.format.video.nFrameHeight = DEFAULT_HEIGHT;
        ps.def.format.video.nStride = AlignUp(DEFAULT_WIDTH, 64);
        ps.def.format.video.nSliceHeight = DEFAULT_HEIGHT;
        ps.def.format.video.xFramerate = DEFAULT_FPS << 16;
        ps.codecColorFormat = PIXEL_FMT_NV12;
    }

    if (IsEncoder()) {
        // Port 0: raw YUV input
        ports_[PORT_IN].def.nBufferCountMin = 3;
        ports_[PORT_IN].def.nBufferCountActual = DEFAULT_IN_BUF_COUNT;
        ports_[PORT_IN].def.format.video.eCompressionFormat = OMX_VIDEO_CodingUnused;
        ports_[PORT_IN].def.format.video.eColorFormat = static_cast<OMX_COLOR_FORMATTYPE>(PIXEL_FMT_NV12);
        ports_[PORT_IN].bufferType = CODEC_BUFFER_TYPE_DYNAMIC_HANDLE;
        ports_[PORT_IN].v4l2PixFmt = V4L2_PIX_FMT_NV12;
        UpdatePortGeometryLocked(ports_[PORT_IN]);

        // Port 1: compressed bitstream output
        ports_[PORT_OUT].def.nBufferCountMin = 3;
        ports_[PORT_OUT].def.nBufferCountActual = DEFAULT_ENC_OUT_BUF_COUNT;
        ports_[PORT_OUT].def.nBufferSize = DEFAULT_BITSTREAM_SIZE;
        ports_[PORT_OUT].def.format.video.eCompressionFormat = coding;
        ports_[PORT_OUT].def.format.video.eColorFormat = OMX_COLOR_FormatUnused;
        ports_[PORT_OUT].bufferType = CODEC_BUFFER_TYPE_AVSHARE_MEM_FD;
        ports_[PORT_OUT].v4l2PixFmt = IsHevc() ? V4L2_PIX_FMT_HEVC : V4L2_PIX_FMT_H264;
    } else {
        // Port 0: compressed bitstream input
        ports_[PORT_IN].def.nBufferCountMin = 3;
        ports_[PORT_IN].def.nBufferCountActual = DEFAULT_IN_BUF_COUNT;
        ports_[PORT_IN].def.nBufferSize = DEFAULT_BITSTREAM_SIZE;
        ports_[PORT_IN].def.format.video.eCompressionFormat = coding;
        ports_[PORT_IN].def.format.video.eColorFormat = OMX_COLOR_FormatUnused;
        ports_[PORT_IN].bufferType = CODEC_BUFFER_TYPE_AVSHARE_MEM_FD;
        ports_[PORT_IN].v4l2PixFmt = IsHevc() ? V4L2_PIX_FMT_HEVC : V4L2_PIX_FMT_H264;

        // Port 1: raw YUV output
        ports_[PORT_OUT].def.nBufferCountMin = 4;
        ports_[PORT_OUT].def.nBufferCountActual = DEFAULT_DEC_OUT_BUF_COUNT;
        ports_[PORT_OUT].def.format.video.eCompressionFormat = OMX_VIDEO_CodingUnused;
        ports_[PORT_OUT].def.format.video.eColorFormat = static_cast<OMX_COLOR_FORMATTYPE>(PIXEL_FMT_NV12);
        ports_[PORT_OUT].bufferType = CODEC_BUFFER_TYPE_HANDLE;
        ports_[PORT_OUT].v4l2PixFmt = V4L2_PIX_FMT_NV12;
        UpdatePortGeometryLocked(ports_[PORT_OUT]);
    }

    cropRect_.nSize = sizeof(OMX_CONFIG_RECTTYPE);
    cropRect_.nVersion.nVersion = 0x00000101;
    cropRect_.nPortIndex = PORT_OUT;
    cropRect_.nLeft = 0;
    cropRect_.nTop = 0;
    cropRect_.nWidth = DEFAULT_WIDTH;
    cropRect_.nHeight = DEFAULT_HEIGHT;

    colorAspects_.size = sizeof(CodecVideoColorspace);
    colorAspects_.version.nVersion = 0x00000101;
    colorAspects_.portIndex = PORT_OUT;
}

Sm8850V4l2Component::~Sm8850V4l2Component()
{
    workerStop_.store(true);
    WakeWorker();
    if (worker_.joinable()) {
        worker_.join();
    }
    std::lock_guard<std::mutex> lk(mutex_);
    CloseV4l2DeviceLocked();
    for (uint32_t p = 0; p < 2; ++p) {
        for (BufferSlot *s : ports_[p].slots) {
            FreeSlotResources(s);
            delete s;
        }
        ports_[p].slots.clear();
    }
    if (wakeFd_ >= 0) {
        close(wakeFd_);
        wakeFd_ = -1;
    }
}

void Sm8850V4l2Component::UpdatePortGeometryLocked(PortState &port)
{
    bool isRaw = (IsEncoder() && port.def.nPortIndex == PORT_IN) ||
                 (!IsEncoder() && port.def.nPortIndex == PORT_OUT);
    if (isRaw) {
        uint32_t w = std::max<uint32_t>(port.def.format.video.nFrameWidth, 16);
        uint32_t h = std::max<uint32_t>(port.def.format.video.nFrameHeight, 16);
        uint32_t stride = AlignUp(w, 64);
        uint32_t sliceH = AlignUp(h, 2);
        port.def.format.video.nStride = static_cast<OMX_S32>(stride);
        port.def.format.video.nSliceHeight = sliceH;
        if (port.codecColorFormat == PIXEL_FMT_RGBA) {
            port.def.nBufferSize = stride * sliceH * 4;
        } else {
            port.def.nBufferSize = stride * sliceH * 3 / 2;
        }
    } else {
        if (port.def.nBufferSize < 512 * 1024) {
            port.def.nBufferSize = DEFAULT_BITSTREAM_SIZE;
        }
    }
}

OMX_ERRORTYPE Sm8850V4l2Component::Init(OMX_PTR appData, OMX_CALLBACKTYPE *callbacks)
{
    if (callbacks == nullptr) {
        return OMX_ErrorBadParameter;
    }
    appData_ = appData;
    callbacks_ = *callbacks;
    wakeFd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeFd_ < 0) {
        CLOGE("eventfd failed errno=%{public}d", errno);
        return OMX_ErrorInsufficientResources;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (!OpenV4l2DeviceLocked()) {
        return OMX_ErrorHardware;
    }
    CLOGI("initialized successfully (v4l2Fd=%{public}d)", v4l2Fd_);
    return OMX_ErrorNone;
}

bool Sm8850V4l2Component::OpenV4l2DeviceLocked()
{
    if (v4l2Fd_ >= 0) {
        return true;
    }
    const char *dev = IsEncoder() ? "/dev/video33" : "/dev/video32";
    v4l2Fd_ = open(dev, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (v4l2Fd_ < 0) {
        CLOGE("open %{public}s failed errno=%{public}d (%{public}s)", dev, errno, strerror(errno));
        return false;
    }
    v4l2Faulted_ = false;
    if (!IsEncoder()) {
        struct v4l2_event_subscription sub {};
        sub.type = V4L2_EVENT_SOURCE_CHANGE;
        if (ioctl(v4l2Fd_, VIDIOC_SUBSCRIBE_EVENT, &sub) < 0) {
            CLOGW("VIDIOC_SUBSCRIBE_EVENT SOURCE_CHANGE failed errno=%{public}d", errno);
        }
    }
    return true;
}

void Sm8850V4l2Component::CloseV4l2DeviceLocked()
{
    if (v4l2Fd_ >= 0) {
        StreamOffQueueLocked(ports_[PORT_IN], V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
        StreamOffQueueLocked(ports_[PORT_OUT], V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
        close(v4l2Fd_);
        v4l2Fd_ = -1;
    }
    v4l2Faulted_ = false;
}

void Sm8850V4l2Component::StreamOffQueueLocked(PortState &port, uint32_t v4l2Type)
{
    if (v4l2Fd_ >= 0 && port.streaming) {
        int t = static_cast<int>(v4l2Type);
        if (ioctl(v4l2Fd_, VIDIOC_STREAMOFF, &t) < 0) {
            CLOGW("STREAMOFF type=%{public}u failed errno=%{public}d", v4l2Type, errno);
        }
        port.streaming = false;
    }
    for (BufferSlot *s : port.slots) {
        s->inDriver = false;
    }
}

bool Sm8850V4l2Component::ConfigureV4l2FormatsLocked()
{
    if (!OpenV4l2DeviceLocked()) {
        return false;
    }
    uint32_t w = std::max<uint32_t>(ports_[PORT_IN].def.format.video.nFrameWidth, 16);
    uint32_t h = std::max<uint32_t>(ports_[PORT_IN].def.format.video.nFrameHeight, 16);

    if (IsEncoder()) {
        struct v4l2_format capFmt {};
        capFmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        capFmt.fmt.pix_mp.width = w;
        capFmt.fmt.pix_mp.height = h;
        capFmt.fmt.pix_mp.pixelformat = ports_[PORT_OUT].v4l2PixFmt;
        capFmt.fmt.pix_mp.num_planes = 1;
        capFmt.fmt.pix_mp.plane_fmt[0].sizeimage = ports_[PORT_OUT].def.nBufferSize;
        if (ioctl(v4l2Fd_, VIDIOC_S_FMT, &capFmt) < 0) {
            CLOGE("enc S_FMT CAPTURE failed errno=%{public}d", errno);
            return false;
        }
        ports_[PORT_OUT].v4l2Width = capFmt.fmt.pix_mp.width;
        ports_[PORT_OUT].v4l2Height = capFmt.fmt.pix_mp.height;
        ports_[PORT_OUT].v4l2SizeImage = capFmt.fmt.pix_mp.plane_fmt[0].sizeimage;

        struct v4l2_format outFmt {};
        outFmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        outFmt.fmt.pix_mp.width = w;
        outFmt.fmt.pix_mp.height = h;
        outFmt.fmt.pix_mp.pixelformat = GraphicFmtToV4l2(ports_[PORT_IN].codecColorFormat);
        outFmt.fmt.pix_mp.num_planes = 1;
        if (ioctl(v4l2Fd_, VIDIOC_S_FMT, &outFmt) < 0) {
            CLOGE("enc S_FMT OUTPUT failed errno=%{public}d", errno);
            return false;
        }
        ports_[PORT_IN].v4l2PixFmt = outFmt.fmt.pix_mp.pixelformat;
        ports_[PORT_IN].v4l2Width = outFmt.fmt.pix_mp.width;
        ports_[PORT_IN].v4l2Height = outFmt.fmt.pix_mp.height;
        ports_[PORT_IN].v4l2Bpl = outFmt.fmt.pix_mp.plane_fmt[0].bytesperline;
        ports_[PORT_IN].v4l2SizeImage = outFmt.fmt.pix_mp.plane_fmt[0].sizeimage;
        ApplyEncoderControlsLocked();
        CLOGI("enc configured: in=%{public}ux%{public}u(bpl=%{public}u,sz=%{public}u) outSz=%{public}u",
              ports_[PORT_IN].v4l2Width, ports_[PORT_IN].v4l2Height,
              ports_[PORT_IN].v4l2Bpl, ports_[PORT_IN].v4l2SizeImage,
              ports_[PORT_OUT].v4l2SizeImage);
    } else {
        struct v4l2_format outFmt {};
        outFmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        outFmt.fmt.pix_mp.width = w;
        outFmt.fmt.pix_mp.height = h;
        outFmt.fmt.pix_mp.pixelformat = ports_[PORT_IN].v4l2PixFmt;
        outFmt.fmt.pix_mp.num_planes = 1;
        outFmt.fmt.pix_mp.plane_fmt[0].sizeimage = ports_[PORT_IN].def.nBufferSize;
        if (ioctl(v4l2Fd_, VIDIOC_S_FMT, &outFmt) < 0) {
            CLOGE("dec S_FMT OUTPUT failed errno=%{public}d", errno);
            return false;
        }
        ports_[PORT_IN].v4l2Width = outFmt.fmt.pix_mp.width;
        ports_[PORT_IN].v4l2Height = outFmt.fmt.pix_mp.height;
        ports_[PORT_IN].v4l2SizeImage = outFmt.fmt.pix_mp.plane_fmt[0].sizeimage;

        struct v4l2_format capFmt {};
        capFmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        capFmt.fmt.pix_mp.width = w;
        capFmt.fmt.pix_mp.height = h;
        // SM8850 msm_vidc Iris4 silently stalls with V4L2_PIX_FMT_NV21; always decode to NV12
        // and swap U/V on output when client requested PIXEL_FMT_NV21.
        capFmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
        capFmt.fmt.pix_mp.num_planes = 1;
        if (ioctl(v4l2Fd_, VIDIOC_S_FMT, &capFmt) < 0) {
            CLOGE("dec S_FMT CAPTURE failed errno=%{public}d", errno);
            return false;
        }
        ports_[PORT_OUT].v4l2PixFmt = capFmt.fmt.pix_mp.pixelformat;
        ports_[PORT_OUT].v4l2Width = capFmt.fmt.pix_mp.width;
        ports_[PORT_OUT].v4l2Height = capFmt.fmt.pix_mp.height;
        ports_[PORT_OUT].v4l2Bpl = capFmt.fmt.pix_mp.plane_fmt[0].bytesperline;
        ports_[PORT_OUT].v4l2SizeImage = capFmt.fmt.pix_mp.plane_fmt[0].sizeimage;
        ApplyDecoderControlsLocked();
        CLOGI("dec configured: inSz=%{public}u cap=%{public}ux%{public}u(bpl=%{public}u,sz=%{public}u) lowLat=%{public}d",
              ports_[PORT_IN].v4l2SizeImage,
              ports_[PORT_OUT].v4l2Width, ports_[PORT_OUT].v4l2Height,
              ports_[PORT_OUT].v4l2Bpl, ports_[PORT_OUT].v4l2SizeImage,
              decLowLatency_ ? 1 : 0);
    }
    return true;
}

bool Sm8850V4l2Component::ApplyDecoderControlsLocked()
{
    if (v4l2Fd_ < 0 || IsEncoder() || !decLowLatency_) {
        return true;
    }
    auto setCtrl = [this](uint32_t id, int32_t val, const char *label) {
        struct v4l2_control c {};
        c.id = id;
        c.value = val;
        int rc = ioctl(v4l2Fd_, VIDIOC_S_CTRL, &c);
        CLOGI("dec S_CTRL %{public}s(0x%{public}x)=%{public}d rc=%{public}d errno=%{public}d",
              label, id, val, rc, rc < 0 ? errno : 0);
    };
    // V4L2_CID_MPEG_VIDC_LOWLATENCY_MODE (0x00992003) + V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY*
    setCtrl(0x00992003, 1, "LOWLATENCY_MODE");
    setCtrl(0x00990b8e, 1, "DISPLAY_DELAY_ENABLE");
    setCtrl(0x00990b8d, 0, "DISPLAY_DELAY");
    return true;
}

bool Sm8850V4l2Component::ApplyEncoderControlsLocked()
{
    if (v4l2Fd_ < 0 || !IsEncoder()) {
        return false;
    }
    auto setCtrl = [this](uint32_t id, int32_t val) {
        struct v4l2_control c {};
        c.id = id;
        c.value = val;
        if (ioctl(v4l2Fd_, VIDIOC_S_CTRL, &c) < 0) {
            CLOGD("S_CTRL id=0x%{public}x val=%{public}d errno=%{public}d", id, val, errno);
        }
    };
    setCtrl(V4L2_CID_MPEG_VIDEO_HEADER_MODE, V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME);
    setCtrl(V4L2_CID_MPEG_VIDEO_BITRATE, static_cast<int32_t>(encBitrate_));
    if (encBitrateMode_ == 1) {
        setCtrl(V4L2_CID_MPEG_VIDEO_BITRATE_MODE, V4L2_MPEG_VIDEO_BITRATE_MODE_CBR);
    } else if (encBitrateMode_ == 3) {
        setCtrl(V4L2_CID_MPEG_VIDEO_BITRATE_MODE, V4L2_MPEG_VIDEO_BITRATE_MODE_CQ);
    } else {
        setCtrl(V4L2_CID_MPEG_VIDEO_BITRATE_MODE, V4L2_MPEG_VIDEO_BITRATE_MODE_VBR);
    }
    if (encGopSize_ > 0) {
        setCtrl(V4L2_CID_MPEG_VIDEO_GOP_SIZE, static_cast<int32_t>(encGopSize_));
    }
    if (encFramerateFps_ > 0) {
        struct v4l2_streamparm sp {};
        sp.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        sp.parm.output.timeperframe.numerator = 1;
        sp.parm.output.timeperframe.denominator = encFramerateFps_;
        ioctl(v4l2Fd_, VIDIOC_S_PARM, &sp);
    }
    return true;
}

bool Sm8850V4l2Component::EnsureV4l2OutReadyLocked()
{
    auto &p = ports_[PORT_IN];
    if (!p.reqbufsDone) {
        uint32_t cnt = std::max<uint32_t>(static_cast<uint32_t>(p.slots.size()), 4);
        if (cnt > MAX_V4L2_SLOTS) {
            cnt = MAX_V4L2_SLOTS;
        }
        struct v4l2_requestbuffers req {};
        req.count = cnt;
        req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        req.memory = V4L2_MEMORY_DMABUF;
        if (ioctl(v4l2Fd_, VIDIOC_REQBUFS, &req) < 0) {
            CLOGE("REQBUFS OUTPUT failed errno=%{public}d", errno);
            return false;
        }
        p.v4l2BufCount = req.count;
        p.reqbufsDone = true;

        // msm_vidc updates sizeimage inside vb2_queue_setup; refresh via G_FMT!
        struct v4l2_format fmt {};
        fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        if (ioctl(v4l2Fd_, VIDIOC_G_FMT, &fmt) == 0) {
            p.v4l2Width = fmt.fmt.pix_mp.width;
            p.v4l2Height = fmt.fmt.pix_mp.height;
            p.v4l2Bpl = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
            p.v4l2SizeImage = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
            CLOGI("OUTPUT post-REQBUFS: count=%{public}u %{public}ux%{public}u bpl=%{public}u sz=%{public}u",
                  p.v4l2BufCount, p.v4l2Width, p.v4l2Height, p.v4l2Bpl, p.v4l2SizeImage);
        }
    }
    if (!p.streaming) {
        int t = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        if (ioctl(v4l2Fd_, VIDIOC_STREAMON, &t) < 0) {
            CLOGE("STREAMON OUTPUT failed errno=%{public}d", errno);
            return false;
        }
        p.streaming = true;
    }
    return true;
}

bool Sm8850V4l2Component::EnsureV4l2CapReadyLocked()
{
    auto &p = ports_[PORT_OUT];
    if (!p.reqbufsDone) {
        uint32_t cnt = std::max<uint32_t>(static_cast<uint32_t>(p.slots.size()), 4);
        if (cnt > MAX_V4L2_SLOTS) {
            cnt = MAX_V4L2_SLOTS;
        }
        struct v4l2_requestbuffers req {};
        req.count = cnt;
        req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        req.memory = V4L2_MEMORY_DMABUF;
        if (ioctl(v4l2Fd_, VIDIOC_REQBUFS, &req) < 0) {
            CLOGE("REQBUFS CAPTURE failed errno=%{public}d", errno);
            return false;
        }
        p.v4l2BufCount = req.count;
        p.reqbufsDone = true;

        // Refresh sizeimage after REQBUFS (critical for SM8850 msm_vidc)
        struct v4l2_format fmt {};
        fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        if (ioctl(v4l2Fd_, VIDIOC_G_FMT, &fmt) == 0) {
            p.v4l2Width = fmt.fmt.pix_mp.width;
            p.v4l2Height = fmt.fmt.pix_mp.height;
            p.v4l2Bpl = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
            p.v4l2SizeImage = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
            CLOGI("CAPTURE post-REQBUFS: count=%{public}u %{public}ux%{public}u bpl=%{public}u sz=%{public}u",
                  p.v4l2BufCount, p.v4l2Width, p.v4l2Height, p.v4l2Bpl, p.v4l2SizeImage);
        }
    }
    if (!p.streaming) {
        int t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        if (ioctl(v4l2Fd_, VIDIOC_STREAMON, &t) < 0) {
            CLOGE("STREAMON CAPTURE failed errno=%{public}d", errno);
            return false;
        }
        p.streaming = true;
    }
    return true;
}

bool Sm8850V4l2Component::EnsureSlotBackingDmaLocked(BufferSlot *slot, size_t minSize)
{
    size_t need = (minSize + 4095ULL) & ~4095ULL;
    if (need == 0) {
        need = 4096;
    }
    if (slot->dmaFd >= 0 && slot->dmaSize >= need) {
        return true;
    }
    if (slot->dmaMap != nullptr) {
        munmap(slot->dmaMap, slot->dmaSize);
        slot->dmaMap = nullptr;
    }
    if (slot->dmaFd >= 0) {
        close(slot->dmaFd);
        slot->dmaFd = -1;
        slot->dmaSize = 0;
    }
    int fd = AllocDmaBuf(need);
    if (fd < 0) {
        return false;
    }
    void *map = mmap(nullptr, need, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        CLOGE("mmap dmaFd=%{public}d size=%{public}zu failed errno=%{public}d", fd, need, errno);
        close(fd);
        return false;
    }
    slot->dmaFd = fd;
    slot->dmaMap = map;
    slot->dmaSize = need;
    return true;
}

void Sm8850V4l2Component::FreeSlotResources(BufferSlot *slot)
{
    if (slot == nullptr) {
        return;
    }
    if (slot->dmaMap != nullptr) {
        munmap(slot->dmaMap, slot->dmaSize);
        slot->dmaMap = nullptr;
    }
    if (slot->dmaFd >= 0) {
        close(slot->dmaFd);
        slot->dmaFd = -1;
    }
    slot->dmaSize = 0;
}

void Sm8850V4l2Component::WakeWorker()
{
    if (wakeFd_ >= 0) {
        uint64_t one = 1;
        ssize_t ignored = write(wakeFd_, &one, sizeof(one));
        (void)ignored;
    }
}

void Sm8850V4l2Component::DispatchEvents(const std::vector<std::tuple<OMX_EVENTTYPE, OMX_U32, OMX_U32>> &events)
{
    if (callbacks_.EventHandler == nullptr) {
        return;
    }
    for (const auto &ev : events) {
        callbacks_.EventHandler(&omxComp_, appData_, std::get<0>(ev), std::get<1>(ev), std::get<2>(ev), nullptr);
    }
}

void Sm8850V4l2Component::DispatchBufferCallbacks(const std::vector<OMX_BUFFERHEADERTYPE *> &ebds,
                                                  const std::vector<OMX_BUFFERHEADERTYPE *> &fbds)
{
    if (callbacks_.EmptyBufferDone != nullptr) {
        for (auto *hdr : ebds) {
            callbacks_.EmptyBufferDone(&omxComp_, appData_, hdr);
        }
    }
    if (callbacks_.FillBufferDone != nullptr) {
        for (auto *hdr : fbds) {
            callbacks_.FillBufferDone(&omxComp_, appData_, hdr);
        }
    }
}

void Sm8850V4l2Component::ReturnPendingBuffersLocked(uint32_t portIndex,
    std::vector<OMX_BUFFERHEADERTYPE *> &outEbd,
    std::vector<OMX_BUFFERHEADERTYPE *> &outFbd)
{
    if (portIndex == PORT_IN || portIndex == OMX_ALL) {
        pendingIn_.clear();
        for (BufferSlot *s : ports_[PORT_IN].slots) {
            if (s->ownedByComp) {
                s->ownedByComp = false;
                s->inDriver = false;
                s->header.nFilledLen = 0;
                outEbd.push_back(&s->header);
            }
        }
    }
    if (portIndex == PORT_OUT || portIndex == OMX_ALL) {
        pendingOut_.clear();
        for (BufferSlot *s : ports_[PORT_OUT].slots) {
            if (s->ownedByComp) {
                s->ownedByComp = false;
                s->inDriver = false;
                s->header.nFilledLen = 0;
                s->header.nFlags = 0;
                outFbd.push_back(&s->header);
            }
        }
    }
}

void Sm8850V4l2Component::TryCompletePendingTransitionLocked(
    std::vector<std::tuple<OMX_EVENTTYPE, OMX_U32, OMX_U32>> &events)
{
    // Check PortDisable completion
    for (uint32_t p = 0; p < 2; ++p) {
        if (pendingPortDisable_[p] && ports_[p].slots.empty()) {
            pendingPortDisable_[p] = false;
            ports_[p].enabled = false;
            ports_[p].def.bEnabled = OMX_FALSE;
            ports_[p].populated = false;
            ports_[p].def.bPopulated = OMX_FALSE;
            if (v4l2Fd_ >= 0 && ports_[p].reqbufsDone) {
                struct v4l2_requestbuffers req {};
                req.count = 0;
                req.type = (p == PORT_IN) ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE : V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
                req.memory = V4L2_MEMORY_DMABUF;
                ioctl(v4l2Fd_, VIDIOC_REQBUFS, &req);
                ports_[p].reqbufsDone = false;
            }
            CLOGI("PortDisable complete port=%{public}u", p);
            events.emplace_back(OMX_EventCmdComplete, OMX_CommandPortDisable, p);
        }
    }

    // Check PortEnable completion
    for (uint32_t p = 0; p < 2; ++p) {
        if (pendingPortEnable_[p] && ports_[p].slots.size() >= ports_[p].def.nBufferCountActual) {
            pendingPortEnable_[p] = false;
            ports_[p].enabled = true;
            ports_[p].def.bEnabled = OMX_TRUE;
            ports_[p].populated = true;
            ports_[p].def.bPopulated = OMX_TRUE;
            if (p == PORT_OUT) {
                waitingPortReconfig_ = false;
            }
            CLOGI("PortEnable complete port=%{public}u (bufs=%{public}zu)", p, ports_[p].slots.size());
            events.emplace_back(OMX_EventCmdComplete, OMX_CommandPortEnable, p);
            WakeWorker();
        }
    }

    // Check Loaded -> Idle completion
    if (pendingState_ == OMX_StateIdle && state_ == OMX_StateLoaded) {
        bool inReady = !ports_[PORT_IN].enabled ||
            (ports_[PORT_IN].slots.size() >= ports_[PORT_IN].def.nBufferCountActual);
        bool outReady = !ports_[PORT_OUT].enabled ||
            (ports_[PORT_OUT].slots.size() >= ports_[PORT_OUT].def.nBufferCountActual);
        if (inReady && outReady) {
            ports_[PORT_IN].populated = ports_[PORT_IN].enabled;
            ports_[PORT_IN].def.bPopulated = ports_[PORT_IN].populated ? OMX_TRUE : OMX_FALSE;
            ports_[PORT_OUT].populated = ports_[PORT_OUT].enabled;
            ports_[PORT_OUT].def.bPopulated = ports_[PORT_OUT].populated ? OMX_TRUE : OMX_FALSE;
            state_ = OMX_StateIdle;
            pendingState_ = OMX_StateInvalid;
            CLOGI("State Loaded -> Idle complete");
            events.emplace_back(OMX_EventCmdComplete, OMX_CommandStateSet, OMX_StateIdle);
        }
    }

    // Check Idle -> Loaded completion
    if (pendingState_ == OMX_StateLoaded && state_ == OMX_StateIdle) {
        if (ports_[PORT_IN].slots.empty() && ports_[PORT_OUT].slots.empty()) {
            if (v4l2Fd_ >= 0) {
                for (uint32_t p = 0; p < 2; ++p) {
                    if (ports_[p].reqbufsDone) {
                        struct v4l2_requestbuffers req {};
                        req.count = 0;
                        req.type = (p == PORT_IN) ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
                                                  : V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
                        req.memory = V4L2_MEMORY_DMABUF;
                        ioctl(v4l2Fd_, VIDIOC_REQBUFS, &req);
                        ports_[p].reqbufsDone = false;
                    }
                }
            }
            state_ = OMX_StateLoaded;
            pendingState_ = OMX_StateInvalid;
            CLOGI("State Idle -> Loaded complete");
            events.emplace_back(OMX_EventCmdComplete, OMX_CommandStateSet, OMX_StateLoaded);
        }
    }
}

OMX_ERRORTYPE Sm8850V4l2Component::HandleSendCommand(OMX_COMMANDTYPE cmd, OMX_U32 param1)
{
    std::vector<std::tuple<OMX_EVENTTYPE, OMX_U32, OMX_U32>> events;
    std::vector<OMX_BUFFERHEADERTYPE *> ebds;
    std::vector<OMX_BUFFERHEADERTYPE *> fbds;

    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (cmd == OMX_CommandStateSet) {
            auto target = static_cast<OMX_STATETYPE>(param1);
            CLOGI("SendCommand StateSet %{public}d -> %{public}d", state_, target);
            if (target == state_) {
                events.emplace_back(OMX_EventError, OMX_ErrorSameState, 0);
            } else if (state_ == OMX_StateLoaded && target == OMX_StateIdle) {
                pendingState_ = OMX_StateIdle;
                ConfigureV4l2FormatsLocked();
                TryCompletePendingTransitionLocked(events);
            } else if ((state_ == OMX_StateIdle || state_ == OMX_StatePause) && target == OMX_StateExecuting) {
                if (state_ == OMX_StateIdle) {
                    inputEosSent_ = false;
                    outputEosEmitted_ = false;
                    gotAnyDecodedFrame_ = false;
                    drcSeen_ = false;
                    decIsP010_ = false;
                    waitingPortReconfig_ = false;
                    if (!worker_.joinable()) {
                        workerStop_.store(false);
                        worker_ = std::thread(&Sm8850V4l2Component::WorkerLoop, this);
                    }
                }
                state_ = OMX_StateExecuting;
                pendingState_ = OMX_StateInvalid;
                events.emplace_back(OMX_EventCmdComplete, OMX_CommandStateSet, OMX_StateExecuting);
                WakeWorker();
            } else if (state_ == OMX_StateExecuting && target == OMX_StatePause) {
                state_ = OMX_StatePause;
                events.emplace_back(OMX_EventCmdComplete, OMX_CommandStateSet, OMX_StatePause);
            } else if ((state_ == OMX_StateExecuting || state_ == OMX_StatePause) && target == OMX_StateIdle) {
                state_ = OMX_StateIdle;
                StreamOffQueueLocked(ports_[PORT_IN], V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
                StreamOffQueueLocked(ports_[PORT_OUT], V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
                ReturnPendingBuffersLocked(OMX_ALL, ebds, fbds);
                events.emplace_back(OMX_EventCmdComplete, OMX_CommandStateSet, OMX_StateIdle);
                WakeWorker();
            } else if (state_ == OMX_StateIdle && target == OMX_StateLoaded) {
                pendingState_ = OMX_StateLoaded;
                TryCompletePendingTransitionLocked(events);
            } else {
                state_ = target;
                events.emplace_back(OMX_EventCmdComplete, OMX_CommandStateSet, target);
            }
        } else if (cmd == OMX_CommandFlush) {
            CLOGI("SendCommand Flush port=%{public}u", param1);
            if (param1 == PORT_IN || param1 == OMX_ALL) {
                StreamOffQueueLocked(ports_[PORT_IN], V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
                ReturnPendingBuffersLocked(PORT_IN, ebds, fbds);
                inputEosSent_ = false;
                events.emplace_back(OMX_EventCmdComplete, OMX_CommandFlush, PORT_IN);
            }
            if (param1 == PORT_OUT || param1 == OMX_ALL) {
                StreamOffQueueLocked(ports_[PORT_OUT], V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
                ReturnPendingBuffersLocked(PORT_OUT, ebds, fbds);
                outputEosEmitted_ = false;
                events.emplace_back(OMX_EventCmdComplete, OMX_CommandFlush, PORT_OUT);
            }
            WakeWorker();
        } else if (cmd == OMX_CommandPortDisable) {
            CLOGI("SendCommand PortDisable port=%{public}u", param1);
            if (param1 < 2) {
                uint32_t v4l2Type = (param1 == PORT_IN) ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
                                                        : V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
                StreamOffQueueLocked(ports_[param1], v4l2Type);
                ReturnPendingBuffersLocked(param1, ebds, fbds);
                pendingPortDisable_[param1] = true;
                TryCompletePendingTransitionLocked(events);
                WakeWorker();
            }
        } else if (cmd == OMX_CommandPortEnable) {
            CLOGI("SendCommand PortEnable port=%{public}u", param1);
            if (param1 < 2) {
                ports_[param1].enabled = true;
                ports_[param1].def.bEnabled = OMX_TRUE;
                pendingPortEnable_[param1] = true;
                TryCompletePendingTransitionLocked(events);
                WakeWorker();
            }
        } else {
            return OMX_ErrorUnsupportedSetting;
        }
    }

    DispatchBufferCallbacks(ebds, fbds);
    DispatchEvents(events);
    return OMX_ErrorNone;
}

OMX_ERRORTYPE Sm8850V4l2Component::HandleGetParameter(OMX_INDEXTYPE idx, OMX_PTR param)
{
    if (param == nullptr) {
        return OMX_ErrorBadParameter;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    switch (static_cast<uint32_t>(idx)) {
        case OMX_IndexParamVideoInit: {
            auto *p = reinterpret_cast<OMX_PORT_PARAM_TYPE *>(param);
            p->nPorts = 2;
            p->nStartPortNumber = 0;
            return OMX_ErrorNone;
        }
        case OMX_IndexParamPortDefinition: {
            auto *p = reinterpret_cast<OMX_PARAM_PORTDEFINITIONTYPE *>(param);
            if (p->nPortIndex >= 2) {
                return OMX_ErrorBadPortIndex;
            }
            *p = ports_[p->nPortIndex].def;
            return OMX_ErrorNone;
        }
        case OMX_IndexParamVideoPortFormat: {
            auto *p = reinterpret_cast<OMX_VIDEO_PARAM_PORTFORMATTYPE *>(param);
            if (p->nPortIndex >= 2) {
                return OMX_ErrorBadPortIndex;
            }
            if (p->nIndex > 0) {
                return OMX_ErrorNoMore;
            }
            p->eCompressionFormat = ports_[p->nPortIndex].def.format.video.eCompressionFormat;
            p->eColorFormat = ports_[p->nPortIndex].def.format.video.eColorFormat;
            p->xFramerate = ports_[p->nPortIndex].def.format.video.xFramerate;
            return OMX_ErrorNone;
        }
        case OMX_IndexCodecVideoPortFormat: {
            auto *p = reinterpret_cast<CodecVideoPortFormatParam *>(param);
            if (p->portIndex >= 2) {
                return OMX_ErrorBadPortIndex;
            }
            p->codecColorFormat = ports_[p->portIndex].codecColorFormat;
            p->codecCompressFormat = ports_[p->portIndex].def.format.video.eCompressionFormat;
            p->framerate = ports_[p->portIndex].def.format.video.xFramerate;
            return OMX_ErrorNone;
        }
        case OMX_IndexParamSupportBufferType: {
            auto *p = reinterpret_cast<SupportBufferType *>(param);
            if (p->portIndex >= 2) {
                return OMX_ErrorBadPortIndex;
            }
            if (IsEncoder()) {
                p->bufferTypes = (p->portIndex == PORT_IN)
                    ? (CODEC_BUFFER_TYPE_DYNAMIC_HANDLE | CODEC_BUFFER_TYPE_HANDLE | CODEC_BUFFER_TYPE_AVSHARE_MEM_FD)
                    : CODEC_BUFFER_TYPE_AVSHARE_MEM_FD;
            } else {
                p->bufferTypes = (p->portIndex == PORT_IN)
                    ? CODEC_BUFFER_TYPE_AVSHARE_MEM_FD
                    : (CODEC_BUFFER_TYPE_HANDLE | CODEC_BUFFER_TYPE_AVSHARE_MEM_FD);
            }
            return OMX_ErrorNone;
        }
        case OMX_IndexParamGetBufferHandleUsage: {
            auto *p = reinterpret_cast<GetBufferHandleUsageParams *>(param);
            if (p->portIndex >= 2) {
                return OMX_ErrorBadPortIndex;
            }
            p->usage = HBM_USE_CPU_READ | HBM_USE_CPU_WRITE | HBM_USE_MEM_DMA;
            // Omit HBM_USE_VIDEO_{ENCODER,DECODER} (bits 14/15) until buffer_vdi.cpp enables them
            // so AllocMem stays within existing linear DMA-heap SUPPORTED_USAGE.
            (void)0;
            return OMX_ErrorNone;
        }
        case OMX_IndexParamVideoBitrate: {
            auto *p = reinterpret_cast<OMX_VIDEO_PARAM_BITRATETYPE *>(param);
            p->nTargetBitrate = encBitrate_;
            p->eControlRate = (encBitrateMode_ == 1) ? OMX_Video_ControlRateConstant
                                                     : OMX_Video_ControlRateVariable;
            return OMX_ErrorNone;
        }
        case OMX_IndexParamVideoAvc: {
            auto *p = reinterpret_cast<OMX_VIDEO_PARAM_AVCTYPE *>(param);
            p->eProfile = (encProfile_ != 0) ? static_cast<OMX_VIDEO_AVCPROFILETYPE>(encProfile_)
                                             : OMX_VIDEO_AVCProfileHigh;
            p->eLevel = (encLevel_ != 0) ? static_cast<OMX_VIDEO_AVCLEVELTYPE>(encLevel_)
                                         : OMX_VIDEO_AVCLevel41;
            p->nPFrames = (encGopSize_ > 1) ? (encGopSize_ - 1) : 29;
            p->nBFrames = 0;
            return OMX_ErrorNone;
        }
        case OMX_IndexParamVideoHevc: {
            auto *p = reinterpret_cast<CodecVideoParamHevc *>(param);
            p->profile = (encProfile_ != 0) ? static_cast<CodecHevcProfile>(encProfile_)
                                            : CODEC_HEVC_PROFILE_MAIN;
            p->level = (encLevel_ != 0) ? static_cast<CodecHevcLevel>(encLevel_)
                                        : CODEC_HEVC_MAIN_TIER_LEVEL41;
            p->keyFrameInterval = encGopSize_;
            return OMX_ErrorNone;
        }
        case OMX_IndexColorAspects: {
            auto *p = reinterpret_cast<CodecVideoColorspace *>(param);
            *p = colorAspects_;
            return OMX_ErrorNone;
        }
        case OMX_IndexParamLowLatency: { // 0x6fa00010U in OHOS 5.0+/7.0
            auto *p = reinterpret_cast<OMX_CONFIG_BOOLEANTYPE *>(param);
            p->bEnabled = decLowLatency_ ? OMX_TRUE : OMX_FALSE;
            return OMX_ErrorNone;
        }
        case OMX_IndexParamStandardComponentRole: {
            auto *p = reinterpret_cast<OMX_PARAM_COMPONENTROLETYPE *>(param);
            const char *role = IsEncoder()
                ? (IsHevc() ? "video_encoder.hevc" : "video_encoder.avc")
                : (IsHevc() ? "video_decoder.hevc" : "video_decoder.avc");
            std::strncpy(reinterpret_cast<char *>(p->cRole), role, OMX_MAX_STRINGNAME_SIZE - 1);
            return OMX_ErrorNone;
        }
        default:
            CLOGD("GetParameter unsupported idx=0x%{public}x", static_cast<uint32_t>(idx));
            return OMX_ErrorUnsupportedIndex;
    }
}

OMX_ERRORTYPE Sm8850V4l2Component::HandleSetParameter(OMX_INDEXTYPE idx, OMX_PTR param)
{
    if (param == nullptr) {
        return OMX_ErrorBadParameter;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    switch (static_cast<uint32_t>(idx)) {
        case OMX_IndexParamStandardComponentRole:
        case OMX_IndexParamProcessName:
        case OMX_IndexParamWorkingFrequency:
        case OMX_IndexParamLowLatency: { // 0x6fa00010U in OHOS 5.0+/7.0
            auto *p = reinterpret_cast<OMX_CONFIG_BOOLEANTYPE *>(param);
            decLowLatency_ = (p->bEnabled == OMX_TRUE);
            CLOGI("Set OMX_IndexParamLowLatency enabled=%{public}d", decLowLatency_ ? 1 : 0);
            // Applied in ConfigureV4l2FormatsLocked() after VIDIOC_S_FMT(OUTPUT/CAPTURE)
            return OMX_ErrorNone;
        }
        case 0x6fa00022U: // QXS HDecoder FreezeBuffers / ActiveBuffers
        case 0x6fa00023U: // QXS HDecoder DecreaseFreq / RecoverFreq
        case 0x6fa0002bU: // QXS HCodec SetLowPowerPlayerMode (OMX_IndexParamLppMode)
        case 0x6fa0002dU: // QXS HDecoder SetLppTargetPts
        case 0x6fa00035U: // QXS HDecoder SetUsageToVendor
        case OMX_IndexCodecExtEnableNativeBuffer:
        case OMX_IndexParamVideoProfileLevelCurrent:
        case OMX_IndexCodecExtConfigOperatingRate:
        case OMX_IndexCodecExtConfigPriority:
        case OMX_IndexCodecExtConfigAutoFramerateConversion:
            return OMX_ErrorNone;

        case OMX_IndexParamUseBufferType: {
            auto *p = reinterpret_cast<UseBufferType *>(param);
            if (p->portIndex >= 2) {
                return OMX_ErrorBadPortIndex;
            }
            ports_[p->portIndex].bufferType = p->bufferType;
            CLOGI("Set UseBufferType port=%{public}u type=0x%{public}x", p->portIndex, p->bufferType);
            return OMX_ErrorNone;
        }
        case OMX_IndexCodecVideoPortFormat: {
            auto *p = reinterpret_cast<CodecVideoPortFormatParam *>(param);
            if (p->portIndex >= 2) {
                return OMX_ErrorBadPortIndex;
            }
            auto &ps = ports_[p->portIndex];
            if (p->codecColorFormat != 0) {
                ps.codecColorFormat = p->codecColorFormat;
                ps.def.format.video.eColorFormat = static_cast<OMX_COLOR_FORMATTYPE>(p->codecColorFormat);
                bool isRaw = (IsEncoder() && p->portIndex == PORT_IN) ||
                             (!IsEncoder() && p->portIndex == PORT_OUT);
                if (isRaw) {
                    ps.v4l2PixFmt = IsEncoder() ? GraphicFmtToV4l2(p->codecColorFormat) : V4L2_PIX_FMT_NV12;
                }
            }
            if (p->framerate > 0) {
                ps.def.format.video.xFramerate = p->framerate;
                encFramerateFps_ = std::max<uint32_t>(p->framerate >> 16, 1);
            }
            UpdatePortGeometryLocked(ps);
            CLOGI("Set CodecVideoPortFormat port=%{public}u colorFmt=%{public}u fps=%{public}u",
                  p->portIndex, ps.codecColorFormat, p->framerate >> 16);
            return OMX_ErrorNone;
        }
        case OMX_IndexParamVideoPortFormat: {
            auto *p = reinterpret_cast<OMX_VIDEO_PARAM_PORTFORMATTYPE *>(param);
            if (p->nPortIndex >= 2) {
                return OMX_ErrorBadPortIndex;
            }
            auto &ps = ports_[p->nPortIndex];
            if (p->xFramerate > 0) {
                ps.def.format.video.xFramerate = p->xFramerate;
                encFramerateFps_ = std::max<uint32_t>(p->xFramerate >> 16, 1);
            }
            return OMX_ErrorNone;
        }
        case OMX_IndexParamPortDefinition: {
            auto *p = reinterpret_cast<OMX_PARAM_PORTDEFINITIONTYPE *>(param);
            if (p->nPortIndex >= 2) {
                return OMX_ErrorBadPortIndex;
            }
            auto &ps = ports_[p->nPortIndex];
            if (p->nBufferCountActual >= ps.def.nBufferCountMin) {
                ps.def.nBufferCountActual = std::min<uint32_t>(p->nBufferCountActual, MAX_V4L2_SLOTS);
            }
            if (p->format.video.nFrameWidth > 0) {
                ps.def.format.video.nFrameWidth = p->format.video.nFrameWidth;
            }
            if (p->format.video.nFrameHeight > 0) {
                ps.def.format.video.nFrameHeight = p->format.video.nFrameHeight;
            }
            if (p->format.video.xFramerate > 0) {
                ps.def.format.video.xFramerate = p->format.video.xFramerate;
                encFramerateFps_ = std::max<uint32_t>(p->format.video.xFramerate >> 16, 1);
            }
            if (p->nBufferSize > ps.def.nBufferSize) {
                ps.def.nBufferSize = p->nBufferSize;
            }
            UpdatePortGeometryLocked(ps);

            // Keep cropRect & other port dimensions aligned initially
            if (p->nPortIndex == PORT_IN) {
                ports_[PORT_OUT].def.format.video.nFrameWidth = ps.def.format.video.nFrameWidth;
                ports_[PORT_OUT].def.format.video.nFrameHeight = ps.def.format.video.nFrameHeight;
                UpdatePortGeometryLocked(ports_[PORT_OUT]);
                cropRect_.nLeft = 0;
                cropRect_.nTop = 0;
                cropRect_.nWidth = ps.def.format.video.nFrameWidth;
                cropRect_.nHeight = ps.def.format.video.nFrameHeight;
            } else {
                cropRect_.nLeft = 0;
                cropRect_.nTop = 0;
                cropRect_.nWidth = ps.def.format.video.nFrameWidth;
                cropRect_.nHeight = ps.def.format.video.nFrameHeight;
            }
            CLOGI("Set PortDef port=%{public}u %{public}ux%{public}u bufs=%{public}u size=%{public}u",
                  p->nPortIndex, ps.def.format.video.nFrameWidth, ps.def.format.video.nFrameHeight,
                  ps.def.nBufferCountActual, ps.def.nBufferSize);
            return OMX_ErrorNone;
        }
        case OMX_IndexParamVideoBitrate: {
            auto *p = reinterpret_cast<OMX_VIDEO_PARAM_BITRATETYPE *>(param);
            if (p->nTargetBitrate > 0) {
                encBitrate_ = p->nTargetBitrate;
            }
            if (p->eControlRate == OMX_Video_ControlRateConstant) {
                encBitrateMode_ = 1;
            } else if (static_cast<uint32_t>(p->eControlRate) == OMX_Video_ControlRateConstantWithCQ) {
                encBitrateMode_ = 3;
            } else {
                encBitrateMode_ = 2;
            }
            ApplyEncoderControlsLocked();
            return OMX_ErrorNone;
        }
        case OMX_IndexParamControlRateConstantQuality: {
            auto *p = reinterpret_cast<ControlRateConstantQuality *>(param);
            encQuality_ = p->qualityValue;
            encBitrateMode_ = 3;
            return OMX_ErrorNone;
        }
        case OMX_IndexParamVideoAvc: {
            auto *p = reinterpret_cast<OMX_VIDEO_PARAM_AVCTYPE *>(param);
            encProfile_ = p->eProfile;
            encLevel_ = p->eLevel;
            encGopSize_ = p->nPFrames + p->nBFrames + 1;
            ApplyEncoderControlsLocked();
            return OMX_ErrorNone;
        }
        case OMX_IndexParamVideoHevc: {
            auto *p = reinterpret_cast<CodecVideoParamHevc *>(param);
            encProfile_ = p->profile;
            encLevel_ = p->level;
            if (p->keyFrameInterval > 0) {
                encGopSize_ = p->keyFrameInterval;
            }
            ApplyEncoderControlsLocked();
            return OMX_ErrorNone;
        }
        case OMX_IndexColorAspects: {
            auto *p = reinterpret_cast<CodecVideoColorspace *>(param);
            colorAspects_ = *p;
            return OMX_ErrorNone;
        }
        default:
            CLOGD("SetParameter unsupported idx=0x%{public}x", static_cast<uint32_t>(idx));
            return OMX_ErrorUnsupportedIndex;
    }
}

OMX_ERRORTYPE Sm8850V4l2Component::HandleGetConfig(OMX_INDEXTYPE idx, OMX_PTR cfg)
{
    if (cfg == nullptr) {
        return OMX_ErrorBadParameter;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    switch (static_cast<uint32_t>(idx)) {
        case OMX_IndexConfigCommonOutputCrop: {
            auto *r = reinterpret_cast<OMX_CONFIG_RECTTYPE *>(cfg);
            *r = cropRect_;
            return OMX_ErrorNone;
        }
        case OMX_IndexColorAspects: {
            auto *p = reinterpret_cast<CodecVideoColorspace *>(cfg);
            *p = colorAspects_;
            return OMX_ErrorNone;
        }
        default:
            return OMX_ErrorUnsupportedIndex;
    }
}

OMX_ERRORTYPE Sm8850V4l2Component::HandleSetConfig(OMX_INDEXTYPE idx, OMX_PTR cfg)
{
    if (cfg == nullptr) {
        return OMX_ErrorBadParameter;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    switch (static_cast<uint32_t>(idx)) {
        case OMX_IndexConfigVideoBitrate: {
            auto *p = reinterpret_cast<OMX_VIDEO_CONFIG_BITRATETYPE *>(cfg);
            if (p->nEncodeBitrate > 0) {
                encBitrate_ = p->nEncodeBitrate;
                if (v4l2Fd_ >= 0 && IsEncoder()) {
                    struct v4l2_control c {};
                    c.id = V4L2_CID_MPEG_VIDEO_BITRATE;
                    c.value = static_cast<int32_t>(encBitrate_);
                    ioctl(v4l2Fd_, VIDIOC_S_CTRL, &c);
                }
            }
            return OMX_ErrorNone;
        }
        case OMX_IndexConfigVideoFramerate: {
            auto *p = reinterpret_cast<OMX_CONFIG_FRAMERATETYPE *>(cfg);
            if (p->xEncodeFramerate > 0) {
                encFramerateFps_ = std::max<uint32_t>(p->xEncodeFramerate >> 16, 1);
                ApplyEncoderControlsLocked();
            }
            return OMX_ErrorNone;
        }
        case OMX_IndexConfigVideoIntraVOPRefresh: {
            auto *p = reinterpret_cast<OMX_CONFIG_INTRAREFRESHVOPTYPE *>(cfg);
            if (p->IntraRefreshVOP) {
                encForceKeyFrame_ = true;
                if (v4l2Fd_ >= 0 && IsEncoder()) {
                    struct v4l2_control c {};
                    c.id = V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME;
                    c.value = 1;
                    ioctl(v4l2Fd_, VIDIOC_S_CTRL, &c);
                    encForceKeyFrame_ = false;
                }
            }
            return OMX_ErrorNone;
        }
        case OMX_IndexCodecExtConfigOperatingRate:
        case OMX_IndexColorAspects:
            return OMX_ErrorNone;
        default:
            return OMX_ErrorUnsupportedIndex;
    }
}

OMX_ERRORTYPE Sm8850V4l2Component::HandleAllocateBuffer(OMX_BUFFERHEADERTYPE **bufHdr,
    OMX_U32 portIndex, OMX_PTR appPrivate, OMX_U32 sizeBytes)
{
    if (bufHdr == nullptr || portIndex >= 2) {
        return OMX_ErrorBadParameter;
    }
    std::vector<std::tuple<OMX_EVENTTYPE, OMX_U32, OMX_U32>> events;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto &ps = ports_[portIndex];
        auto *slot = new BufferSlot();
        slot->portIndex = portIndex;
        slot->v4l2Index = static_cast<uint32_t>(ps.slots.size());
        slot->allocatedByComp = true;

        size_t allocSz = std::max<size_t>({sizeBytes, ps.def.nBufferSize, ps.v4l2SizeImage, 4096});
        if (!EnsureSlotBackingDmaLocked(slot, allocSz)) {
            delete slot;
            return OMX_ErrorInsufficientResources;
        }

        slot->header.nSize = sizeof(OMX_BUFFERHEADERTYPE);
        slot->header.nVersion.nVersion = 0x00000101;
        slot->header.pBuffer = reinterpret_cast<OMX_U8 *>(slot->dmaMap);
        slot->header.nAllocLen = static_cast<OMX_U32>(allocSz);
        slot->header.pAppPrivate = appPrivate;
        slot->header.pInputPortPrivate = (portIndex == PORT_IN) ? slot : nullptr;
        slot->header.pOutputPortPrivate = (portIndex == PORT_OUT) ? slot : nullptr;
        slot->header.nInputPortIndex = (portIndex == PORT_IN) ? PORT_IN : OMX_ALL;
        slot->header.nOutputPortIndex = (portIndex == PORT_OUT) ? PORT_OUT : OMX_ALL;

        if (appPrivate != nullptr && ps.bufferType == CODEC_BUFFER_TYPE_DMA_MEM_FD) {
            auto *priv = reinterpret_cast<OMXBufferAppPrivateData *>(appPrivate);
            priv->fd = dup(slot->dmaFd);
        }

        ps.slots.push_back(slot);
        *bufHdr = &slot->header;
        TryCompletePendingTransitionLocked(events);
    }
    DispatchEvents(events);
    return OMX_ErrorNone;
}

OMX_ERRORTYPE Sm8850V4l2Component::HandleUseBuffer(OMX_BUFFERHEADERTYPE **bufHdr,
    OMX_U32 portIndex, OMX_PTR appPrivate, OMX_U32 sizeBytes, OMX_U8 *buffer)
{
    if (bufHdr == nullptr || portIndex >= 2) {
        return OMX_ErrorBadParameter;
    }
    std::vector<std::tuple<OMX_EVENTTYPE, OMX_U32, OMX_U32>> events;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto &ps = ports_[portIndex];
        auto *slot = new BufferSlot();
        slot->portIndex = portIndex;
        slot->v4l2Index = static_cast<uint32_t>(ps.slots.size());
        slot->allocatedByComp = false;
        slot->origPBuffer = buffer;

        if (ps.bufferType == CODEC_BUFFER_TYPE_DYNAMIC_HANDLE) {
            slot->isDynamicHandle = true;
        } else if (ps.bufferType == CODEC_BUFFER_TYPE_HANDLE) {
            slot->isHandleMode = true;
        } else if ((IsEncoder() && portIndex == PORT_IN) || (!IsEncoder() && portIndex == PORT_OUT)) {
            // Raw YUV port with UseBuffer defaults to BufferHandle* unless ashmem explicitly requested
            if (ps.bufferType != CODEC_BUFFER_TYPE_AVSHARE_MEM_FD &&
                ps.bufferType != CODEC_BUFFER_TYPE_VIRTUAL_ADDR) {
                slot->isHandleMode = true;
            }
        }

        slot->header.nSize = sizeof(OMX_BUFFERHEADERTYPE);
        slot->header.nVersion.nVersion = 0x00000101;
        slot->header.pBuffer = buffer;
        slot->header.nAllocLen = sizeBytes;
        slot->header.pAppPrivate = appPrivate;
        slot->header.pInputPortPrivate = (portIndex == PORT_IN) ? slot : nullptr;
        slot->header.pOutputPortPrivate = (portIndex == PORT_OUT) ? slot : nullptr;
        slot->header.nInputPortIndex = (portIndex == PORT_IN) ? PORT_IN : OMX_ALL;
        slot->header.nOutputPortIndex = (portIndex == PORT_OUT) ? PORT_OUT : OMX_ALL;

        ps.slots.push_back(slot);
        *bufHdr = &slot->header;
        TryCompletePendingTransitionLocked(events);
    }
    DispatchEvents(events);
    return OMX_ErrorNone;
}

OMX_ERRORTYPE Sm8850V4l2Component::HandleFreeBuffer(OMX_U32 portIndex, OMX_BUFFERHEADERTYPE *buf)
{
    if (portIndex >= 2 || buf == nullptr) {
        return OMX_ErrorBadParameter;
    }
    std::vector<std::tuple<OMX_EVENTTYPE, OMX_U32, OMX_U32>> events;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto &ps = ports_[portIndex];
        auto it = std::find_if(ps.slots.begin(), ps.slots.end(),
            [buf](BufferSlot *s) { return &s->header == buf; });
        if (it == ps.slots.end()) {
            return OMX_ErrorBadParameter;
        }
        BufferSlot *slot = *it;
        ps.slots.erase(it);
        // Re-index remaining slots
        for (size_t i = 0; i < ps.slots.size(); ++i) {
            ps.slots[i]->v4l2Index = static_cast<uint32_t>(i);
        }
        FreeSlotResources(slot);
        delete slot;
        TryCompletePendingTransitionLocked(events);
    }
    DispatchEvents(events);
    return OMX_ErrorNone;
}

OMX_ERRORTYPE Sm8850V4l2Component::HandleEmptyThisBuffer(OMX_BUFFERHEADERTYPE *buf)
{
    if (buf == nullptr) {
        return OMX_ErrorBadParameter;
    }
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto *slot = reinterpret_cast<BufferSlot *>(buf->pInputPortPrivate);
        if (slot == nullptr) {
            return OMX_ErrorBadParameter;
        }
        slot->ownedByComp = true;
        pendingIn_.push_back(slot);
    }
    WakeWorker();
    return OMX_ErrorNone;
}

OMX_ERRORTYPE Sm8850V4l2Component::HandleFillThisBuffer(OMX_BUFFERHEADERTYPE *buf)
{
    if (buf == nullptr) {
        return OMX_ErrorBadParameter;
    }
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto *slot = reinterpret_cast<BufferSlot *>(buf->pOutputPortPrivate);
        if (slot == nullptr) {
            return OMX_ErrorBadParameter;
        }
        slot->ownedByComp = true;
        slot->header.nFilledLen = 0;
        slot->header.nFlags = 0;
        pendingOut_.push_back(slot);
    }
    WakeWorker();
    return OMX_ErrorNone;
}

void Sm8850V4l2Component::HandleSourceChangeLocked(
    std::vector<OMX_BUFFERHEADERTYPE *> &fbds,
    std::vector<std::tuple<OMX_EVENTTYPE, OMX_U32, OMX_U32>> &events)
{
    struct v4l2_event ev {};
    while (ioctl(v4l2Fd_, VIDIOC_DQEVENT, &ev) == 0) {
        if (ev.type != V4L2_EVENT_SOURCE_CHANGE) {
            continue;
        }
        struct v4l2_format capFmt {};
        capFmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        if (ioctl(v4l2Fd_, VIDIOC_G_FMT, &capFmt) < 0) {
            CLOGE("DRC G_FMT failed errno=%{public}d", errno);
            continue;
        }
        // SM8850 msm_vidc Iris4:
        // - 8-bit streams expose NV12 (NV21 silently stalls with 0 DPB).
        // - 10-bit streams (Main 10) expose only Q10C and P010 (0x30313050); forcing NV12
        //   causes Iris4 to truncate low 8 bits (green/blue corruption), so select P010 and
        //   downconvert MSB-aligned 10-bit -> 8-bit NV12/NV21 on output.
        bool hasNv12 = false;
        bool hasP010 = false;
        for (uint32_t fi = 0; fi < 32; ++fi) {
            struct v4l2_fmtdesc fdsc {};
            fdsc.index = fi;
            fdsc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            if (ioctl(v4l2Fd_, VIDIOC_ENUM_FMT, &fdsc) < 0) {
                break;
            }
            if (fdsc.pixelformat == V4L2_PIX_FMT_NV12) {
                hasNv12 = true;
            } else if (fdsc.pixelformat == 0x30313050U) {
                hasP010 = true;
            }
        }
        uint32_t wantPix = (!hasNv12 && hasP010) ? 0x30313050U : V4L2_PIX_FMT_NV12;
        decIsP010_ = (wantPix == 0x30313050U);
        if (capFmt.fmt.pix_mp.pixelformat != wantPix) {
            capFmt.fmt.pix_mp.pixelformat = wantPix;
            ioctl(v4l2Fd_, VIDIOC_S_FMT, &capFmt);
            ioctl(v4l2Fd_, VIDIOC_G_FMT, &capFmt);
        }

        uint32_t newV4l2W = capFmt.fmt.pix_mp.width;
        uint32_t newV4l2H = capFmt.fmt.pix_mp.height;
        uint32_t newBpl = capFmt.fmt.pix_mp.plane_fmt[0].bytesperline;
        uint32_t newSz = capFmt.fmt.pix_mp.plane_fmt[0].sizeimage;

        struct v4l2_control mc {};
        mc.id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE;
        int minBufs = 4;
        if (ioctl(v4l2Fd_, VIDIOC_G_CTRL, &mc) == 0 && mc.value > 0) {
            minBufs = mc.value;
        }

        struct v4l2_selection sel {};
        sel.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        sel.target = V4L2_SEL_TGT_COMPOSE;
        uint32_t cropW = ports_[PORT_OUT].def.format.video.nFrameWidth;
        uint32_t cropH = ports_[PORT_OUT].def.format.video.nFrameHeight;
        int32_t cropL = 0;
        int32_t cropT = 0;
        if (ioctl(v4l2Fd_, VIDIOC_G_SELECTION, &sel) == 0 && sel.r.width > 0 && sel.r.height > 0) {
            cropL = sel.r.left;
            cropT = sel.r.top;
            cropW = sel.r.width;
            cropH = sel.r.height;
        } else {
            // Try MPLANE type as fallback
            sel.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            if (ioctl(v4l2Fd_, VIDIOC_G_SELECTION, &sel) == 0 && sel.r.width > 0 && sel.r.height > 0) {
                cropL = sel.r.left;
                cropT = sel.r.top;
                cropW = sel.r.width;
                cropH = sel.r.height;
            } else {
                // Fall back to configured dimensions clipped to coded size
                if (cropW == 0 || cropW > newV4l2W) {
                    cropW = newV4l2W;
                }
                if (cropH == 0 || cropH > newV4l2H) {
                    cropH = newV4l2H;
                }
            }
        }

        uint32_t oldW = ports_[PORT_OUT].def.format.video.nFrameWidth;
        uint32_t oldH = ports_[PORT_OUT].def.format.video.nFrameHeight;
        uint32_t needBufs = std::min<uint32_t>(static_cast<uint32_t>(minBufs) + 2, MAX_V4L2_SLOTS);

        ports_[PORT_OUT].v4l2PixFmt = capFmt.fmt.pix_mp.pixelformat;
        ports_[PORT_OUT].v4l2Width = newV4l2W;
        ports_[PORT_OUT].v4l2Height = newV4l2H;
        ports_[PORT_OUT].v4l2Bpl = newBpl;
        ports_[PORT_OUT].v4l2SizeImage = newSz;
        ports_[PORT_OUT].def.nBufferCountMin = static_cast<uint32_t>(minBufs);
        ports_[PORT_OUT].def.nBufferCountActual = std::max<uint32_t>(ports_[PORT_OUT].def.nBufferCountActual, needBufs);
        ports_[PORT_OUT].def.format.video.nFrameWidth = cropW;
        ports_[PORT_OUT].def.format.video.nFrameHeight = cropH;
        UpdatePortGeometryLocked(ports_[PORT_OUT]);

        cropRect_.nLeft = cropL;
        cropRect_.nTop = cropT;
        cropRect_.nWidth = cropW;
        cropRect_.nHeight = cropH;

        drcSeen_ = true;
        bool needReconfig = ports_[PORT_OUT].streaming ||
                            cropW != oldW || cropH != oldH ||
                            ports_[PORT_OUT].slots.size() < static_cast<size_t>(minBufs);

        CLOGI("DRC: coded=%{public}ux%{public}u(bpl=%{public}u,sz=%{public}u) crop=%{public}ux%{public}u "
              "minBufs=%{public}d slots=%{public}zu reconfig=%{public}d",
              newV4l2W, newV4l2H, newBpl, newSz, cropW, cropH, minBufs,
              ports_[PORT_OUT].slots.size(), needReconfig ? 1 : 0);

        if (needReconfig) {
            StreamOffQueueLocked(ports_[PORT_OUT], V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
            std::vector<OMX_BUFFERHEADERTYPE *> unusedEbd;
            ReturnPendingBuffersLocked(PORT_OUT, unusedEbd, fbds);
            waitingPortReconfig_ = true;
            events.emplace_back(OMX_EventPortSettingsChanged, PORT_OUT, OMX_IndexParamPortDefinition);
        }
    }
}

void Sm8850V4l2Component::ProcessPendingQueuesLocked(
    std::vector<OMX_BUFFERHEADERTYPE *> &ebds,
    std::vector<OMX_BUFFERHEADERTYPE *> &fbds,
    std::vector<std::tuple<OMX_EVENTTYPE, OMX_U32, OMX_U32>> &events)
{
    if (state_ != OMX_StateExecuting || v4l2Fd_ < 0 || v4l2Faulted_) {
        return;
    }

    // 1. Submit pending OUTPUT (port 0) buffers to V4L2
    while (!pendingIn_.empty()) {
        BufferSlot *slot = pendingIn_.front();
        if (slot->inDriver) {
            break;
        }
        bool isEos = (slot->header.nFlags & OMX_BUFFERFLAG_EOS) != 0;
        if (isEos && slot->header.nFilledLen == 0) {
            pendingIn_.pop_front();
            slot->ownedByComp = false;
            ebds.push_back(&slot->header);
            if (!inputEosSent_) {
                inputEosSent_ = true;
                if (IsEncoder()) {
                    struct v4l2_encoder_cmd cmd {};
                    cmd.cmd = V4L2_ENC_CMD_STOP;
                    ioctl(v4l2Fd_, VIDIOC_ENCODER_CMD, &cmd);
                } else {
                    if (ports_[PORT_IN].streaming) {
                        struct v4l2_decoder_cmd cmd {};
                        cmd.cmd = V4L2_DEC_CMD_STOP;
                        ioctl(v4l2Fd_, VIDIOC_DECODER_CMD, &cmd);
                    }
                    if (!ports_[PORT_OUT].streaming && !gotAnyDecodedFrame_ && !pendingOut_.empty()) {
                        BufferSlot *os = pendingOut_.front();
                        pendingOut_.pop_front();
                        os->ownedByComp = false;
                        os->header.nFilledLen = 0;
                        os->header.nFlags = OMX_BUFFERFLAG_EOS;
                        fbds.push_back(&os->header);
                        if (!outputEosEmitted_) {
                            outputEosEmitted_ = true;
                            events.emplace_back(OMX_EventBufferFlag, PORT_OUT, OMX_BUFFERFLAG_EOS);
                        }
                    }
                }
            }
            continue;
        }

        if (!EnsureV4l2OutReadyLocked()) {
            break;
        }
        if (IsEncoder() && !EnsureV4l2CapReadyLocked()) {
            break;
        }

        uint32_t v4l2Len = std::max<uint32_t>(ports_[PORT_IN].v4l2SizeImage, 4096);
        int qFd = -1;
        uint32_t bytesUsed = 0;

        if (IsEncoder()) {
            BufferHandle *handle = ExtractBufferHandle(slot);
            uint32_t v4l2Bpl = ports_[PORT_IN].v4l2Bpl;
            uint32_t v4l2H = ports_[PORT_IN].v4l2Height;
            uint32_t encW = ports_[PORT_IN].def.format.video.nFrameWidth;
            uint32_t encH = ports_[PORT_IN].def.format.video.nFrameHeight;
            if (handle != nullptr && handle->fd >= 0) {
                bool directOk = (handle->format == PIXEL_FMT_NV12 || handle->format == PIXEL_FMT_NV21) &&
                                static_cast<uint32_t>(handle->size) >= v4l2Len &&
                                static_cast<uint32_t>(handle->stride) == v4l2Bpl &&
                                static_cast<uint32_t>(handle->height) == v4l2H;
                if (directOk) {
                    qFd = handle->fd;
                    bytesUsed = v4l2Len;
                    slot->usedDirectFd = true;
                } else {
                    if (!EnsureSlotBackingDmaLocked(slot, v4l2Len)) {
                        break;
                    }
                    SyncDmaBuf(handle->fd, true, true, false);
                    void *srcMap = mmap(nullptr, handle->size, PROT_READ, MAP_SHARED, handle->fd, 0);
                    if (srcMap != MAP_FAILED) {
                        SyncDmaBuf(slot->dmaFd, true, false, true);
                        auto *src = reinterpret_cast<const uint8_t *>(srcMap);
                        auto *dst = reinterpret_cast<uint8_t *>(slot->dmaMap);
                        uint32_t copyW = std::min<uint32_t>(encW, static_cast<uint32_t>(handle->width));
                        uint32_t copyH = std::min<uint32_t>(encH, static_cast<uint32_t>(handle->height));
                        if (handle->format == PIXEL_FMT_RGBA) {
                            ConvertRgbaToNv12(src, handle->stride, dst, v4l2Bpl, v4l2H, copyW, copyH);
                        } else if (handle->format == PIXEL_FMT_I420) {
                            ConvertI420ToNv12(src, handle->stride, handle->height, dst, v4l2Bpl, v4l2H, copyW, copyH);
                        } else {
                            CopySemiPlanar420(src, handle->stride, handle->height, dst, v4l2Bpl, v4l2H, copyW, copyH);
                        }
                        SyncDmaBuf(slot->dmaFd, false, false, true);
                        munmap(srcMap, handle->size);
                    }
                    SyncDmaBuf(handle->fd, false, true, false);
                    qFd = slot->dmaFd;
                    bytesUsed = v4l2Len;
                    slot->usedDirectFd = false;
                }
            } else if (slot->header.pBuffer != nullptr) {
                if (!EnsureSlotBackingDmaLocked(slot, v4l2Len)) {
                    break;
                }
                SyncDmaBuf(slot->dmaFd, true, false, true);
                uint32_t srcBpl = static_cast<uint32_t>(ports_[PORT_IN].def.format.video.nStride);
                uint32_t srcH = ports_[PORT_IN].def.format.video.nSliceHeight;
                CopySemiPlanar420(slot->header.pBuffer + slot->header.nOffset, srcBpl, srcH,
                                  reinterpret_cast<uint8_t *>(slot->dmaMap), v4l2Bpl, v4l2H, encW, encH);
                SyncDmaBuf(slot->dmaFd, false, false, true);
                qFd = slot->dmaFd;
                bytesUsed = v4l2Len;
            }
        } else {
            // Decoder compressed bitstream input
            uint32_t filled = slot->header.nFilledLen;
            uint32_t needLen = std::max<uint32_t>(v4l2Len, filled);
            if (slot->dmaFd >= 0 && slot->dmaSize >= needLen && slot->allocatedByComp) {
                SyncDmaBuf(slot->dmaFd, false, false, true);
                qFd = slot->dmaFd;
                bytesUsed = filled;
                v4l2Len = static_cast<uint32_t>(slot->dmaSize);
            } else {
                if (!EnsureSlotBackingDmaLocked(slot, needLen)) {
                    break;
                }
                if (slot->header.pBuffer != nullptr && filled > 0) {
                    SyncDmaBuf(slot->dmaFd, true, false, true);
                    std::memcpy(slot->dmaMap, slot->header.pBuffer + slot->header.nOffset, filled);
                    SyncDmaBuf(slot->dmaFd, false, false, true);
                }
                qFd = slot->dmaFd;
                bytesUsed = filled;
                v4l2Len = static_cast<uint32_t>(slot->dmaSize);
            }
        }

        if (qFd < 0) {
            pendingIn_.pop_front();
            slot->ownedByComp = false;
            ebds.push_back(&slot->header);
            continue;
        }

        struct v4l2_buffer b {};
        struct v4l2_plane pl {};
        b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        b.memory = V4L2_MEMORY_DMABUF;
        b.index = slot->v4l2Index;
        b.length = 1;
        b.m.planes = &pl;
        int64_t tsUs = slot->header.nTimeStamp;
        b.timestamp.tv_sec = tsUs / 1000000LL;
        b.timestamp.tv_usec = tsUs % 1000000LL;
        pl.m.fd = qFd;
        pl.length = v4l2Len;
        pl.bytesused = bytesUsed;
        pl.data_offset = (slot->allocatedByComp && !IsEncoder()) ? slot->header.nOffset : 0;

        if (ioctl(v4l2Fd_, VIDIOC_QBUF, &b) < 0) {
            CLOGE("OUTPUT QBUF idx=%{public}u fd=%{public}d len=%{public}u used=%{public}u failed errno=%{public}d",
                  slot->v4l2Index, qFd, v4l2Len, bytesUsed, errno);
            break;
        }
        pendingIn_.pop_front();
        slot->inDriver = true;
        slot->activeV4l2Fd = qFd;

        if (isEos && !inputEosSent_) {
            inputEosSent_ = true;
            if (IsEncoder()) {
                struct v4l2_encoder_cmd cmd {};
                cmd.cmd = V4L2_ENC_CMD_STOP;
                ioctl(v4l2Fd_, VIDIOC_ENCODER_CMD, &cmd);
            } else {
                struct v4l2_decoder_cmd cmd {};
                cmd.cmd = V4L2_DEC_CMD_STOP;
                ioctl(v4l2Fd_, VIDIOC_DECODER_CMD, &cmd);
            }
        }
    }

    // 2. Submit pending CAPTURE (port 1) buffers to V4L2
    // For decoder: wait until DRC completes (and not paused for port reconfig) before starting CAPTURE!
    bool canQueueCap = IsEncoder() ? ports_[PORT_OUT].enabled
                                   : (ports_[PORT_OUT].enabled && drcSeen_ && !waitingPortReconfig_);
    if (!canQueueCap) {
        return;
    }

    while (!pendingOut_.empty()) {
        BufferSlot *slot = pendingOut_.front();
        if (slot->inDriver) {
            break;
        }
        if (!EnsureV4l2CapReadyLocked()) {
            break;
        }

        uint32_t v4l2Len = std::max<uint32_t>(ports_[PORT_OUT].v4l2SizeImage, 4096);
        int qFd = -1;
        slot->usedDirectFd = false;

        if (IsEncoder()) {
            if (!EnsureSlotBackingDmaLocked(slot, v4l2Len)) {
                break;
            }
            if (slot->allocatedByComp) {
                slot->header.pBuffer = reinterpret_cast<OMX_U8 *>(slot->dmaMap);
                slot->header.nAllocLen = static_cast<OMX_U32>(slot->dmaSize);
            }
            qFd = slot->dmaFd;
            v4l2Len = static_cast<uint32_t>(slot->dmaSize);
        } else {
            BufferHandle *handle = ExtractBufferHandle(slot);
            uint32_t v4l2Bpl = ports_[PORT_OUT].v4l2Bpl;
            uint32_t v4l2H = ports_[PORT_OUT].v4l2Height;
            bool needSwCopy = decIsP010_ || (ports_[PORT_OUT].codecColorFormat == PIXEL_FMT_NV21);
            if (!needSwCopy && handle != nullptr && handle->fd >= 0 &&
                static_cast<uint32_t>(handle->size) >= v4l2Len &&
                static_cast<uint32_t>(handle->stride) == v4l2Bpl &&
                static_cast<uint32_t>(handle->height) == v4l2H) {
                qFd = handle->fd;
                slot->usedDirectFd = true;
                v4l2Len = static_cast<uint32_t>(handle->size);
            } else {
                if (!EnsureSlotBackingDmaLocked(slot, v4l2Len)) {
                    break;
                }
                qFd = slot->dmaFd;
                v4l2Len = static_cast<uint32_t>(slot->dmaSize);
            }
        }

        struct v4l2_buffer b {};
        struct v4l2_plane pl {};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        b.memory = V4L2_MEMORY_DMABUF;
        b.index = slot->v4l2Index;
        b.length = 1;
        b.m.planes = &pl;
        pl.m.fd = qFd;
        pl.length = v4l2Len;
        pl.bytesused = 0;

        if (ioctl(v4l2Fd_, VIDIOC_QBUF, &b) < 0) {
            CLOGE("CAPTURE QBUF idx=%{public}u fd=%{public}d len=%{public}u failed errno=%{public}d",
                  slot->v4l2Index, qFd, v4l2Len, errno);
            break;
        }
        pendingOut_.pop_front();
        slot->inDriver = true;
        slot->activeV4l2Fd = qFd;
    }
}

void Sm8850V4l2Component::DrainOutputDqbufLocked(std::vector<OMX_BUFFERHEADERTYPE *> &ebds)
{
    if (!ports_[PORT_IN].streaming) {
        return;
    }
    while (true) {
        struct v4l2_buffer b {};
        struct v4l2_plane pl {};
        b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        b.memory = V4L2_MEMORY_DMABUF;
        b.length = 1;
        b.m.planes = &pl;
        if (ioctl(v4l2Fd_, VIDIOC_DQBUF, &b) < 0) {
            break;
        }
        if (b.index < ports_[PORT_IN].slots.size()) {
            BufferSlot *slot = ports_[PORT_IN].slots[b.index];
            slot->inDriver = false;
            if (slot->ownedByComp) {
                slot->ownedByComp = false;
                slot->header.nFilledLen = 0;
                ebds.push_back(&slot->header);
            }
        }
    }
}

void Sm8850V4l2Component::DrainCaptureDqbufLocked(
    std::vector<OMX_BUFFERHEADERTYPE *> &fbds,
    std::vector<std::tuple<OMX_EVENTTYPE, OMX_U32, OMX_U32>> &events)
{
    if (!ports_[PORT_OUT].streaming) {
        return;
    }
    while (true) {
        struct v4l2_buffer b {};
        struct v4l2_plane pl {};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        b.memory = V4L2_MEMORY_DMABUF;
        b.length = 1;
        b.m.planes = &pl;
        if (ioctl(v4l2Fd_, VIDIOC_DQBUF, &b) < 0) {
            break;
        }
        if (b.index >= ports_[PORT_OUT].slots.size()) {
            continue;
        }
        BufferSlot *slot = ports_[PORT_OUT].slots[b.index];
        slot->inDriver = false;

        bool isLast = (b.flags & V4L2_BUF_FLAG_LAST) != 0;
        uint32_t bytes = pl.bytesused;
        uint32_t dataOff = pl.data_offset;
        if (bytes >= dataOff) {
            bytes -= dataOff;
        }

        // Qualcomm msm_vidc encoder can return empty 0-byte buffers before first encoded frame; re-queue them
        if (bytes == 0 && !isLast) {
            if (slot->ownedByComp) {
                pendingOut_.push_back(slot);
            }
            continue;
        }

        if (!slot->ownedByComp) {
            continue;
        }

        slot->ownedByComp = false;
        slot->header.nTimeStamp = static_cast<OMX_TICKS>(b.timestamp.tv_sec) * 1000000LL + b.timestamp.tv_usec;
        slot->header.nOffset = 0;
        slot->header.nFlags = 0;
        if (b.flags & V4L2_BUF_FLAG_KEYFRAME) {
            slot->header.nFlags |= OMX_BUFFERFLAG_SYNCFRAME;
        }
        if (isLast) {
            slot->header.nFlags |= OMX_BUFFERFLAG_EOS;
        }

        if (bytes > 0) {
            gotAnyDecodedFrame_ = true;
            if (IsEncoder()) {
                SyncDmaBuf(slot->dmaFd, true, true, false);
                if (slot->allocatedByComp) {
                    slot->header.nOffset = dataOff;
                    slot->header.nFilledLen = std::min<uint32_t>(bytes, slot->header.nAllocLen - dataOff);
                } else if (slot->header.pBuffer != nullptr) {
                    uint32_t copyLen = std::min<uint32_t>(bytes, slot->header.nAllocLen);
                    std::memcpy(slot->header.pBuffer,
                                reinterpret_cast<uint8_t *>(slot->dmaMap) + dataOff, copyLen);
                    slot->header.nFilledLen = copyLen;
                }
                SyncDmaBuf(slot->dmaFd, false, true, false);
            } else {
                BufferHandle *handle = ExtractBufferHandle(slot);
                if (handle != nullptr && handle->fd >= 0) {
                    if (slot->usedDirectFd) {
                        slot->header.nFilledLen = static_cast<OMX_U32>(handle->size);
                    } else {
                        SyncDmaBuf(slot->dmaFd, true, true, false);
                        SyncDmaBuf(handle->fd, true, false, true);
                        void *dstMap = mmap(nullptr, handle->size, PROT_READ | PROT_WRITE, MAP_SHARED, handle->fd, 0);
                        if (dstMap != MAP_FAILED) {
                            uint32_t copyW = std::min<uint32_t>(cropRect_.nWidth, static_cast<uint32_t>(handle->width));
                            uint32_t copyH = std::min<uint32_t>(cropRect_.nHeight, static_cast<uint32_t>(handle->height));
                            bool swapUv = (ports_[PORT_OUT].codecColorFormat == PIXEL_FMT_NV21);
                            if (decIsP010_) {
                                CopyP010ToSemiPlanar8(
                                    reinterpret_cast<const uint8_t *>(slot->dmaMap) + dataOff,
                                    ports_[PORT_OUT].v4l2Bpl, ports_[PORT_OUT].v4l2Height,
                                    reinterpret_cast<uint8_t *>(dstMap),
                                    static_cast<uint32_t>(handle->stride), static_cast<uint32_t>(handle->height),
                                    copyW, copyH, swapUv);
                            } else {
                                auto copyFn = swapUv ? CopySemiPlanar420SwapUV : CopySemiPlanar420;
                                copyFn(
                                    reinterpret_cast<const uint8_t *>(slot->dmaMap) + dataOff,
                                    ports_[PORT_OUT].v4l2Bpl, ports_[PORT_OUT].v4l2Height,
                                    reinterpret_cast<uint8_t *>(dstMap),
                                    static_cast<uint32_t>(handle->stride), static_cast<uint32_t>(handle->height),
                                    copyW, copyH);
                            }
                            munmap(dstMap, handle->size);
                        }
                        SyncDmaBuf(handle->fd, false, false, true);
                        SyncDmaBuf(slot->dmaFd, false, true, false);
                        slot->header.nFilledLen = static_cast<OMX_U32>(handle->size);
                    }
                } else if (slot->header.pBuffer != nullptr) {
                    SyncDmaBuf(slot->dmaFd, true, true, false);
                    uint32_t dstBpl = static_cast<uint32_t>(ports_[PORT_OUT].def.format.video.nStride);
                    uint32_t dstH = ports_[PORT_OUT].def.format.video.nSliceHeight;
                    bool swapUv = (ports_[PORT_OUT].codecColorFormat == PIXEL_FMT_NV21);
                    if (decIsP010_) {
                        CopyP010ToSemiPlanar8(
                            reinterpret_cast<const uint8_t *>(slot->dmaMap) + dataOff,
                            ports_[PORT_OUT].v4l2Bpl, ports_[PORT_OUT].v4l2Height,
                            slot->header.pBuffer, dstBpl, dstH,
                            cropRect_.nWidth, cropRect_.nHeight, swapUv);
                    } else {
                        auto copyFn = swapUv ? CopySemiPlanar420SwapUV : CopySemiPlanar420;
                        copyFn(
                            reinterpret_cast<const uint8_t *>(slot->dmaMap) + dataOff,
                            ports_[PORT_OUT].v4l2Bpl, ports_[PORT_OUT].v4l2Height,
                            slot->header.pBuffer, dstBpl, dstH,
                            cropRect_.nWidth, cropRect_.nHeight);
                    }
                    SyncDmaBuf(slot->dmaFd, false, true, false);
                    slot->header.nFilledLen = std::min<uint32_t>(dstBpl * dstH * 3 / 2, slot->header.nAllocLen);
                }
            }
        } else {
            slot->header.nFilledLen = 0;
        }

        fbds.push_back(&slot->header);
        if (isLast && !outputEosEmitted_) {
            outputEosEmitted_ = true;
            events.emplace_back(OMX_EventBufferFlag, PORT_OUT, OMX_BUFFERFLAG_EOS);
            break;
        }
    }
}

void Sm8850V4l2Component::WorkerLoop()
{
    CLOGI("WorkerLoop started");
    while (!workerStop_.load()) {
        int fd = -1;
        bool faulted = false;
        short v4l2Events = POLLPRI;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            fd = v4l2Fd_;
            faulted = v4l2Faulted_;
            if (state_ == OMX_StateExecuting) {
                if (ports_[PORT_OUT].streaming) {
                    v4l2Events |= POLLIN;
                }
                if (ports_[PORT_IN].streaming) {
                    v4l2Events |= POLLOUT;
                }
            }
        }

        struct pollfd pfds[2] {};
        pfds[0].fd = wakeFd_;
        pfds[0].events = POLLIN;
        int nfds = 1;
        if (fd >= 0 && !faulted && v4l2Events != 0) {
            pfds[1].fd = fd;
            pfds[1].events = v4l2Events;
            nfds = 2;
        }

        int rc = poll(pfds, nfds, 100);
        if (rc < 0 && errno == EINTR) {
            continue;
        }

        if (pfds[0].revents & POLLIN) {
            uint64_t val = 0;
            while (read(wakeFd_, &val, sizeof(val)) > 0) {
            }
        }
        if (workerStop_.load()) {
            break;
        }

        std::vector<OMX_BUFFERHEADERTYPE *> ebds;
        std::vector<OMX_BUFFERHEADERTYPE *> fbds;
        std::vector<std::tuple<OMX_EVENTTYPE, OMX_U32, OMX_U32>> events;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (state_ == OMX_StateExecuting && v4l2Fd_ >= 0 && !v4l2Faulted_) {
                if (nfds == 2 && (pfds[1].revents & (POLLERR | POLLHUP | POLLNVAL))) {
                    v4l2Faulted_ = true;
                    CLOGE("V4L2 poll fault revents=0x%{public}x on fd=%{public}d, disarming poll",
                          static_cast<unsigned>(pfds[1].revents), v4l2Fd_);
                    ReturnPendingBuffersLocked(PORT_IN, ebds, fbds);
                    ReturnPendingBuffersLocked(PORT_OUT, ebds, fbds);
                    events.emplace_back(OMX_EventError, OMX_ErrorHardware, 0);
                } else {
                    if (nfds == 2 && (pfds[1].revents & POLLPRI)) {
                        HandleSourceChangeLocked(fbds, events);
                    }
                    if (nfds == 2 && (pfds[1].revents & POLLOUT)) {
                        DrainOutputDqbufLocked(ebds);
                    }
                    if (nfds == 2 && (pfds[1].revents & POLLIN)) {
                        DrainCaptureDqbufLocked(fbds, events);
                    }
                    ProcessPendingQueuesLocked(ebds, fbds, events);
                }
            }
        }
        DispatchBufferCallbacks(ebds, fbds);
        DispatchEvents(events);
    }
    CLOGI("WorkerLoop exited");
}

// Static OMX_COMPONENTTYPE trampolines
static Sm8850V4l2Component *FromHandle(OMX_HANDLETYPE h)
{
    if (h == nullptr) {
        return nullptr;
    }
    auto *comp = reinterpret_cast<OMX_COMPONENTTYPE *>(h);
    return reinterpret_cast<Sm8850V4l2Component *>(comp->pComponentPrivate);
}

OMX_ERRORTYPE Sm8850V4l2Component::GetComponentVersion(OMX_HANDLETYPE h, OMX_STRING name,
    OMX_VERSIONTYPE *compVer, OMX_VERSIONTYPE *specVer, OMX_UUIDTYPE *uuid)
{
    auto *self = FromHandle(h);
    if (self == nullptr) {
        return OMX_ErrorInvalidComponent;
    }
    if (name != nullptr) {
        std::strncpy(name, self->GetName().c_str(), 31);
        name[31] = '\0';
    }
    if (compVer != nullptr) {
        compVer->nVersion = 0x00000101;
    }
    if (specVer != nullptr) {
        specVer->nVersion = 0x00000101;
    }
    if (uuid != nullptr) {
        std::memset(uuid, 0, sizeof(OMX_UUIDTYPE));
    }
    return OMX_ErrorNone;
}

OMX_ERRORTYPE Sm8850V4l2Component::SendCommand(OMX_HANDLETYPE h, OMX_COMMANDTYPE cmd,
    OMX_U32 param1, OMX_PTR cmdData)
{
    (void)cmdData;
    auto *self = FromHandle(h);
    return self ? self->HandleSendCommand(cmd, param1) : OMX_ErrorInvalidComponent;
}

OMX_ERRORTYPE Sm8850V4l2Component::GetParameter(OMX_HANDLETYPE h, OMX_INDEXTYPE idx, OMX_PTR param)
{
    auto *self = FromHandle(h);
    return self ? self->HandleGetParameter(idx, param) : OMX_ErrorInvalidComponent;
}

OMX_ERRORTYPE Sm8850V4l2Component::SetParameter(OMX_HANDLETYPE h, OMX_INDEXTYPE idx, OMX_PTR param)
{
    auto *self = FromHandle(h);
    return self ? self->HandleSetParameter(idx, param) : OMX_ErrorInvalidComponent;
}

OMX_ERRORTYPE Sm8850V4l2Component::GetConfig(OMX_HANDLETYPE h, OMX_INDEXTYPE idx, OMX_PTR cfg)
{
    auto *self = FromHandle(h);
    return self ? self->HandleGetConfig(idx, cfg) : OMX_ErrorInvalidComponent;
}

OMX_ERRORTYPE Sm8850V4l2Component::SetConfig(OMX_HANDLETYPE h, OMX_INDEXTYPE idx, OMX_PTR cfg)
{
    auto *self = FromHandle(h);
    return self ? self->HandleSetConfig(idx, cfg) : OMX_ErrorInvalidComponent;
}

OMX_ERRORTYPE Sm8850V4l2Component::GetExtensionIndex(OMX_HANDLETYPE h, OMX_STRING paramName, OMX_INDEXTYPE *idx)
{
    (void)h;
    if (paramName == nullptr || idx == nullptr) {
        return OMX_ErrorBadParameter;
    }
    if (std::strcmp(paramName, "OMX.OHOS.index.param.supportBufferType") == 0) {
        *idx = static_cast<OMX_INDEXTYPE>(OMX_IndexParamSupportBufferType);
        return OMX_ErrorNone;
    }
    if (std::strcmp(paramName, "OMX.OHOS.index.param.useBufferType") == 0) {
        *idx = static_cast<OMX_INDEXTYPE>(OMX_IndexParamUseBufferType);
        return OMX_ErrorNone;
    }
    if (std::strcmp(paramName, "OMX.OHOS.index.param.getBufferHandleUsage") == 0) {
        *idx = static_cast<OMX_INDEXTYPE>(OMX_IndexParamGetBufferHandleUsage);
        return OMX_ErrorNone;
    }
    if (std::strcmp(paramName, "OMX.OHOS.index.param.codecVideoPortFormat") == 0) {
        *idx = static_cast<OMX_INDEXTYPE>(OMX_IndexCodecVideoPortFormat);
        return OMX_ErrorNone;
    }
    return OMX_ErrorUnsupportedIndex;
}

OMX_ERRORTYPE Sm8850V4l2Component::GetState(OMX_HANDLETYPE h, OMX_STATETYPE *state)
{
    auto *self = FromHandle(h);
    if (self == nullptr || state == nullptr) {
        return OMX_ErrorBadParameter;
    }
    std::lock_guard<std::mutex> lk(self->mutex_);
    *state = self->state_;
    return OMX_ErrorNone;
}

OMX_ERRORTYPE Sm8850V4l2Component::ComponentTunnelRequest(OMX_HANDLETYPE h, OMX_U32 port,
    OMX_HANDLETYPE tunComp, OMX_U32 tunPort, OMX_TUNNELSETUPTYPE *setup)
{
    (void)h; (void)port; (void)tunComp; (void)tunPort; (void)setup;
    return OMX_ErrorNotImplemented;
}

OMX_ERRORTYPE Sm8850V4l2Component::UseBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE **bufHdr,
    OMX_U32 portIndex, OMX_PTR appPrivate, OMX_U32 sizeBytes, OMX_U8 *buffer)
{
    auto *self = FromHandle(h);
    return self ? self->HandleUseBuffer(bufHdr, portIndex, appPrivate, sizeBytes, buffer)
                : OMX_ErrorInvalidComponent;
}

OMX_ERRORTYPE Sm8850V4l2Component::AllocateBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE **bufHdr,
    OMX_U32 portIndex, OMX_PTR appPrivate, OMX_U32 sizeBytes)
{
    auto *self = FromHandle(h);
    return self ? self->HandleAllocateBuffer(bufHdr, portIndex, appPrivate, sizeBytes)
                : OMX_ErrorInvalidComponent;
}

OMX_ERRORTYPE Sm8850V4l2Component::FreeBuffer(OMX_HANDLETYPE h, OMX_U32 portIndex, OMX_BUFFERHEADERTYPE *buf)
{
    auto *self = FromHandle(h);
    return self ? self->HandleFreeBuffer(portIndex, buf) : OMX_ErrorInvalidComponent;
}

OMX_ERRORTYPE Sm8850V4l2Component::EmptyThisBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *buf)
{
    auto *self = FromHandle(h);
    return self ? self->HandleEmptyThisBuffer(buf) : OMX_ErrorInvalidComponent;
}

OMX_ERRORTYPE Sm8850V4l2Component::FillThisBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *buf)
{
    auto *self = FromHandle(h);
    return self ? self->HandleFillThisBuffer(buf) : OMX_ErrorInvalidComponent;
}

OMX_ERRORTYPE Sm8850V4l2Component::SetCallbacks(OMX_HANDLETYPE h, OMX_CALLBACKTYPE *cbs, OMX_PTR appData)
{
    auto *self = FromHandle(h);
    if (self == nullptr || cbs == nullptr) {
        return OMX_ErrorBadParameter;
    }
    std::lock_guard<std::mutex> lk(self->mutex_);
    self->callbacks_ = *cbs;
    self->appData_ = appData;
    return OMX_ErrorNone;
}

OMX_ERRORTYPE Sm8850V4l2Component::ComponentDeInit(OMX_HANDLETYPE h)
{
    auto *self = FromHandle(h);
    if (self == nullptr) {
        return OMX_ErrorInvalidComponent;
    }
    delete self;
    return OMX_ErrorNone;
}

OMX_ERRORTYPE Sm8850V4l2Component::UseEGLImage(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE **bufHdr,
    OMX_U32 portIndex, OMX_PTR appPrivate, void *eglImage)
{
    (void)h; (void)bufHdr; (void)portIndex; (void)appPrivate; (void)eglImage;
    return OMX_ErrorNotImplemented;
}

OMX_ERRORTYPE Sm8850V4l2Component::ComponentRoleEnum(OMX_HANDLETYPE h, OMX_U8 *role, OMX_U32 index)
{
    auto *self = FromHandle(h);
    if (self == nullptr || role == nullptr) {
        return OMX_ErrorBadParameter;
    }
    if (index > 0) {
        return OMX_ErrorNoMore;
    }
    const char *r = self->IsEncoder()
        ? (self->IsHevc() ? "video_encoder.hevc" : "video_encoder.avc")
        : (self->IsHevc() ? "video_decoder.hevc" : "video_decoder.avc");
    std::strncpy(reinterpret_cast<char *>(role), r, OMX_MAX_STRINGNAME_SIZE - 1);
    return OMX_ErrorNone;
}

} // namespace OHOS::SM8850::Codec
