#pragma once

#include "core/report.hpp"

#include <cstdint>

namespace usbc::display {

// Logs a concise summary of EDID block 0 (manufacturer PNP ID, product code,
// preferred detailed timing, extension count, checksum) and optionally a hex
// dump so users can contribute new XR glasses profiles.
inline void log_edid_summary(Report& report, const uint8_t edid[128], uint8_t block_count,
                             bool include_hex) {
    const uint16_t mfg_raw = static_cast<uint16_t>((edid[8] << 8) | edid[9]);
    char pnp[4]{
        static_cast<char>(((mfg_raw >> 10) & 0x1f) + 'A' - 1),
        static_cast<char>(((mfg_raw >> 5) & 0x1f) + 'A' - 1),
        static_cast<char>((mfg_raw & 0x1f) + 'A' - 1),
        '\0',
    };
    for (int i = 0; i < 3; ++i) {
        if (pnp[i] < 'A' || pnp[i] > 'Z') pnp[i] = '?';
    }
    const uint16_t product_code = static_cast<uint16_t>(edid[10] | (edid[11] << 8));
    unsigned checksum = 0;
    for (unsigned i = 0; i < 128; ++i) checksum += edid[i];
    const bool checksum_ok = (checksum & 0xffU) == 0;

    // Parse first Detailed Timing Descriptor (bytes 54..71) if present.
    const uint16_t pixel_clock_10khz = static_cast<uint16_t>(edid[54] | (edid[55] << 8));
    unsigned width = 0;
    unsigned height = 0;
    unsigned hz = 0;
    if (pixel_clock_10khz != 0) {
        const unsigned h_active = edid[56] | ((edid[58] & 0xf0U) << 4);
        const unsigned h_blank = edid[57] | ((edid[58] & 0x0fU) << 8);
        const unsigned v_active = edid[59] | ((edid[61] & 0xf0U) << 4);
        const unsigned v_blank = edid[60] | ((edid[61] & 0x0fU) << 8);
        const unsigned h_total = h_active + h_blank;
        const unsigned v_total = v_active + v_blank;
        width = h_active;
        height = v_active;
        if (h_total > 0 && v_total > 0) {
            const uint64_t pixel_hz = static_cast<uint64_t>(pixel_clock_10khz) * 10000ULL;
            const uint64_t frame_pixels = static_cast<uint64_t>(h_total) * v_total;
            hz = static_cast<unsigned>((pixel_hz + frame_pixels / 2) / frame_pixels);
        }
    }

    report.write("edid_summary pnp=%s product=0x%04x blocks=%u ext=%u checksum_ok=%d "
                 "pref=%ux%u@%uHz\n",
                 pnp, product_code, block_count, edid[126], checksum_ok ? 1 : 0,
                 width, height, hz);

    if (include_hex) {
        for (unsigned row = 0; row < 128; row += 16) {
            report.write("edid_hex_%02x=%02x%02x%02x%02x%02x%02x%02x%02x"
                         "%02x%02x%02x%02x%02x%02x%02x%02x\n",
                         row,
                         edid[row + 0], edid[row + 1], edid[row + 2], edid[row + 3],
                         edid[row + 4], edid[row + 5], edid[row + 6], edid[row + 7],
                         edid[row + 8], edid[row + 9], edid[row + 10], edid[row + 11],
                         edid[row + 12], edid[row + 13], edid[row + 14], edid[row + 15]);
        }
    }
}

} // namespace usbc::display
