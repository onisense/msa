#pragma once
#include <cstdint>

namespace msa {
constexpr double menu_original_dt = static_cast<double>(0.033333f);

struct MenuClock {
    uint32_t object = 0;
    int64_t previous_ns = 0;
    bool primed = false;

    double step(uint32_t current, double raw, int64_t now_ns)
    {
        if (!current || raw != menu_original_dt) {
            primed = false;
            return raw;
        }
        const bool same = primed && object == current;
        const auto old_ns = previous_ns;
        object = current;
        previous_ns = now_ns;
        primed = true;
        if (!same || now_ns <= old_ns) return raw;
        const double elapsed = (static_cast<double>(now_ns) - static_cast<double>(old_ns)) * 1e-9;
        return elapsed > 0.0 && elapsed < raw ? elapsed : raw;
    }
};
} // namespace msa
