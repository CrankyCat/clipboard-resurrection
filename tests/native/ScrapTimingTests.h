// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "ScrapTiming.h"
#include "PerformanceBatchState.h"
#include <vector>

template<class Check> void CheckScrapTiming(Check&& check)
{
    using namespace Clipboard::ScrapTiming;
    using enum Phase;
    {
        Duration value;
        for (const auto us : {8000U, 8001U, 16000U, 16001U, 33000U, 33001U, 50000U, 50001U}) { value.Add(us); }
        check(value.count == 8 && value.maximum == 50001 && value.total == 214004, "timing records preserve microseconds and maxima");
        check(value.over8ms == 7 && value.over16ms == 5 && value.over33ms == 3 && value.over50ms == 1,
            "slow-call counters use strict wall-time thresholds without rounding milliseconds first");
    }
    {
        Recorder disabled{ false };
        TargetSample sample; sample.totalUs = 1000000;
        disabled.Add(Queue, 1000000);
        disabled.Target(sample);
        check(Get(disabled.total, Queue).count == 0 && disabled.slowest.count == 0 && !disabled.ReportDue(900000, true),
            "disabled diagnostics cannot accumulate or request final output");
    }
    {
        Recorder record{ true };
        for (std::uint32_t row = 0; row < 20; ++row) {
            TargetSample sample; sample.row = row; sample.reference = 100 + row;
            sample.totalUs = row * 1000; sample.resolveUs = 100; sample.engineUs = row * 500;
            sample.succeeded = row != 19;
            record.Target(sample);
        }
        check(record.slowest.count == kSlowTargetCount && record.slowest.rows[0].row == 19 &&
            record.slowest.rows[7].row == 12 && !record.slowest.rows[0].succeeded,
            "bounded slowest-target storage preserves identity and failed-call outcome");
        check(Get(record.total, Target).count == 20 && Get(record.total, Resolve).total == 2000 &&
            Get(record.total, EngineScrap).total == 95000 && record.windowWorst.reference == 119,
            "nested phase totals are recorded independently rather than added into target time");
        check(!record.ReportDue(4999, false) && record.ReportDue(5000, false), "timing summaries are interval bounded");
        record.Reported(5100);
        check(Get(record.window, Target).count == 0 && Get(record.total, Target).count == 20 && record.slowest.count == 8,
            "window reset preserves lifetime metrics and slowest targets");
        check(!record.ReportDue(10099, false) && record.ReportDue(10100, false) && record.ReportDue(5200, true),
            "final diagnostics flush before the next interval without shortening subsequent periodic intervals");
        record.Add(Queue, 2000); record.Add(CoordinatorGap, 100000); record.Add(ThreadCPU, 0);
        check(Get(record.window, Queue).total == 2000 && Get(record.window, CoordinatorGap).total == 100000 &&
            Get(record.window, ThreadCPU).count == 1 && Get(record.window, Slice).count == 0,
            "queue delay, coordinator delay and available zero CPU samples are distinct from task wall time");
    }
    {
        std::uint64_t measured = 10;
        Measure scope{ &measured };
        scope.Finish();
        const auto once = measured;
        scope.Finish();
        check(measured == once, "explicit phase finish is idempotent before scope destruction");
        Recorder record{ true };
        TargetSample sample; sample.reference = 42;
        try { MeasureTarget target{ record, sample }; Measure phase{ &sample.engineUs }; throw 1; }
        catch (int) {}
        check(Get(record.total, Target).count == 1 && record.slowest.rows[0].reference == 42 && !record.slowest.rows[0].succeeded,
            "an exceptional target records timing and identity without claiming success");
    }
    {
        // Instrumentation observes the same row stream; it never feeds the
        // pressure policy, changes the per-slice bound or replays a target.
        const auto run = [](bool diagnostics) {
            Recorder record{ diagnostics };
            Clipboard::PerformanceBatch::Progress progress{ 35 };
            std::vector<std::uint32_t> rows;
            while (progress.cursor != progress.total) {
                Clipboard::PerformanceBatch::VisitSlice(progress, true, [&](auto row) {
                    TargetSample sample; sample.row = row; sample.totalUs = row * 100;
                    record.Target(sample); rows.push_back(row); ++progress.dispatched;
                }, [] { return 100U; });
            }
            return rows;
        };
        const auto enabled = run(true), disabled = run(false);
        check(enabled == disabled && enabled.size() == 35 && enabled.front() == 0 && enabled.back() == 34,
            "diagnostics preserve target ordering and eventual dispatch count across multiple slices");
    }
}
