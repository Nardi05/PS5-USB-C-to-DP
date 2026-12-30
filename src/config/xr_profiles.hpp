#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace usbc::config {

struct XrProfile {
    const char* id;
    const char* label;
    uint16_t vendor_id;
    uint16_t product_min;
    uint16_t product_max;
    uint32_t flags;
    unsigned connected_timeout_s;
    unsigned reconnect_settle_ms;
    unsigned training_grace_s;
};

struct RuntimeOptions {
    bool diagnostic_only = false;
    bool dump_edid = false;
    bool allow_unverified_controller = false;
    unsigned connected_timeout_s = 30;
    unsigned reconnect_settle_ms = 1000;
    unsigned training_grace_s = 10;

    void merge_timings(const XrProfile& profile) noexcept {
        if (profile.connected_timeout_s > connected_timeout_s)
            connected_timeout_s = profile.connected_timeout_s;
        if (profile.reconnect_settle_ms > reconnect_settle_ms)
            reconnect_settle_ms = profile.reconnect_settle_ms;
        if (profile.training_grace_s > training_grace_s)
            training_grace_s = profile.training_grace_s;
    }
};

// Look up a single named profile (e.g. "rayneo", "xreal", "viture", "rokid", "onn").
const XrProfile* find_profile(std::string_view id) noexcept;

// Expand a preset or single profile name into up to max_out entries.
// Returns the number of profiles written, or 0 if name is unknown.
size_t resolve_profile_group(std::string_view name, const XrProfile** out, size_t max_out) noexcept;

} // namespace usbc::config
