#include "config/device_configuration.hpp"

#include "core/file_descriptor.hpp"

#include <array>
#include <cerrno>
#include <charconv>
#include <string_view>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace usbc::config {
namespace {

constexpr size_t MaxConfigBytes = 4096;
constexpr unsigned ReferenceDeviceCount = 3;
constexpr unsigned MaxCustomDevices = 5;

// Reference entries from ps5-linux/ps5-linux-patches at 9bad84f9.
// This replaces the controller's list; its original entries cannot be read back.
constexpr SupportedDevices ReferenceDevices{
    .count = ReferenceDeviceCount,
    .entries = {
        {0x054c, 0x0cde, 0x0cde, 0, 2},
        {0x054c, 0x0d6b, 0x0d75, 0, 0},
        {0x05e3, 0x0000, 0xffff, 0, 0},
    },
};

bool read_configuration(Report& report, std::string_view path,
                        std::array<char, MaxConfigBytes + 1>& buffer,
                        std::string_view& text) {
    FileDescriptor file(::open(path.data(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    if (!file.valid()) {
        report.write("config_error=open path=%.*s errno=%d\n",
                     static_cast<int>(path.size()), path.data(), errno);
        return false;
    }

    struct stat status{};
    if (::fstat(file.get(), &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_size <= 0 || status.st_size > static_cast<off_t>(MaxConfigBytes)) {
        report.write("config_error=expected_regular_file bytes=1..%zu\n", MaxConfigBytes);
        return false;
    }

    size_t length = 0;
    while (length < buffer.size()) {
        const ssize_t received = ::read(file.get(), buffer.data() + length,
                                        buffer.size() - length);
        if (received < 0) {
            if (errno == EINTR) continue;
            report.write("config_error=read errno=%d\n", errno);
            return false;
        }
        if (received == 0) break;
        length += static_cast<size_t>(received);
    }

    // The extra byte detects growth beyond the limit. Reading to EOF also
    // catches a file that shrank or grew after the initial size check.
    if (length != static_cast<size_t>(status.st_size)) {
        report.write("config_error=file_size_changed\n");
        return false;
    }
    if (!file.close()) {
        report.write("config_error=close errno=%d\n", errno);
        return false;
    }

    text = {buffer.data(), length};
    if (text.find('\0') != std::string_view::npos) {
        report.write("config_error=embedded_null\n");
        return false;
    }
    return true;
}

std::string_view trim_whitespace(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r");
    if (first == std::string_view::npos) return {};
    const auto last = text.find_last_not_of(" \t\r");
    return text.substr(first, last - first + 1);
}

std::string_view trim_line(std::string_view line) {
    line = line.substr(0, line.find('#'));
    return trim_whitespace(line);
}

bool parse_hex_id(std::string_view text, uint16_t& id) {
    if (text.size() != 4 || text.starts_with("0x") || text.starts_with("0X")) return false;
    unsigned value = 0;
    const auto [parsed, error] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
    if (error != std::errc{} || parsed != text.data() + text.size()) return false;
    id = static_cast<uint16_t>(value);
    return true;
}

bool parse_uint(std::string_view text, unsigned& out) {
    if (text.empty()) return false;
    unsigned value = 0;
    const auto [parsed, error] = std::from_chars(text.data(), text.data() + text.size(), value, 10);
    if (error != std::errc{} || parsed != text.data() + text.size()) return false;
    out = value;
    return true;
}

bool add_entry(Report& report, uint16_t vendor, uint16_t product_min, uint16_t product_max,
               uint32_t flags, unsigned line_number, SupportedDevices& devices,
               bool allow_duplicate_skip) {
    if (vendor == 0 || vendor == 0xffff || product_min > product_max || flags > 3) {
        report.write("config_error=invalid_id line=%u\n", line_number);
        return false;
    }
    for (unsigned index = 0; index < devices.count; ++index) {
        const auto& existing = devices.entries[index];
        if (existing.vendor_id == vendor &&
            product_min >= existing.product_min && product_max <= existing.product_max) {
            if (allow_duplicate_skip) return true;
            report.write("config_error=already_covered line=%u adapter=%04x:%04x-%04x\n",
                         line_number, vendor, product_min, product_max);
            return false;
        }
    }
    if (devices.count == ReferenceDeviceCount + MaxCustomDevices) {
        report.write("config_error=too_many_adapters line=%u maximum=%u\n",
                     line_number, MaxCustomDevices);
        return false;
    }
    devices.entries[devices.count++] = {vendor, product_min, product_max, 0, flags};
    if (product_min == product_max) {
        report.write("configured_adapter=%04x:%04x flags=%u\n", vendor, product_min, flags);
    } else {
        report.write("configured_adapter=%04x:%04x-%04x flags=%u\n",
                     vendor, product_min, product_max, flags);
    }
    return true;
}

bool apply_profile_group(Report& report, std::string_view name, unsigned line_number,
                         SupportedDevices& devices, RuntimeOptions& options) {
    const XrProfile* matched[MaxCustomDevices]{};
    const size_t count = resolve_profile_group(name, matched, MaxCustomDevices);
    if (count == 0) {
        report.write("config_error=unknown_profile line=%u profile=%.*s\n",
                     line_number, static_cast<int>(name.size()), name.data());
        return false;
    }
    report.write("configured_profile=%.*s entries=%zu\n",
                 static_cast<int>(name.size()), name.data(), count);
    for (size_t i = 0; i < count; ++i) {
        const auto& p = *matched[i];
        if (!add_entry(report, p.vendor_id, p.product_min, p.product_max, p.flags,
                       line_number, devices, true)) {
            return false;
        }
        options.merge_timings(p);
    }
    return true;
}

bool parse_directive(Report& report, std::string_view line, unsigned line_number,
                     SupportedDevices& devices, RuntimeOptions& options) {
    const auto eq = line.find('=');
    const auto key = trim_whitespace(line.substr(0, eq));
    const auto value = trim_whitespace(line.substr(eq + 1));

    if (key == "profile") {
        return apply_profile_group(report, value, line_number, devices, options);
    }
    if (key == "mode") {
        if (value == "diagnostic") {
            options.diagnostic_only = true;
            report.write("configured_option=mode:diagnostic\n");
            return true;
        }
        if (value == "normal") {
            options.diagnostic_only = false;
            return true;
        }
        report.write("config_error=invalid_mode line=%u\n", line_number);
        return false;
    }
    if (key == "dump_edid") {
        unsigned flag = 0;
        if (!parse_uint(value, flag) || flag > 1) {
            report.write("config_error=invalid_bool line=%u key=dump_edid\n", line_number);
            return false;
        }
        options.dump_edid = (flag == 1);
        report.write("configured_option=dump_edid:%u\n", flag);
        return true;
    }
    if (key == "allow_unverified_controller") {
        unsigned flag = 0;
        if (!parse_uint(value, flag) || flag > 1) {
            report.write("config_error=invalid_bool line=%u key=allow_unverified_controller\n",
                         line_number);
            return false;
        }
        options.allow_unverified_controller = (flag == 1);
        report.write("configured_option=allow_unverified_controller:%u\n", flag);
        return true;
    }

    report.write("config_error=unknown_directive line=%u key=%.*s\n",
                 line_number, static_cast<int>(key.size()), key.data());
    return false;
}

bool add_adapter(Report& report, std::string_view line, unsigned line_number,
                 SupportedDevices& devices) {
    // Format:
    //   VID:PID [flags=0..3]
    //   VID:PIDMIN-PIDMAX [flags=0..3]
    //   VID:* [flags=0..3]
    const auto sep = line.find_first_of(" \t");
    const auto id_spec = sep == std::string_view::npos ? line : line.substr(0, sep);
    const auto extra = sep == std::string_view::npos ? std::string_view{} : trim_whitespace(line.substr(sep + 1));

    unsigned flags = 0;
    if (!extra.empty()) {
        if (!extra.starts_with("flags=") || !parse_uint(extra.substr(6), flags) || flags > 3) {
            report.write("config_error=invalid_adapter_flags line=%u\n", line_number);
            return false;
        }
    }

    const auto colon = id_spec.find(':');
    if (colon != 4) {
        report.write("config_error=expected_VID:PID line=%u\n", line_number);
        return false;
    }

    uint16_t vendor = 0;
    if (!parse_hex_id(id_spec.substr(0, 4), vendor)) {
        report.write("config_error=invalid_id line=%u\n", line_number);
        return false;
    }

    const auto pid_spec = id_spec.substr(5);
    uint16_t product_min = 0;
    uint16_t product_max = 0;
    if (pid_spec == "*") {
        product_min = 0x0000;
        product_max = 0xffff;
    } else if (pid_spec.size() == 4) {
        if (!parse_hex_id(pid_spec, product_min)) {
            report.write("config_error=invalid_id line=%u\n", line_number);
            return false;
        }
        product_max = product_min;
    } else if (pid_spec.size() == 9 && pid_spec[4] == '-') {
        if (!parse_hex_id(pid_spec.substr(0, 4), product_min) ||
            !parse_hex_id(pid_spec.substr(5, 4), product_max)) {
            report.write("config_error=invalid_id line=%u\n", line_number);
            return false;
        }
    } else {
        report.write("config_error=expected_VID:PID line=%u\n", line_number);
        return false;
    }

    return add_entry(report, vendor, product_min, product_max, flags, line_number, devices, false);
}

} // namespace

bool DeviceConfiguration::load(Report& report, std::optional<std::string_view> path,
                               SupportedDevices& devices, RuntimeOptions& options) {
    auto configured = ReferenceDevices;
    RuntimeOptions parsed_options{};
    if (!path) {
        report.write("configuration=builtin profile=default\n");
        if (!apply_profile_group(report, "default", 0, configured, parsed_options)) return false;
        devices = configured;
        options = parsed_options;
        return true;
    }

    std::array<char, MaxConfigBytes + 1> buffer{};
    std::string_view text;
    if (!read_configuration(report, *path, buffer, text)) return false;

    unsigned line_number = 0;
    while (!text.empty()) {
        const auto newline = text.find('\n');
        const auto line = trim_line(text.substr(0, newline));
        ++line_number;
        if (!line.empty()) {
            const auto eq = line.find('=');
            const auto colon = line.find(':');
            const bool is_directive = eq != std::string_view::npos &&
                                      (colon == std::string_view::npos || eq < colon);
            if (is_directive) {
                if (!parse_directive(report, line, line_number, configured, parsed_options))
                    return false;
            } else {
                if (!add_adapter(report, line, line_number, configured)) return false;
            }
        }
        if (newline == std::string_view::npos) break;
        text.remove_prefix(newline + 1);
    }

    // In diagnostic-only mode, a config file containing only options (e.g.
    // mode=diagnostic) is valid without requiring custom adapter IDs.
    if (configured.count == ReferenceDeviceCount && !parsed_options.diagnostic_only) {
        report.write("config_error=no_adapters\n");
        return false;
    }
    devices = configured;
    options = parsed_options;
    return true;
}

} // namespace usbc::config
