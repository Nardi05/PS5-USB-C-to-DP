#pragma once

#include "config/xr_profiles.hpp"
#include "core/report.hpp"
#include "types.hpp"

#include <optional>
#include <string_view>

namespace usbc::config {

class DeviceConfiguration {
public:
    // An absent path selects the built-in default profile group (onn + major XR
    // glasses brands). An existing configuration replaces those entries while
    // retaining the three Sony reference entries. On failure, devices and
    // options are unchanged and the report explains the problem.
    static bool load(Report& report, std::optional<std::string_view> path,
                     SupportedDevices& devices, RuntimeOptions& options);
};

} // namespace usbc::config
