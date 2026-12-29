/* MotorStorm 01.06: race state vtable 0x00FDDBC0 + 0x18 calls 0x001B2660.
 * It forwards FPR1 into the race update. Neither host present nor the
 * global PPU/RSX timebase is a substitute for the duration of this update. */
#include "ppu_recomp.h"
#include "race_clock.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" unsigned cellGcm_flip_request_count(void);
extern "C" void ppu_register_function(uint64_t addr, void (*fn)(ppu_context*));

static bool race_fix, race_trace;
extern "C" std::atomic<unsigned> g_race_updates;
std::atomic<unsigned> g_race_updates{0};     /* grows while a race goes on (wheel.cpp) */

static void race_update(ppu_context* ctx)
{
    g_race_updates.fetch_add(1, std::memory_order_relaxed);
    if (ctx->thread_id == 1 && (ctx->lr == 0x0058DC60u || ctx->lr == 0x0058DC34u)) {
        using Clock = std::chrono::steady_clock;
        const auto now = Clock::now();
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            now.time_since_epoch()).count();
        const uint32_t object = static_cast<uint32_t>(ctx->gpr[3]);
        const uint32_t flip = cellGcm_flip_request_count();
        const double raw = ctx->fpr[1];
        static thread_local msa::RaceClock pacing;
        /* 0x58DC34 forwards an aggregate scheduled interval, not the
         * ordinary one-update-per-render path; observe but don't change it. */
        if (race_fix && ctx->lr == 0x0058DC60u)
            ctx->fpr[1] = pacing.step(object, flip, raw, ns);
        else
            pacing = {};
        if (race_trace) {
            struct Trace {
                Clock::time_point start {};
                uint32_t object = 0, last_flip = 0;
                unsigned calls = 0, nominal = 0, adjusted = 0, duplicate = 0, gaps = 0,
                         scheduled = 0;
                double raw = 0, sim = 0;
            };
            static thread_local Trace trace;
            if (trace.start == Clock::time_point{} || object != trace.object) {
                trace = {};
                trace.start = now;
                trace.object = object;
            } else {
                ++trace.calls;
                trace.nominal += msa::race_nominal_delta(raw);
                trace.adjusted += raw != ctx->fpr[1];
                trace.duplicate += flip == trace.last_flip;
                trace.gaps += flip - trace.last_flip > 1u;
                trace.scheduled += ctx->lr == 0x0058DC34u;
                if (std::isfinite(raw)) trace.raw += raw;
                if (std::isfinite(ctx->fpr[1])) trace.sim += ctx->fpr[1];
                const double wall = std::chrono::duration<double>(now - trace.start).count();
                if (wall >= 2.0) {
                    std::fprintf(stderr,
                        "[race-rate] flip=%u calls=%u nominal=%u adjusted=%u duplicate=%u gap=%u scheduled=%u raw=%.6f sim=%.6f wall=%.6f\n",
                        flip, trace.calls, trace.nominal, trace.adjusted, trace.duplicate,
                        trace.gaps, trace.scheduled, trace.raw, trace.sim, wall);
                    trace = {};
                    trace.start = now;
                    trace.object = object;
                }
            }
            trace.last_flip = flip;
        }
    }
    func_001B2660(ctx);
}

extern "C" void port_register_race_clock(void)
{
    const char* fix = std::getenv("MSA_RACE_CLOCK");
    const char* trace = std::getenv("MSA_RACE_TRACE");
    race_fix = !fix || std::strcmp(fix, "1") == 0;
    race_trace = trace && std::strcmp(trace, "1") == 0;
    if (race_fix || race_trace || std::getenv("MSA_WHEEL")) ppu_register_function(0x001B2660u, race_update);
}
