// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace Clipboard::ScrapTiming
{
    using Clock = std::chrono::steady_clock;
    using Stamp = Clock::time_point;
    inline constexpr std::uint64_t kReportIntervalMs = 5000;
    inline constexpr std::size_t kSlowTargetCount = 8;

    inline std::uint64_t Microseconds(Stamp start, Stamp end = Clock::now()) noexcept
    {
        if (end <= start) { return 0; }
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(end - start).count());
    }

    // Wall durations overlap: Target includes Resolve and EngineScrap; Slice
    // includes both plus snapshot/pressure/release/pacing logs. Never sum them
    // as disjoint CPU work. Queue/coordinator delays are outside the task.
    enum class Phase : std::size_t
    {
        Queue, CoordinatorGap, Slice, ThreadCPU, Snapshot, Pressure,
        Target, Resolve, EngineScrap, TerminalLinks, Release, PacingLog, DiagnosticLog, Count
    };

    struct Duration
    {
        std::uint64_t count{}, total{}, maximum{}, over8ms{}, over16ms{}, over33ms{}, over50ms{};
        void Add(std::uint64_t us) noexcept
        {
            ++count;
            total += us;
            maximum = std::max(maximum, us);
            over8ms += us > 8000;
            over16ms += us > 16000;
            over33ms += us > 33000;
            over50ms += us > 50000;
        }
    };

    struct TargetSample
    {
        std::uint32_t row{}, reference{}, base{}, workshop{}, baseType{};
        bool succeeded{}, usedNearestWorkshop{};
        std::uint64_t totalUs{}, resolveUs{}, engineUs{};
    };

    struct SlowTargets
    {
        std::array<TargetSample, kSlowTargetCount> rows{};
        std::size_t count{};
        void Add(const TargetSample& sample) noexcept
        {
            std::size_t position{};
            while (position < count && rows[position].totalUs >= sample.totalUs) { ++position; }
            if (position == rows.size()) { return; }
            if (count < rows.size()) { ++count; }
            for (auto i = count - 1; i > position; --i) { rows[i] = rows[i - 1]; }
            rows[position] = sample;
        }
    };

    using Durations = std::array<Duration, static_cast<std::size_t>(Phase::Count)>;
    inline const Duration& Get(const Durations& values, Phase phase) noexcept
    {
        return values[static_cast<std::size_t>(phase)];
    }

    struct Recorder
    {
        explicit Recorder(bool active) : enabled(active) {}
        const bool enabled;
        Durations total{}, window{};
        SlowTargets slowest;
        TargetSample windowWorst{};
        std::uint64_t nextReportMs{ kReportIntervalMs };

        void Add(Phase phase, std::uint64_t us) noexcept
        {
            if (!enabled) { return; }
            const auto i = static_cast<std::size_t>(phase);
            total[i].Add(us);
            window[i].Add(us);
        }
        void Target(const TargetSample& sample) noexcept
        {
            if (!enabled) { return; }
            Add(Phase::Target, sample.totalUs);
            Add(Phase::Resolve, sample.resolveUs);
            Add(Phase::EngineScrap, sample.engineUs);
            slowest.Add(sample);
            if (Get(window, Phase::Target).count == 1 || sample.totalUs > windowWorst.totalUs) { windowWorst = sample; }
        }
        bool ReportDue(std::uint64_t nowMs, bool final) const noexcept
        {
            return enabled && (final || nowMs >= nextReportMs);
        }
        void Reported(std::uint64_t nowMs) noexcept
        {
            window = {};
            windowWorst = {};
            nextReportMs = nowMs + kReportIntervalMs;
        }
    };

    // A null destination does not read the clock. Finish is idempotent and
    // also runs during exception unwinding; no allocation or logging here.
    class Measure
    {
    public:
        explicit Measure(std::uint64_t* result) noexcept : destination(result), start(result ? Clock::now() : Stamp{}) {}
        ~Measure() { Finish(); }
        Measure(const Measure&) = delete;
        Measure& operator=(const Measure&) = delete;
        void Finish() noexcept
        {
            if (destination) {
                *destination += Microseconds(start);
                destination = nullptr;
            }
        }
    private:
        std::uint64_t* destination;
        Stamp start;
    };

    class MeasurePhase
    {
    public:
        MeasurePhase(Recorder& record, Phase phase) noexcept : recorder(record), kind(phase),
            start(record.enabled ? Clock::now() : Stamp{}) {}
        ~MeasurePhase() { if (recorder.enabled) { recorder.Add(kind, Microseconds(start)); } }
        MeasurePhase(const MeasurePhase&) = delete;
        MeasurePhase& operator=(const MeasurePhase&) = delete;
    private:
        Recorder& recorder;
        Phase kind;
        Stamp start;
    };

    class MeasureTarget
    {
    public:
        MeasureTarget(Recorder& record, TargetSample& sample) noexcept : recorder(record), target(sample),
            start(record.enabled ? Clock::now() : Stamp{}) {}
        ~MeasureTarget()
        {
            if (recorder.enabled) {
                target.totalUs = Microseconds(start);
                recorder.Target(target);
            }
        }
        MeasureTarget(const MeasureTarget&) = delete;
        MeasureTarget& operator=(const MeasureTarget&) = delete;
    private:
        Recorder& recorder;
        TargetSample& target;
        Stamp start;
    };
}
