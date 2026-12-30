#include "hardware/ps5.hpp"

#include "core/file_descriptor.hpp"
#include "display/edid_info.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <time.h>

extern "C" int sceVideoOutSysConfigureLayout(int, uintptr_t, uintptr_t, uintptr_t);
extern "C" int sceVideoOutSysGetPipelineStatus(void*, void*);
extern "C" int sceKernelSendNotificationRequest(int, void*, size_t, int);

namespace usbc::hardware {
namespace {

// Native request layouts exercised on PS5 firmware 11.60. Changing a field
// changes the ioctl number, so keep the ABI assertions beside the declarations.
struct AvQuery {
    uint32_t port;
    uint32_t reserved;
    void* result;
};

struct EdidQuery {
    uint64_t port;
    uint8_t* data;
    uint8_t* count;
};

struct PipelineQuery {
    uint32_t kind;
    uint32_t reserved1;
    uint32_t reserved2;
    uint32_t bytes;
    uint32_t* reply;
    uint64_t reserved3;
};

constexpr auto GetConnection = _IOWR(0x9a, 0x20, AvQuery);
constexpr auto GetEdid = _IOWR(0x9a, 0x2b, EdidQuery);
constexpr auto GetTraining = _IOWR(0x9a, 0x2d, AvQuery);
constexpr auto GetPipeline = _IOW(0x82, 0x18, PipelineQuery);
static_assert(GetConnection == 0xc0109a20UL && GetEdid == 0xc0189a2bUL &&
              GetTraining == 0xc0109a2dUL && GetPipeline == 0x80208218UL);

constexpr uint32_t UsbCPort = 1;
constexpr uint32_t PrimaryPipelineQuery = 29;
constexpr uint32_t ExpectedPipelineKind = 2;
constexpr int HdmiLayout = 0x80;
constexpr int UsbCLayout = 0x81;

// AV selector 0 can identify the HDMI chip even without a cable. Selector 1
// specifically reports the external USB-C receiver.
int connection_status(int descriptor) {
    uint32_t state = UINT32_MAX;
    const AvQuery query{UsbCPort, 0, &state};
    if (ioctl(descriptor, GetConnection, &query) != 0 || state > 1) return -1;
    return static_cast<int>(state);
}

} // namespace

void notify(const char* message) {
    struct Notification {
        char reserved[45]{};
        char text[3075]{};
    } notification;
    std::snprintf(notification.text, sizeof notification.text, "%s", message);
    sceKernelSendNotificationRequest(0, &notification, sizeof notification, 0);
}

bool delay_ms(unsigned milliseconds) {
    timespec remaining{static_cast<time_t>(milliseconds / 1000),
                       static_cast<long>(milliseconds % 1000) * 1000000};
    while (nanosleep(&remaining, &remaining) != 0) {
        if (errno != EINTR) return false;
    }
    return true;
}

int64_t monotonic_ms() {
    timespec time{};
    if (clock_gettime(CLOCK_MONOTONIC, &time) != 0) return -1;
    return static_cast<int64_t>(time.tv_sec) * 1000 + time.tv_nsec / 1000000;
}

DisplayRoute DisplayHardware::current_route() const {
    FileDescriptor device{open("/dev/dce", O_RDONLY)};
    if (!device.valid()) return DisplayRoute::Unknown;

    alignas(16) uint32_t status[4]{0, UINT32_MAX, UINT32_MAX, 0};
    const PipelineQuery query{PrimaryPipelineQuery, 0, 0, sizeof status, status, 0};
    const int result = ioctl(device.get(), GetPipeline, &query);
    if (!device.close() || result != 0 || status[1] != ExpectedPipelineKind || status[2] > 1)
        return DisplayRoute::Unknown;
    return status[2] == 1 ? DisplayRoute::UsbC : DisplayRoute::Hdmi;
}

bool DisplayHardware::hdmi_ready() const {
    alignas(32) uint32_t flags[8]{UINT32_MAX, UINT32_MAX};
    return sceVideoOutSysGetPipelineStatus(flags, nullptr) == 0 && flags[0] == 0 && flags[1] == 0;
}

int DisplayHardware::select_route(DisplayRoute route) const {
    switch (route) {
        case DisplayRoute::Hdmi:
            return sceVideoOutSysConfigureLayout(HdmiLayout, 0, 0, 0);
        case DisplayRoute::UsbC:
            return sceVideoOutSysConfigureLayout(UsbCLayout, 0, 0, 0);
        case DisplayRoute::Unknown:
            return -1;
    }
    return -1;
}

LinkState DisplayHardware::read_receiver(Receiver& receiver) const {
    receiver = {};
    FileDescriptor device{open("/dev/av_control", O_RDONLY | O_NONBLOCK | O_NOFOLLOW)};
    if (!device.valid()) return LinkState::Error;

    const int connection = connection_status(device.get());
    LinkState state = connection == 0 ? LinkState::Disconnected : LinkState::Error;
    if (connection == 1) {
        alignas(32) uint8_t edid_blocks[1024]{};
        alignas(32) uint32_t training_status[16]{};
        uint8_t block_count = 0;
        const EdidQuery edid{UsbCPort, edid_blocks, &block_count};
        const AvQuery training{UsbCPort, 0, training_status};

        state = LinkState::Training;
        if (ioctl(device.get(), GetEdid, &edid) == 0 && block_count > 0 && block_count <= 4 &&
            ioctl(device.get(), GetTraining, &training) == 0 &&
            connection_status(device.get()) == 1) {
            std::memcpy(receiver.edid, edid_blocks, sizeof receiver.edid);
            receiver.lanes = training_status[0];
            receiver.rate = training_status[1];
            state = LinkState::Ready;
        }
    }
    return device.close() ? state : LinkState::Error;
}

void DisplayHardware::diagnose(Report& report) const {
    {
        FileDescriptor device{open("/dev/dce", O_RDONLY)};
        if (!device.valid()) {
            report.write("diag_dce open_errno=%d\n", errno);
        } else {
            alignas(16) uint32_t status[4]{0, UINT32_MAX, UINT32_MAX, 0};
            const PipelineQuery query{PrimaryPipelineQuery, 0, 0, sizeof status, status, 0};
            const int rc = ioctl(device.get(), GetPipeline, &query);
            const int err = rc != 0 ? errno : 0;
            report.write("diag_dce ioctl_rc=%d errno=%d status=%u,%u,%u,%u\n",
                         rc, err, status[0], status[1], status[2], status[3]);
            static_cast<void>(device.close());
        }
    }

    {
        alignas(32) uint32_t flags[8]{
            UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX,
            UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX,
        };
        const int rc = sceVideoOutSysGetPipelineStatus(flags, nullptr);
        report.write("diag_videoout rc=0x%08x flags=%u,%u,%u,%u,%u,%u,%u,%u\n",
                     static_cast<unsigned>(rc),
                     flags[0], flags[1], flags[2], flags[3],
                     flags[4], flags[5], flags[6], flags[7]);
    }

    {
        FileDescriptor device{open("/dev/av_control", O_RDONLY | O_NONBLOCK | O_NOFOLLOW)};
        if (!device.valid()) {
            report.write("diag_av open_errno=%d\n", errno);
            return;
        }
        for (uint32_t port = 0; port <= 1; ++port) {
            uint32_t state = UINT32_MAX;
            const AvQuery query{port, 0, &state};
            const int rc = ioctl(device.get(), GetConnection, &query);
            const int err = rc != 0 ? errno : 0;
            report.write("diag_av_conn port=%u rc=%d errno=%d state=%u\n", port, rc, err, state);
        }

        const int usbc_conn = connection_status(device.get());
        if (usbc_conn == 1) {
            alignas(32) uint32_t training_status[16]{};
            const AvQuery training{UsbCPort, 0, training_status};
            const int tr_rc = ioctl(device.get(), GetTraining, &training);
            const int tr_err = tr_rc != 0 ? errno : 0;
            report.write("diag_av_training rc=%d errno=%d lanes=%u rate=%u raw2=0x%x raw3=0x%x\n",
                         tr_rc, tr_err, training_status[0], training_status[1],
                         training_status[2], training_status[3]);

            alignas(32) uint8_t edid_blocks[1024]{};
            uint8_t block_count = 0;
            const EdidQuery edid{UsbCPort, edid_blocks, &block_count};
            const int ed_rc = ioctl(device.get(), GetEdid, &edid);
            const int ed_err = ed_rc != 0 ? errno : 0;
            report.write("diag_av_edid rc=%d errno=%d blocks=%u\n", ed_rc, ed_err, block_count);
            if (ed_rc == 0 && block_count > 0) {
                display::log_edid_summary(report, edid_blocks, block_count, true);
            }
        }
        static_cast<void>(device.close());
    }
}

} // namespace usbc::hardware