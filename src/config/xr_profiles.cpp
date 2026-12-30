#include "config/xr_profiles.hpp"

#include <iterator>

namespace usbc::config {
namespace {

// Data-driven XR glasses and USB-C DP adapter profile table.
// Each entry uses USB-PD vendor/product ID ranges matching the EMC wire format.
// XR glasses with onboard MCUs and micro-OLED panels typically need a slightly
// longer reconnect settle window and link-training grace period than passive
// USB-C to DisplayPort adapters.
constexpr XrProfile BuiltinProfiles[]{
    // Upstream default adapter
    {"onn", "onn 7-port USB-C adapter", 0x057e, 0x2003, 0x2003, 0, 30, 1000, 10},

    // Primary XR glasses brands (wildcard PID range covers all revisions)
    {"rayneo", "RayNeo Air series XR glasses (TCL)", 0x1bbb, 0x0000, 0xffff, 0, 45, 1500, 15},
    {"rayneo-gt", "RayNeo GT series XR glasses", 0x3941, 0x0000, 0xffff, 0, 45, 1500, 15},
    {"xreal", "XREAL XR glasses", 0x3318, 0x0000, 0xffff, 0, 45, 1500, 15},
    {"viture", "VITURE XR glasses", 0x35ca, 0x0000, 0xffff, 0, 45, 1500, 15},
    {"rokid", "Rokid XR glasses", 0x04d2, 0x0000, 0xffff, 0, 45, 1500, 15},

    // Common USB-C PD / DP Alt Mode bridge chip vendors (from ps5-linux-patches)
    {"bridge-via", "VIA Labs USB-C PD bridge", 0x2109, 0x0000, 0xffff, 0, 35, 1250, 12},
    {"bridge-realtek", "Realtek USB-C PD bridge", 0x0bda, 0x0000, 0xffff, 0, 35, 1250, 12},
    {"bridge-analogix", "Analogix USB-C DP bridge", 0x1f29, 0x0000, 0xffff, 0, 35, 1250, 12},
    {"bridge-cypress", "Cypress/Infineon USB-C PD bridge", 0x04b4, 0x0000, 0xffff, 0, 35, 1250, 12},
    {"bridge-ti", "Texas Instruments USB-C PD bridge", 0x0451, 0x0000, 0xffff, 0, 35, 1250, 12},
    {"bridge-ite", "ITE Tech USB-C PD bridge", 0x048d, 0x0000, 0xffff, 0, 35, 1250, 12},
};

size_t append_named(const char* const* names, size_t count, const XrProfile** out, size_t max_out) noexcept {
    size_t written = 0;
    for (size_t i = 0; i < count && written < max_out; ++i) {
        if (const auto* profile = find_profile(names[i])) {
            out[written++] = profile;
        }
    }
    return written;
}

} // namespace

const XrProfile* find_profile(std::string_view id) noexcept {
    for (const auto& profile : BuiltinProfiles) {
        if (id == profile.id) return &profile;
    }
    return nullptr;
}

size_t resolve_profile_group(std::string_view name, const XrProfile** out, size_t max_out) noexcept {
    if (max_out == 0) return 0;

    if (name == "default") {
        // Fits in the 5 custom slots alongside the 3 Sony reference entries.
        static constexpr const char* DefaultGroup[] = {
            "onn", "rayneo", "xreal", "viture", "rokid",
        };
        return append_named(DefaultGroup, std::size(DefaultGroup), out, max_out);
    }

    if (name == "xr-all") {
        static constexpr const char* XrAllGroup[] = {
            "rayneo", "rayneo-gt", "xreal", "viture", "rokid",
        };
        return append_named(XrAllGroup, std::size(XrAllGroup), out, max_out);
    }

    if (name == "rayneo-all") {
        static constexpr const char* RayNeoGroup[] = {
            "rayneo", "rayneo-gt", "bridge-analogix", "bridge-realtek", "bridge-via",
        };
        return append_named(RayNeoGroup, std::size(RayNeoGroup), out, max_out);
    }

    if (const auto* single = find_profile(name)) {
        out[0] = single;
        return 1;
    }
    return 0;
}

} // namespace usbc::config
