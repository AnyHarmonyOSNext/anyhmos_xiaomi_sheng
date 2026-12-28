#include "hdf_device_class.h"
#include "hdf_remote_service.h"
#include "hdi_base.h"
#include "iservmgr_hdi.h"
#include "message_parcel.h"
#include "object_collector.h"
#include "ssc_backend.h"

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <string>
#include <time.h>
#include <unistd.h>
#include <vector>

using namespace OHOS;

namespace OHOS {
namespace HDI {
namespace Motion {
namespace V1_0 {

struct HdfMotionEvent {
    int32_t motion = 0;
    int32_t result = 0;
    int32_t status = 0;
    int32_t datalen = 0;
    std::vector<uint8_t> data;
};

class IMotionCallback : public OHOS::HDI::HdiBase {
public:
    virtual ~IMotionCallback() = default;
    virtual int32_t OnDataEvent(const HdfMotionEvent &event) = 0;
};

class IMotionInterface : public OHOS::HDI::HdiBase {
public:
    virtual ~IMotionInterface() = default;
    virtual int32_t EnableMotion(int32_t motionType) = 0;
    virtual int32_t DisableMotion(int32_t motionType) = 0;
    virtual int32_t Register(const sptr<IMotionCallback> &callbackObj) = 0;
    virtual int32_t Unregister(const sptr<IMotionCallback> &callbackObj) = 0;
    virtual int32_t GetVersion(uint32_t &majorVer, uint32_t &minorVer)
    {
        majorVer = 1;
        minorVer = 0;
        return HDF_SUCCESS;
    }
    virtual bool IsProxy()
    {
        return false;
    }
    virtual const std::u16string GetDesc()
    {
        return u"ohos.hdi.motion.v1_0.IMotionInterface";
    }
};

} // namespace V1_0

namespace V1_1 {

class IMotionInterface : public OHOS::HDI::Motion::V1_0::IMotionInterface {
public:
    DECLARE_HDI_DESCRIPTOR(u"ohos.hdi.motion.v1_1.IMotionInterface");
    virtual ~IMotionInterface() = default;
    virtual int32_t SetMotionConfig(int32_t motionType, const std::vector<uint8_t> &data) = 0;

    int32_t GetVersion(uint32_t &majorVer, uint32_t &minorVer) override
    {
        majorVer = 1;
        minorVer = 1;
        return HDF_SUCCESS;
    }
    bool IsProxy() override
    {
        return false;
    }
    const std::u16string GetDesc() override
    {
        return metaDescriptor_;
    }
};

} // namespace V1_1
} // namespace Motion
} // namespace HDI
} // namespace OHOS

namespace {
constexpr char SERVICE_NAME[] = "motion_interface_service";
constexpr char INTERFACE_DESC_UTF8[] = "ohos.hdi.motion.v1_1.IMotionInterface";
constexpr char16_t INTERFACE_DESC_U16[] = u"ohos.hdi.motion.v1_1.IMotionInterface";
constexpr int32_t HDF_MOTION_TYPE_ROTATION = 4;

using OHOS::HDI::Motion::V1_0::HdfMotionEvent;
using OHOS::HDI::Motion::V1_0::IMotionCallback;
using OHOS::HDI::Motion::V1_1::IMotionInterface;

volatile sig_atomic_t g_stopping = 0;
sem_t g_stopWake;

void StopSignal(int)
{
    int saved = errno;
    g_stopping = 1;
    sem_post(&g_stopWake);
    errno = saved;
}

int64_t NowMs()
{
    timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

struct RegistryApi {
    HdfRemoteService *(*getRemote)(int32_t) = nullptr;
    bool (*setDesc)(HdfRemoteService *, const char *) = nullptr;
    bool (*writeToken)(HdfRemoteService *, HdfSBuf *) = nullptr;
    HdfSBuf *(*obtain)(HdfSbufType) = nullptr;
    void (*recycle)(HdfSBuf *) = nullptr;
    bool (*writeString)(HdfSBuf *, const char *) = nullptr;
    bool (*writeU16)(HdfSBuf *, uint16_t) = nullptr;
    bool (*writeU32)(HdfSBuf *, uint32_t) = nullptr;
    int32_t (*toParcel)(HdfSBuf *, MessageParcel **) = nullptr;

    bool Load(void *driver)
    {
#define LOAD_MEMBER(member, symbol) \
        *reinterpret_cast<void **>(&(member)) = dlsym(driver, symbol); \
        if ((member) == nullptr) return false
        LOAD_MEMBER(getRemote, "HdfRemoteServiceGet");
        LOAD_MEMBER(setDesc, "HdfRemoteServiceSetInterfaceDesc");
        LOAD_MEMBER(writeToken, "HdfRemoteServiceWriteInterfaceToken");
        LOAD_MEMBER(obtain, "HdfSbufTypedObtain");
        LOAD_MEMBER(recycle, "HdfSbufRecycle");
        LOAD_MEMBER(writeString, "HdfSbufWriteString");
        LOAD_MEMBER(writeU16, "HdfSbufWriteUint16");
        LOAD_MEMBER(writeU32, "HdfSbufWriteUint32");
        LOAD_MEMBER(toParcel, "SbufToParcel");
#undef LOAD_MEMBER
        return true;
    }

    int32_t Publish(HdfRemoteService *registry, const sptr<IRemoteObject> &stub)
    {
        HdfSBuf *data = obtain(SBUF_IPC);
        HdfSBuf *reply = obtain(SBUF_IPC);
        MessageParcel *parcel = nullptr;
        bool valid = data != nullptr && reply != nullptr && writeToken(registry, data) &&
            writeString(data, SERVICE_NAME) && writeU16(data, DEVICE_CLASS_SENSOR) &&
            writeU32(data, 0) && toParcel(data, &parcel) == 0 && parcel != nullptr &&
            parcel->WriteRemoteObject(stub) && writeString(data, "") &&
            writeString(data, INTERFACE_DESC_UTF8);
        int32_t result = valid ? registry->dispatcher->Dispatch(registry, 1, data, reply) : HDF_FAILURE;
        if (data != nullptr) recycle(data);
        if (reply != nullptr) recycle(reply);
        return result;
    }

    int32_t Unpublish(HdfRemoteService *registry)
    {
        HdfSBuf *data = obtain(SBUF_IPC);
        HdfSBuf *reply = obtain(SBUF_IPC);
        bool valid = data != nullptr && reply != nullptr && writeToken(registry, data) &&
            writeString(data, SERVICE_NAME);
        int32_t result = valid ? registry->dispatcher->Dispatch(registry, 8, data, reply) : HDF_FAILURE;
        if (data != nullptr) recycle(data);
        if (reply != nullptr) recycle(reply);
        return result;
    }
};

class MotionServiceImpl : public IMotionInterface {
public:
    MotionServiceImpl()
    {
        SscBackendCreate(SSC_ACCEL, &backend_);
    }

    ~MotionServiceImpl() override
    {
        Shutdown();
        if (backend_ != nullptr) {
            SscBackendDestroy(backend_);
            backend_ = nullptr;
        }
    }

    void Shutdown()
    {
        StopRotation();
        std::lock_guard<std::mutex> cbLock(cbMutex_);
        callbacks_.clear();
    }

    int32_t EnableMotion(int32_t motionType) override
    {
        std::printf("MOTION_HDI_ENABLE type=%d\n", motionType);
        if (motionType == HDF_MOTION_TYPE_ROTATION) {
            return StartRotation();
        }
        return HDF_SUCCESS;
    }

    int32_t DisableMotion(int32_t motionType) override
    {
        std::printf("MOTION_HDI_DISABLE type=%d\n", motionType);
        if (motionType == HDF_MOTION_TYPE_ROTATION) {
            StopRotation();
        }
        return HDF_SUCCESS;
    }

    int32_t Register(const sptr<IMotionCallback> &callbackObj) override
    {
        if (callbackObj == nullptr) return HDF_ERR_INVALID_PARAM;
        {
            std::lock_guard<std::mutex> lock(cbMutex_);
            bool found = false;
            for (const auto &existing : callbacks_) {
                if (existing == callbackObj) { found = true; break; }
            }
            if (!found) callbacks_.push_back(callbackObj);
            std::printf("MOTION_HDI_REGISTER count=%zu\n", callbacks_.size());
        }
        int32_t cur = lastEmitted_.load();
        if (cur >= 0) {
            EmitRotationTo(callbackObj, cur);
        }
        return HDF_SUCCESS;
    }

    int32_t Unregister(const sptr<IMotionCallback> &callbackObj) override
    {
        if (callbackObj == nullptr) return HDF_ERR_INVALID_PARAM;
        std::lock_guard<std::mutex> lock(cbMutex_);
        for (auto it = callbacks_.begin(); it != callbacks_.end(); ) {
            if (*it == callbackObj) it = callbacks_.erase(it);
            else ++it;
        }
        std::printf("MOTION_HDI_UNREGISTER count=%zu\n", callbacks_.size());
        return HDF_SUCCESS;
    }

    int32_t GetVersion(uint32_t &majorVer, uint32_t &minorVer) override
    {
        majorVer = 1;
        minorVer = 1;
        return HDF_SUCCESS;
    }

    bool IsProxy() override
    {
        return false;
    }

    const std::u16string GetDesc() override
    {
        return INTERFACE_DESC_U16;
    }

    int32_t SetMotionConfig(int32_t motionType, const std::vector<uint8_t> &data) override
    {
        (void)motionType;
        (void)data;
        return HDF_SUCCESS;
    }

private:
    static int32_t ComputeRotationStatus(float ax, float ay, float az, int32_t prev)
    {
        float planar = std::hypotf(ax, ay);
        if (std::fabs(az) > 8.5f || planar < 3.5f) {
            return -1; // Flat / uncertain
        }
        // Standard Android/QSH portrait-natural axes on SM8550:
        //   +Y up -> 0 deg (status 0)
        //   +X up -> 270 deg (status 1, normal tablet landscape)
        //   -Y up -> 180 deg (status 2)
        //   -X up -> 90 deg (status 3)
        float absX = std::fabs(ax);
        float absY = std::fabs(ay);
        float ratio = (prev >= 0) ? 1.35f : 1.0f;
        if (absX > absY * ratio) {
            return (ax > 0.0f) ? 1 : 3;
        }
        if (absY > absX * ratio) {
            return (ay > 0.0f) ? 0 : 2;
        }
        return -1;
    }

    static void OnAccelSample(const SscRawSample *sample, void *context)
    {
        auto *self = static_cast<MotionServiceImpl *>(context);
        if (sample == nullptr || self == nullptr) return;
        float ax = sample->values[0];
        float ay = sample->values[1];
        float az = sample->values[2];
        int32_t prev = self->lastEmitted_.load();
        int32_t cur = ComputeRotationStatus(ax, ay, az, prev);
        if (cur < 0) return;

        int64_t now = NowMs();
        if (cur == prev) {
            self->pendingStatus_ = -1;
            return;
        }
        if (cur != self->pendingStatus_) {
            self->pendingStatus_ = cur;
            self->pendingSinceMs_ = now;
            if (prev >= 0) return; // Wait ~180ms debounce for switches
        }
        if (prev >= 0 && (now - self->pendingSinceMs_) < 180) {
            return;
        }
        self->lastEmitted_.store(cur);
        self->pendingStatus_ = -1;
        std::printf("MOTION_ROT raw=(%.2f,%.2f,%.2f) status=%d\n", ax, ay, az, cur);
        self->EmitRotation(cur);
    }

    static void OnAccelError(const SscBackendError *error, void *context)
    {
        (void)context;
        if (error != nullptr) {
            std::printf("MOTION_SSC_ERR rc=%d stage=%u errno=%d\n",
                        error->result, error->stage, error->system_errno);
        }
    }

    void EmitRotationTo(const sptr<IMotionCallback> &cb, int32_t status)
    {
        if (cb == nullptr) return;
        HdfMotionEvent ev;
        ev.motion = HDF_MOTION_TYPE_ROTATION;
        ev.result = 0;
        ev.status = status;
        ev.datalen = 0;
        int32_t rc = cb->OnDataEvent(ev);
        std::printf("MOTION_HDI_SEND status=%d rc=%d\n", status, rc);
    }

    void EmitRotation(int32_t status)
    {
        std::vector<sptr<IMotionCallback>> targets;
        {
            std::lock_guard<std::mutex> lock(cbMutex_);
            targets = callbacks_;
        }
        for (const auto &cb : targets) {
            EmitRotationTo(cb, status);
        }
    }

    bool TryStartBackendLocked()
    {
        if (backend_ == nullptr) return false;
        if (running_) return true;
        SscSensorInfo info{};
        int rc = SscBackendDiscover(backend_, &info);
        if (rc != SSC_OK || !info.available) {
            std::printf("MOTION_SSC_DISCOVER_FAIL rc=%d avail=%u\n", rc, info.available);
            return false;
        }
        SscBackendConfig cfg{10.0f};
        rc = SscBackendStart(backend_, &cfg, OnAccelSample, OnAccelError, this);
        std::printf("MOTION_SSC_START rc=%d\n", rc);
        running_ = (rc == SSC_OK);
        return running_;
    }

    static void *RetryThreadMain(void *arg)
    {
        auto *self = static_cast<MotionServiceImpl *>(arg);
        for (int attempt = 0; attempt < 120 && self->wantRunning_.load() && !g_stopping; ++attempt) {
            usleep(500000);
            if (!self->wantRunning_.load() || g_stopping) break;
            std::lock_guard<std::mutex> lock(self->opMutex_);
            if (!self->wantRunning_.load() || self->running_) break;
            if (self->TryStartBackendLocked()) {
                std::printf("MOTION_SSC_RETRY_OK attempt=%d\n", attempt + 1);
                break;
            }
        }
        return nullptr;
    }

    int32_t StartRotation()
    {
        std::lock_guard<std::mutex> lock(opMutex_);
        if (backend_ == nullptr) return HDF_FAILURE;
        wantRunning_.store(true);
        lastEmitted_.store(-1);
        pendingStatus_ = -1;
        if (TryStartBackendLocked()) {
            return HDF_SUCCESS;
        }
        if (!retryStarted_) {
            if (pthread_create(&retryThread_, nullptr, RetryThreadMain, this) == 0) {
                retryStarted_ = true;
                std::printf("MOTION_SSC_RETRY_SCHEDULED\n");
            }
        }
        return HDF_SUCCESS;
    }

    void StopRotation()
    {
        wantRunning_.store(false);
        pthread_t toJoin{};
        bool needJoin = false;
        {
            std::lock_guard<std::mutex> lock(opMutex_);
            if (retryStarted_) {
                toJoin = retryThread_;
                retryStarted_ = false;
                needJoin = true;
            }
        }
        if (needJoin) {
            pthread_join(toJoin, nullptr);
        }
        std::lock_guard<std::mutex> lock(opMutex_);
        if (running_ && backend_ != nullptr) {
            SscBackendStop(backend_);
            running_ = false;
        }
        lastEmitted_.store(-1);
        pendingStatus_ = -1;
    }

    std::mutex opMutex_;
    std::mutex cbMutex_;
    SscBackend *backend_ = nullptr;
    bool running_ = false;
    bool retryStarted_ = false;
    pthread_t retryThread_{};
    std::atomic<bool> wantRunning_{false};
    std::atomic<int32_t> lastEmitted_{-1};
    int32_t pendingStatus_ = -1;
    int64_t pendingSinceMs_ = 0;
    std::vector<sptr<IMotionCallback>> callbacks_;
};
} // namespace

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (sem_init(&g_stopWake, 0, 0) != 0) return 12;
    struct sigaction action{};
    action.sa_handler = StopSignal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, nullptr);
    sigaction(SIGINT, &action, nullptr);

    void *driver = dlopen("/vendor/lib64/libsensor_driver.z.so", RTLD_NOW | RTLD_GLOBAL);
    RegistryApi api;
    if (driver == nullptr || !api.Load(driver)) {
        puts("MOTION_PUBLISH_DRIVER_LOAD_FAIL=1");
        return 3;
    }

    void *stubLib = dlopen("/vendor/lib64/libmotion_stub_1.1.z.so", RTLD_NOW | RTLD_GLOBAL);
    if (stubLib == nullptr) {
        std::printf("MOTION_PUBLISH_STUB_LOAD_FAIL=1 err=%s\n", dlerror());
        return 6;
    }

    OHOS::sptr<HDI::ServiceManager::V1_0::IServiceManager> serviceManager = nullptr;
    HdfRemoteService *registry = nullptr;
    for (int attempt = 0; attempt < 120 && !g_stopping; ++attempt) {
        if (serviceManager == nullptr) {
            serviceManager = HDI::ServiceManager::V1_0::IServiceManager::Get();
            if (serviceManager == nullptr) {
                usleep(250000);
                continue;
            }
        }
        if (serviceManager->GetService(SERVICE_NAME) != nullptr) {
            puts("MOTION_PUBLISH_ALREADY_REGISTERED=1");
            return 2;
        }
        registry = api.getRemote(5100);
        if (registry != nullptr && api.setDesc(registry, "HDI.IServiceManager.V1_0")) {
            break;
        }
        registry = nullptr;
        usleep(250000);
    }
    if (serviceManager == nullptr) {
        puts("MOTION_PUBLISH_REGISTRY_AVAILABLE=0");
        return 1;
    }
    if (registry == nullptr) {
        puts("MOTION_PUBLISH_REGISTRY_OPEN_FAIL=1");
        return 4;
    }

    sptr<MotionServiceImpl> impl = new MotionServiceImpl();
    auto stub = HDI::ObjectCollector::GetInstance().GetOrNewObject(impl, INTERFACE_DESC_U16);
    if (stub == nullptr) {
        puts("MOTION_PUBLISH_OBJECT_COLLECTOR_FAIL=1");
        return 7;
    }

    int32_t published = HDF_FAILURE;
    for (int attempt = 0; attempt < 120 && !g_stopping; ++attempt) {
        published = api.Publish(registry, stub);
        if (published == HDF_SUCCESS) break;
        std::printf("MOTION_PUBLISH_RETRY attempt=%d rc=%d\n", attempt + 1, published);
        usleep(250000);
    }
    std::printf("MOTION_PUBLISH_RESULT rc=%d uid=%u gid=%u\n", published, getuid(), getgid());
    if (published != HDF_SUCCESS) return 5;

    while (!g_stopping) {
        if (sem_wait(&g_stopWake) != 0 && errno != EINTR) break;
    }

    int32_t removed = api.Unpublish(registry);
    HDI::ObjectCollector::GetInstance().RemoveObject(impl);
    impl->Shutdown();
    std::printf("MOTION_PUBLISH_CLEANUP unpublish=%d\n", removed);
    _exit(0);
}
