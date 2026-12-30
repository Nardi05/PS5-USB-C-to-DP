#pragma once

#include <cstdint>

namespace usbc::controller {

struct EmcVersion {
    uint32_t major{};
    uint32_t minor{};
    uint32_t branch{};
    uint32_t revision{};
    uint32_t modify{};
    uint32_t edition{};

    bool operator==(const EmcVersion&) const = default;
};

struct ControllerProfile {
    const char* name;
    EmcVersion emc_version;
    bool verified;
};

// Known EMC firmware tuples. Unverified entries are logged clearly and require
// either diagnostic verification on hardware or explicit opt-in via config.
inline constexpr ControllerProfile KnownControllers[]{
    {"ps5_fat_1160", {1, 24, 4, 9182, 32, 69}, true},
    {"ps5_pro_1423", {1, 30, 0, 9293, 32, 69}, false},
};

inline const ControllerProfile* match_controller_profile(const EmcVersion& version) noexcept {
    for (const auto& profile : KnownControllers) {
        if (profile.emc_version == version) return &profile;
    }
    return nullptr;
}

} // namespace usbc::controller
