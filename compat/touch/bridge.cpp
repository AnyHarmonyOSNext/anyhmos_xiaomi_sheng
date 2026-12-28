// SPDX-License-Identifier: Apache-2.0
// Stock sheng THP mmap transport -> standard Linux uinput; vendor remains intact.
// Uses WoA/macOS-aligned NvtTouchCore (per-axis 1-Euro, 6-level LGM, edge/palm rejection, 144 Hz).
extern "C" {
#include "NvtTouchCore.h"
}
#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <memory>
#include <poll.h>
#include <sched.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t running = 1;
static void stop(int) { running = 0; }
static double now() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static uint64_t monotonic_ns() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000ULL + t.tv_nsec;
}
static uint16_t le16(const uint8_t *p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }

struct TouchTiming {
    uint64_t begin = 0, n = 0, active = 0;
    uint64_t process_sum = 0, process_max = 0;
    uint64_t last_raw = 0, raw_gap_sum = 0, raw_gap_n = 0, raw_gap_max = 0;
    uint64_t last_stall_log_ns = 0;

    void record(uint64_t raw, uint64_t start, uint64_t end, bool touch, uint64_t report_interval_ns) {
        if (!begin) begin = start;
        ++n;
        if (touch) ++active;
        if (last_raw && raw > last_raw && raw - last_raw < 1000000000ULL) {
            uint64_t gap = raw - last_raw;
            raw_gap_sum += gap;
            ++raw_gap_n;
            if (gap > raw_gap_max) raw_gap_max = gap;
        }
        last_raw = raw;
        uint64_t proc = end >= start ? (end - start) : 0;
        process_sum += proc;
        if (proc > process_max) process_max = proc;

        const bool periodic_due = (end - begin) >= report_interval_ns;
        const bool stall_due = (raw_gap_max > 15000000ULL) && (end - last_stall_log_ns >= 2000000000ULL);
        if (!periodic_due && !stall_due) return;

        printf("THP_TIMING frames=%llu span_ms=%llu active=%llu raw_gap_n=%llu raw_gap_mean_us=%llu raw_gap_max_us=%llu process_mean_us=%llu process_max_us=%llu stall=%d\n",
               (unsigned long long)n, (unsigned long long)((end - begin) / 1000000), (unsigned long long)active,
               (unsigned long long)raw_gap_n, (unsigned long long)(raw_gap_n ? raw_gap_sum / raw_gap_n / 1000 : 0),
               (unsigned long long)(raw_gap_max / 1000),
               (unsigned long long)(n ? process_sum / n / 1000 : 0), (unsigned long long)(process_max / 1000),
               stall_due ? 1 : 0);
        uint64_t previous = last_raw;
        uint64_t stall_ts = stall_due ? end : last_stall_log_ns;
        *this = {};
        last_raw = previous;
        last_stall_log_ns = stall_ts;
    }
};

class TouchOutput {
    int fd_ = -1;
    std::array<int, NVT_SLOTS> active_{};
public:
    bool setup() {
        active_.fill(-1);
        fd_ = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd_ < 0) return false;
        for (int type : {EV_KEY, EV_ABS})
            if (ioctl(fd_, UI_SET_EVBIT, type) < 0) return false;
        for (int key : {BTN_TOUCH, BTN_TOOL_FINGER})
            if (ioctl(fd_, UI_SET_KEYBIT, key) < 0) return false;
        for (int axis : {ABS_MT_SLOT, ABS_MT_TRACKING_ID, ABS_MT_POSITION_X, ABS_MT_POSITION_Y, ABS_MT_PRESSURE, ABS_MT_TOUCH_MAJOR})
            if (ioctl(fd_, UI_SET_ABSBIT, axis) < 0) return false;
        if (ioctl(fd_, UI_SET_PROPBIT, INPUT_PROP_DIRECT) < 0) return false;
        uinput_setup cfg{};
        cfg.id.bustype = BUS_VIRTUAL;
        cfg.id.vendor = 0x2717;
        cfg.id.product = 0x3653;
        cfg.id.version = 1;
        strcpy(cfg.name, "Sheng THP Compat Touchscreen");
        if (ioctl(fd_, UI_DEV_SETUP, &cfg) < 0) return false;
        for (auto item : std::array<std::pair<unsigned, int>, 6>{{
                 {ABS_MT_SLOT, NVT_SLOTS - 1},
                 {ABS_MT_TRACKING_ID, 65535},
                 {ABS_MT_POSITION_X, 30479},
                 {ABS_MT_POSITION_Y, 20319},
                 {ABS_MT_PRESSURE, 1000},
                 {ABS_MT_TOUCH_MAJOR, 256}}}) {
            uinput_abs_setup axis{};
            axis.code = item.first;
            axis.absinfo.maximum = item.second;
            if (item.first == ABS_MT_POSITION_X || item.first == ABS_MT_POSITION_Y)
                axis.absinfo.resolution = 113;
            if (ioctl(fd_, UI_ABS_SETUP, &axis) < 0) return false;
        }
        return ioctl(fd_, UI_DEV_CREATE) == 0;
    }
    bool report(const nvt_contact *contacts, int count) {
        std::array<input_event, NVT_SLOTS * 8 + 3> events{};
        size_t ev_count = 0;
        auto emit = [&](uint16_t type, uint16_t code, int value) {
            auto &e = events[ev_count++];
            e.type = type;
            e.code = code;
            e.value = value;
        };
        std::array<const nvt_contact *, NVT_SLOTS> visible{};
        for (int i = 0; i < count; ++i) {
            if (contacts[i].slot >= 0 && contacts[i].slot < NVT_SLOTS)
                visible[contacts[i].slot] = &contacts[i];
        }
        int visible_count = 0;
        for (int n = 0; n < NVT_SLOTS; ++n) {
            if (!visible[n]) {
                if (active_[n] >= 0) {
                    emit(EV_ABS, ABS_MT_SLOT, n);
                    emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
                    active_[n] = -1;
                }
                continue;
            }
            const auto &c = *visible[n];
            ++visible_count;
            emit(EV_ABS, ABS_MT_SLOT, n);
            if (active_[n] != c.tracking_id) {
                emit(EV_ABS, ABS_MT_TRACKING_ID, c.tracking_id);
                active_[n] = c.tracking_id;
            }
            emit(EV_ABS, ABS_MT_POSITION_X, std::clamp(c.x, 0, 30479));
            emit(EV_ABS, ABS_MT_POSITION_Y, 20319 - std::clamp(c.y, 0, 20319));
            emit(EV_ABS, ABS_MT_TOUCH_MAJOR, std::min(255, std::max(1, c.area)));
            emit(EV_ABS, ABS_MT_PRESSURE, 1);
        }
        emit(EV_KEY, BTN_TOUCH, visible_count ? 1 : 0);
        emit(EV_KEY, BTN_TOOL_FINGER, visible_count ? 1 : 0);
        emit(EV_SYN, SYN_REPORT, 0);
        return write(fd_, events.data(), ev_count * sizeof(input_event)) == ssize_t(ev_count * sizeof(input_event));
    }
    ~TouchOutput() {
        if (fd_ >= 0) {
            report(nullptr, 0);
            ioctl(fd_, UI_DEV_DESTROY);
            close(fd_);
        }
    }
};

int main(int argc, char **argv) {
    const bool service = (argc == 2 && !strcmp(argv[1], "--service"));
    int seconds = service ? 0 : (argc > 1 ? atoi(argv[1]) : 300);
    if (!service && (seconds < 1 || seconds > 1800)) return 2;
    bool dry = (argc > 2 && !strcmp(argv[2], "--dry-run"));
    setvbuf(stdout, nullptr, _IOLBF, 0);
    signal(SIGTERM, stop);
    signal(SIGINT, stop);

    int nice_rc = setpriority(PRIO_PROCESS, 0, -15);
    sched_param sp{};
    sp.sched_priority = 50;
    int rt_rc = sched_setscheduler(0, SCHED_FIFO, &sp);
    int rt_err = (rt_rc < 0) ? errno : 0;

    int lock = open("/data/local/tmp/sheng-thp-bridge.lock", O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) {
        perror("touch bridge already running or lock failed");
        return 10;
    }
    int fd = open("/dev/xiaomi-touch", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        perror("touch open");
        return 3;
    }
    uint8_t p[214]{};
    if (ioctl(fd, _IO('T', 3), 0UL) < 0 || ioctl(fd, _IOR('T', 1, uint8_t[214]), p) < 0) {
        perror("panel parameters");
        return 4;
    }
    size_t stride = size_t(p[9]) * 4096, count = p[10], length = stride * count;
    if (stride < 5184 || stride > 65536 || count < 2 || count > 64 || length > 1048576 ||
        le16(p + 4) != NVT_ROWS || le16(p + 6) != NVT_COLUMNS)
        return 5;
    if (ioctl(fd, _IO('T', 2), 1UL) < 0) return 6;
    auto *map = static_cast<const uint8_t *>(mmap(nullptr, length, PROT_READ, MAP_SHARED, fd, 0));
    if (map == MAP_FAILED) {
        perror("raw mmap");
        return 7;
    }
    TouchOutput output;
    if (!dry && !output.setup()) {
        perror("uinput setup");
        return 8;
    }

    auto core = std::make_unique<nvt_touch_core>();
    nvt_touch_reset(core.get());
    printf("THP_BRIDGE_READY core=NvtTouchCore hz=%d stride=%zu count=%zu dry=%d nice_rc=%d rt_rc=%d rt_err=%d axes=30479x20319\n",
           NVT_FRAME_HZ, stride, count, dry ? 1 : 0, nice_rc, rt_rc, rt_err);

    TouchTiming timing;
    const uint64_t report_interval_ns = service ? 30000000000ULL : 2000000000ULL;
    unsigned frames = 0, bad = 0, touchframes = 0;
    int lastcontacts = 0;
    bool had_frame = false;
    bool had_ref = false;
    double end = now() + seconds, last = now();
    std::array<uint8_t, 5184> frame{};
    std::array<int16_t, NVT_NODES> matrix{};
    std::array<nvt_contact, NVT_SLOTS> contacts{};
    bool fatal = false;

    while (running && !fatal && (service || now() < end)) {
        pollfd event{fd, POLLIN | POLLRDNORM, 0};
        int poll_rc = poll(&event, 1, 20);
        int drained = 0;

        while (running && drained < 16) {
            int index = ioctl(fd, _IO('T', 4), 0UL);
            if (index < 0) break;
            ++drained;
            if (size_t(index) >= count) {
                ++bad;
                continue;
            }
            uint64_t process_start = monotonic_ns();
            memcpy(frame.data(), map + size_t(index) * stride, frame.size());
            auto *raw = frame.data() + 24;
            if (raw[0] != 0xa5 || raw[1] != 0x5c) {
                ++bad;
                continue;
            }
            double frame_now = now();
            if (had_frame && frame_now - last > 0.5) {
                if (lastcontacts) {
                    if (!dry && !output.report(nullptr, 0)) {
                        perror("uinput release");
                        fatal = true;
                        break;
                    }
                    lastcontacts = 0;
                }
                nvt_touch_rebuild(core.get(), NVT_REBUILD_LID);
                had_ref = false;
                printf("THP_RESUME_RESET gap_ms=%llu\n", (unsigned long long)((frame_now - last) * 1000.0));
            }
            uint64_t timestamp = 0;
            memcpy(&timestamp, frame.data(), 8);
            unsigned type = raw[24];
            for (int i = 0; i < NVT_NODES; ++i)
                matrix[i] = int16_t(le16(raw + 64 + i * 2));

            int n = nvt_touch_process(core.get(), matrix.data(), type, contacts.data(), NVT_SLOTS);
            if (!had_ref && core->have_reference) {
                had_ref = true;
                printf("THP_REFERENCE_READY source=%s\n", type == 2 ? "controller" : "median72");
            }
            int active_n = n > 0 ? n : 0;
            if (active_n) ++touchframes;
            if (!service && (active_n != lastcontacts || ((frames % 30) == 0 && active_n))) {
                printf("THP_CONTACTS frame=%u count=%d", frames, active_n);
                for (int i = 0; i < active_n; ++i)
                    printf(" slot=%d id=%d x=%d y=%d", contacts[i].slot, contacts[i].tracking_id,
                           contacts[i].x, 20319 - contacts[i].y);
                puts("");
            }
            if (n >= 0 && !dry && (active_n > 0 || lastcontacts > 0) && !output.report(contacts.data(), active_n)) {
                perror("uinput report");
                fatal = true;
                break;
            }
            timing.record(timestamp, process_start, monotonic_ns(), active_n != 0, report_interval_ns);
            lastcontacts = active_n;
            last = frame_now;
            had_frame = true;
            ++frames;
            if (!service && (frames % 1200) == 0)
                printf("THP_ALIVE frames=%u bad=%u touchframes=%u\n", frames, bad, touchframes);
        }

        if (drained == 0) {
            if (lastcontacts && now() - last > 0.1) {
                if (!dry && !output.report(nullptr, 0)) {
                    perror("uinput stall release");
                    break;
                }
                lastcontacts = 0;
                puts("THP_STALL_RELEASE");
            }
            if (poll_rc > 0) usleep(lastcontacts ? 1000 : 2000);
        }
    }

    printf("THP_BRIDGE_END frames=%u bad=%u touchframes=%u\n", frames, bad, touchframes);
    munmap((void *)map, length);
    close(fd);
    close(lock);
    return frames ? 0 : 9;
}
