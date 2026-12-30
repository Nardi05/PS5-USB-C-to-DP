#include "controller/usb_c_controller.hpp"

#include "controller/controller_profiles.hpp"
#include "hardware/ps5.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <new>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

namespace usbc::controller {
namespace {

using hardware::DisplayHardware;
using hardware::delay_ms;
using hardware::monotonic_ms;

struct PortList {
    uint8_t count;
    uint8_t reserved[3];
    uint8_t entries[4][4];
};

struct PortModeRequest {
    uint8_t port;
    uint8_t mode;
    uint8_t reserved[2];
};

struct ConnectionQuery {
    uint32_t port;
    uint32_t reserved;
    uint32_t* result;
};

constexpr auto GetPorts = _IOR(0xb9, 2, PortList);
constexpr auto SetPortMode = _IOW(0xb9, 14, PortModeRequest);
constexpr auto GetPortMode = _IOWR(0xb9, 15, PortModeRequest);
constexpr auto SetSupportedDevices = _IOW(0xb9, 23, SupportedDevices);
constexpr auto GetConnection = _IOWR(0x9a, 0x20, ConnectionQuery);
static_assert(GetPorts == 0x4014b902UL && SetPortMode == 0x8004b90eUL &&
              GetPortMode == 0xc004b90fUL && SetSupportedDevices == 0x8064b917UL &&
              GetConnection == 0xc0109a20UL);
static_assert(offsetof(PortModeRequest, mode) == 1);

constexpr unsigned SampleIntervalMs = 250;
constexpr unsigned InitialSamples = 5;
constexpr unsigned AfterRegistrationSamples = 16;
constexpr unsigned NormalModeSamples = 8;
constexpr int64_t InitialObservationLimitMs = 3000;
constexpr int64_t AfterRegistrationLimitMs = 6000;

bool read_emc_version(Report& report, EmcVersion& out, bool verbose_fields) {
    struct FieldBinding {
        const char* name;
        uint32_t* target;
    };
    const FieldBinding fields[]{
        {"major", &out.major},
        {"minor", &out.minor},
        {"branch", &out.branch},
        {"revision", &out.revision},
        {"modify", &out.modify},
        {"edition", &out.edition},
    };

    bool ok = true;
    for (const auto& field : fields) {
        char key[64];
        std::snprintf(key, sizeof key, "machdep.aeolia.emc.version.%s", field.name);
        uint32_t value = 0;
        size_t size = sizeof value;
        const int rc = sysctlbyname(key, &value, &size, nullptr, 0);
        if (verbose_fields || rc != 0 || size != sizeof value) {
            report.write("emc_%s=%u rc=%d size=%zu\n", field.name, value, rc, size);
        }
        if (rc != 0 || size != sizeof value) {
            ok = false;
        } else {
            *field.target = value;
        }
    }
    if (ok) {
        report.write("emc_version=%u.%u.%u.%u.%u.%u\n",
                     out.major, out.minor, out.branch,
                     out.revision, out.modify, out.edition);
    }
    return ok;
}

#ifndef PS5_USBC_DIAGNOSTIC_ONLY
bool known_controller(Report& report, bool allow_unverified) {
    EmcVersion version{};
    if (!read_emc_version(report, version, false)) {
        report.write("controller_profile=unreadable\n");
        return false;
    }

    const auto* profile = match_controller_profile(version);
    if (profile) {
        report.write("controller_profile=%s verified=%d\n",
                     profile->name, profile->verified ? 1 : 0);
        if (profile->verified) return true;
    } else {
        report.write("controller_profile=unknown verified=0\n");
    }

    if (allow_unverified) {
        report.write("controller_override=allow_unverified_controller\n");
        return true;
    }
    return false;
}
#endif

struct StartupHistory {
    bool error = false;
    bool version_found = false;
    int version = 0;
    unsigned usbc_lines = 0;
};

int hex_digit(char character) {
    if (character >= '0' && character <= '9') return character - '0';
    if (character >= 'a' && character <= 'f') return character - 'a' + 10;
    if (character >= 'A' && character <= 'F') return character - 'A' + 10;
    return -1;
}

int hex_byte(std::string_view text) {
    const int high = hex_digit(text[0]);
    const int low = hex_digit(text[1]);
    return high < 0 || low < 0 ? -1 : high * 16 + low;
}

// Inspect only USB-C diagnostics. The kernel log is never copied into a report.
StartupHistory inspect_startup(std::string_view messages) {
    constexpr std::string_view UsbcTag = "[USBC]";
    constexpr std::string_view VersionPrefix = "[USBC] GET_VERSION [OK] ";
    constexpr std::string_view VersionSuffix = " => USBC version(OK)";
    constexpr std::string_view VersionError = "[USBC][ERR] GET_VERSION [NG]";
    constexpr std::string_view ListError = "[USBC][ERR] SET_SUPPORTED_DEVICE_LIST [NG]";
    StartupHistory history;

    while (!messages.empty()) {
        const auto position = messages.find('[');
        if (position == std::string_view::npos) break;
        messages.remove_prefix(position);
        if (messages.starts_with(UsbcTag)) ++history.usbc_lines;
        if (messages.starts_with(VersionError) || messages.starts_with(ListError)) {
            history.error = true;
        } else if (messages.starts_with(VersionPrefix)) {
            const auto version = messages.substr(VersionPrefix.size());
            const auto end = 5 + VersionSuffix.size();
            if (version.size() <= end || version[2] != '.' ||
                !version.substr(5).starts_with(VersionSuffix) ||
                (version[end] != '\r' && version[end] != '\n' && version[end] != '\0')) {
                history.error = true;
                break;
            }
            const int major = hex_byte(version);
            const int minor = hex_byte(version.substr(3));
            const int code = major * 256 + minor;
            if (major < 0 || minor < 0 || (history.version_found && history.version != code))
                history.error = true;
            history.version = code;
            history.version_found = true;
        }
        messages.remove_prefix(1);
    }
    return history;
}

bool read_startup_history(Report& report, StartupHistory& history) {
    size_t size = 0;
    constexpr size_t MaximumLogSize = 1024 * 1024;
    if (sysctlbyname("kern.msgbuf", nullptr, &size, nullptr, 0) != 0 ||
        size == 0 || size > MaximumLogSize) {
        report.write("msgbuf_read=failed size=%zu errno=%d\n", size, errno);
        return false;
    }

    const size_t capacity = size;
    std::unique_ptr<char[]> messages{new (std::nothrow) char[capacity]};
    if (!messages) return false;
    if (sysctlbyname("kern.msgbuf", messages.get(), &size, nullptr, 0) != 0 ||
        size == 0 || size > capacity) {
        report.write("msgbuf_read=failed_copy size=%zu errno=%d\n", size, errno);
        return false;
    }

    history = inspect_startup({messages.get(), size});
    report.write("service_version_logged=%d service_version=0x%04x startup_error=%d usbc_msg_lines=%u\n",
                 history.version_found ? 1 : 0, history.version,
                 history.error ? 1 : 0, history.usbc_lines);
    return true;
}

#ifndef PS5_USBC_DIAGNOSTIC_ONLY
bool startup_allows_configuration(Report& report) {
    StartupHistory history{};
    if (!read_startup_history(report, history)) return false;
    // Boot messages roll off. An absent version leaves validation to the driver;
    // an explicit failure, conflicting version, or old service blocks writes.
    return !history.error && (!history.version_found || history.version >= 0x0103);
}
#endif

void log_port_list(Report& report, const PortList& ports) {
    report.write("ports_count=%u rsvd=%u,%u,%u\n",
                 ports.count, ports.reserved[0], ports.reserved[1], ports.reserved[2]);
    for (unsigned i = 0; i < 4; ++i) {
        report.write("port_entry[%u]=%u,%u,%u,%u\n", i,
                     ports.entries[i][0], ports.entries[i][1],
                     ports.entries[i][2], ports.entries[i][3]);
    }
}

} // namespace

// Native front-port status. These are controller codes, not bools. The driver
// has separate codes for disconnected, attached, and negotiating states.
struct UsbCController::PortState {
    uint8_t port{};
    uint8_t connection{};
    uint8_t type{};
    uint8_t vconn{};
    uint8_t power{};
    uint8_t mux{};
    uint8_t orientation{};
    uint8_t alternate_mode{};
    uint8_t pin_assignment{};
    uint8_t hotplug_detect{};
    uint8_t reserved[2]{};

    bool operator==(const PortState&) const = default;
};

// One port observation: the controller state together with the AV receiver
// connection read from /dev/av_control.
struct UsbCController::PortSample {
    PortState state;
    bool video_connected;
};

const char* UsbCController::setup_result_name(SetupResult result) {
    switch (result) {
        case SetupResult::Failed: return "failed";
        case SetupResult::EmptyPort: return "empty_port";
        case SetupResult::AdapterAttached: return "adapter_attached";
        case SetupResult::LinkTraining: return "link_training";
        case SetupResult::NormalModeUnconfirmed: return "normal_mode_unconfirmed";
    }
    return "unknown";
}

bool UsbCController::open_devices() {
    controller_ = FileDescriptor{open("/dev/usbc", O_RDWR | O_NONBLOCK | O_NOFOLLOW)};
    if (!controller_.valid()) {
        report_.write("open_usbc_errno=%d\n", errno);
        return false;
    }
    av_control_ = FileDescriptor{open("/dev/av_control", O_RDONLY | O_NONBLOCK | O_NOFOLLOW)};
    struct stat attributes{};
    if (!av_control_.valid() || fstat(controller_.get(), &attributes) != 0 ||
        !S_ISCHR(attributes.st_mode) || (attributes.st_mode & 0777) != 0600) {
        report_.write("setup=unexpected_device\n");
        return false;
    }
    if (display_.current_route() != DisplayRoute::Hdmi || !display_.hdmi_ready()) {
        report_.write("setup=route_changed\n");
        return false;
    }

    constexpr PortList expected{.count = 1, .reserved = {}, .entries = {{0, 1, 0, 0}}};
    PortList ports{};
    const int rc = ioctl(controller_.get(), GetPorts, &ports);
    if (rc != 0 || std::memcmp(&ports, &expected, sizeof ports) != 0) {
        report_.write("port_error=layout rc=%d errno=%d\n", rc, rc != 0 ? errno : 0);
        if (rc == 0) log_port_list(report_, ports);
        return false;
    }
    return true;
}

std::optional<UsbCController::Mode> UsbCController::read_mode() const {
    PortModeRequest request{};
    if (ioctl(controller_.get(), GetPortMode, &request) != 0 ||
        request.port != 0 || request.reserved[0] != 0 || request.reserved[1] != 0)
        return std::nullopt;
    return static_cast<Mode>(request.mode);
}

std::optional<UsbCController::PortSample> UsbCController::read_sample() const {
    PortState state{};
    constexpr auto GetState = _IOWR(0xb9, 13, PortState);
    static_assert(sizeof(PortState) == 12 && GetState == 0xc00cb90dUL);
    if (ioctl(controller_.get(), GetState, &state) != 0) return std::nullopt;

    uint32_t connection = UINT32_MAX;
    const ConnectionQuery query{1, 0, &connection};
    if (ioctl(av_control_.get(), GetConnection, &query) != 0 || connection > 1)
        return std::nullopt;
    return PortSample{state, connection == 1};
}

int UsbCController::set_mode(Mode mode) const {
    const PortModeRequest request{0, static_cast<uint8_t>(mode), {0, 0}};
    return ioctl(controller_.get(), SetPortMode, &request);
}

SetupResult UsbCController::classify(const PortState& state, bool video_connected) {
    if (state.port != 0 || state.reserved[0] != 0 || state.reserved[1] != 0)
        return SetupResult::Failed;
    if (video_connected || state.alternate_mode == 2) return SetupResult::LinkTraining;

    // Match the two observed stable profiles. Unknown or transitional profiles
    // must settle before registration or a software reconnect can be attempted.
    constexpr PortState empty{
        .port = 0, .connection = 1, .type = 0, .vconn = 1, .power = 1,
        .mux = 1, .orientation = 1, .alternate_mode = 1,
        .pin_assignment = 1, .hotplug_detect = 1, .reserved = {},
    };
    const PortState attached{
        .port = 0, .connection = 3, .type = 1, .vconn = 1, .power = 2,
        .mux = 2, .orientation = state.orientation, .alternate_mode = 1,
        .pin_assignment = 1, .hotplug_detect = 1, .reserved = {},
    };
    if (state == empty) return SetupResult::EmptyPort;
    if ((state.orientation == 1 || state.orientation == 2) && state == attached)
        return SetupResult::AdapterAttached;
    return SetupResult::Failed;
}

void UsbCController::log_port(unsigned sample, const PortState& state, bool video_connected) const {
    report_.write("sample=%u port=%u conn=%u type=%u vconn=%u power=%u mux=%u orientation=%u "
                  "alt=%u pin=%u hpd=%u rsvd=%u,%u av=%d\n",
                  sample, state.port, state.connection, state.type,
                  state.vconn, state.power, state.mux, state.orientation,
                  state.alternate_mode, state.pin_assignment, state.hotplug_detect,
                  state.reserved[0], state.reserved[1], video_connected ? 1 : 0);
}

void UsbCController::diagnose() {
    report_.write("=== diagnostic_start readonly=1 ===\n");

    char osrelease[64]{};
    size_t os_len = sizeof(osrelease) - 1;
    if (sysctlbyname("kern.osrelease", osrelease, &os_len, nullptr, 0) == 0) {
        report_.write("kern_osrelease=%s\n", osrelease);
    }

    EmcVersion version{};
    if (read_emc_version(report_, version, true)) {
        const auto* profile = match_controller_profile(version);
        report_.write("controller_profile=%s verified=%d\n",
                      profile ? profile->name : "unknown",
                      profile && profile->verified ? 1 : 0);
    }

    StartupHistory history{};
    static_cast<void>(read_startup_history(report_, history));

    display_.diagnose(report_);

    // Open /dev/usbc strictly O_RDONLY in diagnostic mode so no write ioctl is possible.
    FileDescriptor usbc{open("/dev/usbc", O_RDONLY | O_NONBLOCK | O_NOFOLLOW)};
    if (!usbc.valid()) {
        report_.write("diag_usbc open_rdonly_errno=%d\n", errno);
        // Some drivers require O_RDWR even for read ioctls; retry O_RDWR only if EACCES/EINVAL,
        // still strictly issuing only read-only ioctls below.
        usbc = FileDescriptor{open("/dev/usbc", O_RDWR | O_NONBLOCK | O_NOFOLLOW)};
        if (!usbc.valid()) {
            report_.write("diag_usbc open_rdwr_errno=%d\n", errno);
            report_.write("=== diagnostic_end ===\n");
            return;
        }
        report_.write("diag_usbc opened=rdwr_readonly_ops\n");
    } else {
        report_.write("diag_usbc opened=rdonly\n");
    }

    struct stat attrs{};
    if (fstat(usbc.get(), &attrs) == 0) {
        report_.write("diag_usbc is_chr=%d mode=0%03o\n",
                      S_ISCHR(attrs.st_mode) ? 1 : 0, attrs.st_mode & 0777);
    }

    PortList ports{};
    const int ports_rc = ioctl(usbc.get(), GetPorts, &ports);
    report_.write("diag_usbc_ports rc=%d errno=%d\n", ports_rc, ports_rc != 0 ? errno : 0);
    if (ports_rc == 0) log_port_list(report_, ports);

    PortModeRequest mode_req{};
    const int mode_rc = ioctl(usbc.get(), GetPortMode, &mode_req);
    report_.write("diag_usbc_mode rc=%d errno=%d port=%u mode=%u rsvd=%u,%u\n",
                  mode_rc, mode_rc != 0 ? errno : 0,
                  mode_req.port, mode_req.mode, mode_req.reserved[0], mode_req.reserved[1]);

    FileDescriptor av{open("/dev/av_control", O_RDONLY | O_NONBLOCK | O_NOFOLLOW)};
    constexpr auto GetState = _IOWR(0xb9, 13, PortState);
    for (unsigned s = 1; s <= 3; ++s) {
        if (s > 1) static_cast<void>(delay_ms(SampleIntervalMs));
        PortState state{};
        const int st_rc = ioctl(usbc.get(), GetState, &state);
        uint32_t av_conn = UINT32_MAX;
        int av_rc = -1;
        if (av.valid()) {
            const ConnectionQuery q{1, 0, &av_conn};
            av_rc = ioctl(av.get(), GetConnection, &q);
        }
        if (st_rc != 0) {
            report_.write("diag_sample=%u state_rc=%d errno=%d\n", s, st_rc, errno);
            continue;
        }
        const bool video_conn = (av_rc == 0 && av_conn == 1);
        log_port(s, state, video_conn);
        report_.write("diag_classify=%s\n", setup_result_name(classify(state, video_conn)));
    }

    static_cast<void>(av.close());
    static_cast<void>(usbc.close());
    report_.write("=== diagnostic_end ===\n");
    static_cast<void>(report_.flush());
}

SetupResult UsbCController::observe_port(PortState& initial, Observation phase) {
    const bool after_registration = phase == Observation::AfterRegistration;
    const unsigned samples = after_registration ? AfterRegistrationSamples : InitialSamples;
    const int64_t limit = after_registration ? AfterRegistrationLimitMs : InitialObservationLimitMs;
    const int64_t start = monotonic_ms();
    if (start < 0) return SetupResult::Failed;

    int64_t first_sample = -1;
    int64_t last_sample = start;
    SetupResult result = SetupResult::Failed;
    for (unsigned sample = 0; sample < samples; ++sample) {
        if ((sample > 0 || after_registration) && !delay_ms(SampleIntervalMs))
            return SetupResult::Failed;

        const auto mode = read_mode();
        if (!mode) {
            report_.write("port_error=mode_read_failed\n");
            return SetupResult::Failed;
        }
        if (*mode != Mode::Normal) {
            report_.write("port_error=not_normal_mode\n");
            return SetupResult::Failed;
        }

        const auto reading = read_sample();
        if (!reading) {
            report_.write("port_error=state_read_failed\n");
            return SetupResult::Failed;
        }

        result = classify(reading->state, reading->video_connected);
        if (!after_registration && sample == 0) initial = reading->state;
        const bool changed = reading->state != initial;
        if (!after_registration || sample == 0 || sample == samples - 1 || changed || reading->video_connected)
            log_port(sample + (after_registration ? InitialSamples + 1 : 1),
                     reading->state, reading->video_connected);
        if (result == SetupResult::LinkTraining) return result;
        if (changed || result == SetupResult::Failed) {
            report_.write("port_error=changed_or_unknown\n");
            return SetupResult::Failed;
        }

        const int64_t now = monotonic_ms();
        if (now < last_sample || now - start > limit) return SetupResult::Failed;
        if (sample == 0) first_sample = now;
        last_sample = now;
    }
    return last_sample - first_sample >= 1000 ? result : SetupResult::Failed;
}

SetupResult UsbCController::recheck_before_write(const PortState& initial) {
    // Reporting and VideoOut can be slow. Read the port again after those calls.
    if (!report_.flush()) return SetupResult::Failed;
    if (display_.current_route() != DisplayRoute::Hdmi) {
        report_.write("port_error=hdmi_not_selected\n");
        return SetupResult::Failed;
    }
    if (!display_.hdmi_ready()) {
        report_.write("port_error=hdmi_baseline_changed\n");
        return SetupResult::Failed;
    }
    const auto mode = read_mode();
    if (!mode) {
        report_.write("port_error=mode_read_failed\n");
        return SetupResult::Failed;
    }
    if (*mode != Mode::Normal) {
        report_.write("port_error=not_normal_mode\n");
        return SetupResult::Failed;
    }
    const auto reading = read_sample();
    if (!reading) {
        report_.write("port_error=state_read_failed\n");
        return SetupResult::Failed;
    }
    const auto result = classify(reading->state, reading->video_connected);
    if (result == SetupResult::LinkTraining) return result;
    if (reading->state != initial) {
        report_.write("port_error=attachment_changed\n");
        return SetupResult::Failed;
    }
    return result;
}

SetupResult UsbCController::reconnect_adapter(unsigned settle_ms) {
    // Even an unsuccessful ioctl may reach the controller. Always request normal
    // mode before reporting or returning; only that recovery request is retried.
    const int detect = set_mode(Mode::DetectOnly);
    const int detect_error = detect != 0 ? errno : 0;
    const bool waited = detect == 0 && delay_ms(settle_ms);
    int normal = set_mode(Mode::Normal);
    const int normal_error = normal != 0 ? errno : 0;
    bool retried = normal != 0;
    if (retried) {
        (void)delay_ms(SampleIntervalMs);
        normal = set_mode(Mode::Normal);
    }

    unsigned last_mode = 0;
    bool verified = false;
    for (unsigned sample = 0; sample < NormalModeSamples; ++sample) {
        (void)delay_ms(SampleIntervalMs);
        const auto observed = read_mode();
        if (!observed) continue;
        last_mode = static_cast<unsigned>(*observed);
        if (*observed == Mode::Normal) {
            verified = true;
            break;
        }
        if (*observed == Mode::DetectOnly && sample >= 3 && sample < NormalModeSamples - 1 && !retried) {
            retried = true;
            normal = set_mode(Mode::Normal);
        }
    }
    report_.write("request=detect mode=3 rc=%d errno=%d waited=%d settle_ms=%u\n",
                  detect, detect_error, waited, settle_ms);
    report_.write("request=normal mode=5 rc=%d first_errno=%d retried=%d\n", normal, normal_error, retried);
    report_.write("verified_normal=%d last_mode=%u\n", verified, last_mode);
    if (!verified) return SetupResult::NormalModeUnconfirmed;
    return detect != 0 || normal != 0 || !waited ? SetupResult::Failed : SetupResult::AdapterAttached;
}

SetupResult UsbCController::prepare(const SupportedDevices& devices,
                                    const config::RuntimeOptions& options) {
    PortState initial{};
    auto result = observe_port(initial, Observation::BeforeRegistration);
    if (result == SetupResult::LinkTraining) report_.write("setup=link_starting no_write=1\n");
    if (result != SetupResult::AdapterAttached && result != SetupResult::EmptyPort) return result;
    report_.write("setup=%s\n", result == SetupResult::EmptyPort ? "empty" : "attached");

    const auto checked = recheck_before_write(initial);
    if (checked != result) return checked;
    SupportedDevices request = devices;
    const int status = ioctl(controller_.get(), SetSupportedDevices, &request);
    const int error = status != 0 ? errno : 0;
    report_.write("list_request=%d errno=%d readback=unavailable\n", status, error);
    if (status != 0) return SetupResult::Failed;

    // Give registration four seconds to start negotiation itself. A new or
    // training link must be left alone rather than interrupted by a mode cycle.
    if (result == SetupResult::AdapterAttached)
        result = observe_port(initial, Observation::AfterRegistration);
    if (result != SetupResult::AdapterAttached) return result;
    result = recheck_before_write(initial);
    return result == SetupResult::AdapterAttached
               ? reconnect_adapter(options.reconnect_settle_ms)
               : result;
}

SetupResult UsbCController::configure(const SupportedDevices& devices,
                                      const config::RuntimeOptions& options) {
#ifdef PS5_USBC_DIAGNOSTIC_ONLY
    static_cast<void>(devices);
    static_cast<void>(options);
    report_.write("setup=blocked_by_diagnostic_build\n");
    return SetupResult::Failed;
#else
    if (!known_controller(report_, options.allow_unverified_controller)) {
        report_.write("setup=unsupported_controller\n");
        return SetupResult::Failed;
    }
    if (!startup_allows_configuration(report_)) {
        report_.write("setup=history_unavailable_or_unsafe\n");
        return SetupResult::Failed;
    }
    auto result = open_devices() ? prepare(devices, options) : SetupResult::Failed;
    const bool av_closed = av_control_.close();
    const bool controller_closed = controller_.close();
    if ((!av_closed || !controller_closed) && result != SetupResult::NormalModeUnconfirmed)
        result = SetupResult::Failed;
    return result;
#endif
}

} // namespace usbc::controller
