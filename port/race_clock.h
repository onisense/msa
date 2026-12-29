#pragma once
#include <cstdint>
#include "menu_clock.h"

namespace msa {
/* The timing object converts integer microseconds into a single-precision
 * delta. Live race telemetry showed both 33333 us and 33331 us; leave all
 * distinct scripted time steps, including zero/slow motion, untouched. */
constexpr bool race_nominal_delta(double dt)
{
    return dt >= 0.033329 && dt <= 0.033337;
}
/* Race physics retains its original step at slow frame rates, across gaps
 * or object changes, and for all non-nominal guest steps. Adjust only a
 * sustained run of regular fast frames in the known race state. */
struct RaceClock {
    uint32_t object = 0, flip = 0;
    int64_t previous_ns = 0;
    unsigned fast_frames = 0;

    double step(uint32_t current, uint32_t current_flip, double raw, int64_t now_ns)
    {
        const bool regular = current != 0 && object == current &&
            current_flip == flip + 1u && now_ns > previous_ns;
        const auto elapsed = regular
            ? (static_cast<double>(now_ns) - static_cast<double>(previous_ns)) * 1e-9 : 0.0;
        object = race_nominal_delta(raw) ? current : 0;
        flip = current_flip;
        previous_ns = now_ns;
        if (!object || !regular || elapsed < 0.003 || elapsed > 0.032) {
            fast_frames = 0;
            return raw;
        }
        if (fast_frames < 3) ++fast_frames;
        return fast_frames >= 3 && elapsed < raw ? elapsed : raw;
    }
};
} // namespace msa
