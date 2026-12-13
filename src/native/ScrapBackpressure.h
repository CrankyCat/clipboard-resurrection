// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

namespace Clipboard::PerformanceBatch
{
    // Aggregate VM pressure, not an acknowledgement from individual listeners.
    // Reserve bounded headroom over a fixed pre-job baseline. Absolute floors
    // tolerate ordinary background activity even if the first sample is quiet.
    // Never learn a larger baseline from callbacks produced by this job.
    inline constexpr std::uint32_t kScrapStackCeiling = 512;
    inline constexpr std::uint32_t kScrapStackAllowance = 64;
    inline constexpr std::uint32_t kScrapResumeAllowance = 32;
    inline constexpr std::uint32_t kScrapPauseFloor = 128;
    inline constexpr std::uint32_t kScrapResumeFloor = 64;
    inline constexpr std::uint64_t kScrapQuietMs = 500;
    inline constexpr std::uint64_t kScrapFinalQuietMs = 5000;
    inline constexpr std::uint64_t kScrapObservationGapMs = 1000;
    inline constexpr std::uint64_t kScrapPressureTimeoutMs = 120000;
    inline constexpr std::uint64_t kScrapWaitReportMs = 10000;

    static_assert(kScrapResumeFloor < kScrapPauseFloor && kScrapPauseFloor < kScrapStackCeiling);
    static_assert(kScrapResumeAllowance < kScrapStackAllowance);

    enum class ScrapAdmission { Wait, Submit, Complete, TimedOut };

    class ScrapBackpressure
    {
    public:
        ScrapAdmission Observe(std::optional<std::uint32_t> stacks, bool submittedAll, std::uint64_t now)
        {
            const bool gap = lastObservation && now - *lastObservation > kScrapObservationGapMs;
            lastObservation = now;
            if (gap) { quietSince.reset(); }
            if (!stacks) {
                paused = true;
                quietSince.reset();
                return Wait(now);
            }
            peak = std::max(peak, *stacks);
            if (!baseline) {
                if (*stacks > kScrapStackCeiling - kScrapStackAllowance) { return Wait(now); }
                baseline = *stacks;
            }
            // A running minimum made build 132 wait minutes for 16 stacks to
            // fall to 14. Keep the anchor fixed, and never expand either limit
            // to hide an accumulating backlog. The ceiling bounds admission;
            // callbacks from an already admitted slice can still overshoot it.
            if (*stacks >= PauseLimit() || submittedAll) { paused = true; }
            if (!paused) { return ScrapAdmission::Submit; }

            if (*stacks > ResumeLimit()) {
                quietSince.reset();
            } else {
                if (!quietSince) { quietSince = now; }
                const auto quietMs = submittedAll ? kScrapFinalQuietMs : kScrapQuietMs;
                if (now - *quietSince >= quietMs &&
                    (!lastDispatch || now - *lastDispatch >= quietMs)) {
                    waitSince.reset();
                    paused = false;
                    return submittedAll ? ScrapAdmission::Complete : ScrapAdmission::Submit;
                }
            }
            return Wait(now);
        }

        void Dispatched(std::uint64_t now)
        {
            lastDispatch = now;
            quietSince.reset();
            waitSince.reset();
        }

        std::uint32_t Baseline() const { return baseline.value_or(0); }
        std::uint32_t Peak() const { return peak; }
        std::uint32_t PauseLimit() const
        {
            return std::min(kScrapStackCeiling, std::max(kScrapPauseFloor, Baseline() + kScrapStackAllowance));
        }
        std::uint32_t ResumeLimit() const
        {
            return std::min(PauseLimit() - 1, std::max(kScrapResumeFloor, Baseline() + kScrapResumeAllowance));
        }

    private:
        ScrapAdmission Wait(std::uint64_t now)
        {
            if (!waitSince) { waitSince = now; }
            return now - *waitSince >= kScrapPressureTimeoutMs ? ScrapAdmission::TimedOut : ScrapAdmission::Wait;
        }

        std::optional<std::uint32_t> baseline;
        std::optional<std::uint64_t> quietSince, waitSince, lastDispatch, lastObservation;
        std::uint32_t peak{};
        bool paused{ true };
    };
}
