// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "PerformanceBatchState.h"
#include "ScrapBackpressure.h"
#include <algorithm>
#include <array>

template<class Check> void CheckScrapBackpressure(Check&& check)
{
    using namespace Clipboard::PerformanceBatch;
    using enum ScrapAdmission;
    {
        ScrapBackpressure gate;
        check(gate.Observe(20, false, 0) == Wait && gate.Observe(20, false, 400) == Wait,
            "destruction waits for initial quiet observations");
        check(gate.Observe(20, false, 500) == Submit, "quiet baseline admits a slice");
        check(gate.PauseLimit() == 128 && gate.ResumeLimit() == 64,
            "quiet startup uses bounded background-tolerant floors");
        gate.Dispatched(500);
        check(gate.Observe(127, false, 600) == Submit, "small pressure growth can use bounded headroom");
        gate.Dispatched(600);
        check(gate.Observe(128, false, 700) == Wait, "outstanding work at the allowance stops admission");
        check(gate.Observe(200, false, 800) == Wait && gate.Baseline() == 20,
            "a growing backlog cannot ratchet up the baseline");
        check(gate.Observe(65, false, 850) == Wait, "hysteresis withholds work above the resume threshold");
        check(gate.Observe(64, false, 900) == Wait && gate.Observe(64, false, 1300) == Wait,
            "pressure must remain below the resume threshold before resuming");
        check(gate.Observe(64, false, 1400) == Submit, "quiet low-water observations resume admission");
        gate.Dispatched(1400);
        check(gate.Observe(64, true, 1500) == Wait, "last native return does not complete Destroy");
        check(gate.Observe(65, true, 1900) == Wait, "late work resets final quiet period");
        bool waited = true;
        for (std::uint64_t now = 2000; now < 7000; now += 100) {
            waited &= gate.Observe(20, true, now) == Wait;
        }
        check(waited && gate.Observe(20, true, 7000) == Complete,
            "final completion requires five fresh quiet seconds after the last burst");
        check(gate.Peak() == 200, "pressure diagnostics retain the peak");
    }
    {
        ScrapBackpressure gate;
        check(gate.Observe(14588, false, 0) == Wait && gate.Observe(1000, false, 1000) == Wait,
            "an already overloaded VM cannot establish an inflated baseline");
        check(gate.Observe(1000, false, kScrapPressureTimeoutMs) == TimedOut,
            "persistent pressure stops incomplete without dispatching more work");
    }
    {
        ScrapBackpressure gate;
        gate.Observe(20, false, 0);
        check(gate.Observe(20, false, 500) == Submit, "unavailable-sample fixture begins ready");
        check(gate.Observe(std::nullopt, false, 600) == Wait, "busy lock or missing VM fails closed");
        check(gate.Observe(20, false, 700) == Wait && gate.Observe(20, false, 1200) == Submit,
            "missing samples invalidate quiet evidence instead of reusing stale pressure");
        gate.Dispatched(1200);
        gate.Observe(20, true, 1300);
        check(gate.Observe(20, true, 5000) == Wait, "an unobserved interval is not a quiet final drain");
        for (std::uint64_t now = 5500; now < 10000; now += 500) { gate.Observe(20, true, now); }
        check(gate.Observe(20, true, 10000) == Complete, "fresh observations can complete after a gap");
    }
    {
        ScrapBackpressure gate;
        gate.Observe(100, false, 0);
        gate.Observe(100, false, 500);
        gate.Dispatched(500);
        check(gate.Observe(10, false, 600) == Submit && gate.Baseline() == 100,
            "a transient quieter sample cannot collapse the pre-job anchor");
        check(gate.Observe(164, false, 700) == Wait && gate.PauseLimit() == 164,
            "a fixed baseline still stops growing pressure at its original bounded limit");
    }
    {
        // Build 132 accepted 15 as its baseline, lowered it to 10, and finally
        // timed out at 16 stacks. Sample these observed counts at normal polls;
        // this verifies admission policy, not counterfactual in-game timings.
        ScrapBackpressure gate;
        gate.Observe(15, false, 0);
        gate.Observe(11, false, 100);
        check(gate.Observe(11, false, 500) == Submit, "captured quiet-start counts admit work");
        std::uint64_t now = 600;
        for (const auto count : {77U, 13U, 81U, 15U, 67U, 15U, 72U, 10U, 16U}) {
            gate.Dispatched(now - 100);
            check(gate.Observe(count, false, now) == Submit,
                "captured moderate counts no longer cause a near-idle wait");
            now += 100;
        }
        check(gate.Baseline() == 15, "captured quiet dip does not lower the baseline to 10");
        gate.Dispatched(now);
        const auto finalStart = now + 100;
        bool waited = true;
        for (now = finalStart; now < finalStart + kScrapFinalQuietMs; now += 100) {
            waited &= gate.Observe(now % 300 ? 16U : 48U, true, now) == Wait;
        }
        check(waited && gate.Observe(16, true, now) == Complete,
            "normal background fluctuation permits final quiet instead of a two-minute timeout");
    }
    {
        ScrapBackpressure gate;
        check(gate.Observe(1000, false, 0) == Wait, "absolute overload prevents a baseline");
        gate.Observe(448, false, 100);
        check(gate.Observe(448, false, 600) == Submit && gate.PauseLimit() == 512 && gate.ResumeLimit() == 480,
            "largest admitted baseline reserves bounded headroom under the absolute ceiling");
        gate.Dispatched(600);
        check(gate.Observe(512, false, 700) == Wait && gate.Observe(511, false, 800) == Wait,
            "neither a high baseline nor falling just below the ceiling bypasses backpressure");
        check(gate.Observe(480, false, 900) == Wait && gate.Observe(480, false, 1400) == Submit,
            "high-background workload must free its reserved headroom to resume");
    }
    {
        ScrapBackpressure gate;
        check(gate.Observe(std::nullopt, false, 0) == Wait &&
            gate.Observe(std::nullopt, false, kScrapPressureTimeoutMs) == TimedOut,
            "permanently unavailable feedback never falls back to open-loop destruction");
    }
    {
        // 500 objects, 12 listeners each, callbacks delivered two polls later,
        // and a slow consumer completing one callback per 100 ms. This models
        // fan-out plus scheduler latency; a fixed two-target rate runs away.
        const auto replay = [](bool feedback, bool backgroundNoise) {
            ScrapBackpressure gate;
            Progress progress{ 500 };
            std::array<std::uint32_t, 3> delivery{};
            std::uint32_t outstanding{}, peak{}, completed{};
            bool finished{}, finishedWithBacklog{};
            for (std::uint64_t tick = 0; tick < 10000 && !finished; ++tick) {
                const auto slot = static_cast<std::size_t>(tick % delivery.size());
                outstanding += delivery[slot];
                delivery[slot] = 0;
                if (outstanding) { --outstanding; ++completed; }
                const auto background = backgroundNoise ? (tick % 3 == 0 ? 48U : 16U) : 20U;
                const auto admission = feedback ? gate.Observe(background + outstanding,
                    progress.cursor == progress.total, tick * 100) :
                    (progress.cursor == progress.total ? Complete : Submit);
                if (admission == Submit) {
                    VisitSlice(progress, true, [&](auto) {
                        ++progress.dispatched;
                        delivery[static_cast<std::size_t>((tick + 2) % delivery.size())] += 12;
                    }, [] { return 0U; });
                    gate.Dispatched(tick * 100);
                }
                peak = std::max(peak, outstanding);
                if (admission == Complete) {
                    finished = true;
                    finishedWithBacklog = completed != 6000;
                }
                if (admission == TimedOut) { break; }
            }
            return std::array<std::uint32_t, 5>{ peak, progress.dispatched, completed,
                static_cast<std::uint32_t>(finished), static_cast<std::uint32_t>(finishedWithBacklog) };
        };
        const auto old = replay(false, false), paced = replay(true, false), noisy = replay(true, true);
        check(old[0] > 5000 && old[4] == 1, "open-loop replay reproduces fan-out backlog and premature completion");
        check(paced[0] < 200 && paced[1] == 500 && paced[2] == 6000 && paced[3] == 1 && paced[4] == 0,
            "feedback replay limits observed pressure and drains the final callbacks without dropping targets");
        check(noisy[0] < 200 && noisy[1] == 500 && noisy[2] == 6000 && noisy[3] == 1 && noisy[4] == 0,
            "slow-consumer replay also completes amid persistent background-stack variation");
    }
    {
        ScrapBackpressure gate;
        Progress progress{ 500 };
        ScrapAdmission admission = Wait;
        for (std::uint64_t now = 0; now < 130000; now += 100) {
            // No callback ever completes. A plateau is not evidence of idle
            // background work and must never be learned as a larger baseline.
            admission = gate.Observe(20 + progress.dispatched * 12, false, now);
            if (admission == Submit) {
                VisitSlice(progress, true, [&](auto) { ++progress.dispatched; }, [] { return 0U; });
                gate.Dispatched(now);
            }
            if (admission == TimedOut) { break; }
        }
        check(admission == TimedOut && progress.dispatched == 10 && gate.Baseline() == 20 && gate.Peak() == 140,
            "stalled consumers stop at bounded outstanding work rather than causing baseline drift or runaway submissions");
    }
}
