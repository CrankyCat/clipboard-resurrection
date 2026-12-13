// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2018 to 2026 Everett C Sands
// Included after ImportFunctors.inl; uses its cancellable per-tool lease.

std::weak_ptr<ImportLease> g_pacedScrapLease; // guarded by g_importLock
static_assert(ScrapPacing::kFullDelayMs == PerformanceBatch::kScrapDelayMs);

std::uint64_t ScrapPacingMilliseconds() noexcept
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// O(1), read-only and nonblocking. Count the VM's complete stack registry,
// including waiting/frameless calls, rather than only executing tasklets.
// OG/NG/AE lock and map-count evidence: DESTROY_BACKPRESSURE_2026_12_10.md.
std::optional<std::uint32_t> ReadScrapStackPressure()
{
    const auto vm = GetVirtualMachine();
    if (!vm) { return std::nullopt; }
    const auto* internal = static_cast<const RE::BSScript::Internal::VirtualMachine*>(vm.get());
    static_assert(offsetof(RE::BSScript::Internal::VirtualMachine, runningStacksLock) == 0xBD58);
    static_assert(offsetof(RE::BSScript::Internal::VirtualMachine, allRunningStacks) == 0xBD60);
    static_assert(sizeof(decltype(internal->allRunningStacks)) == 0x30);
    const std::unique_lock lock{ internal->runningStacksLock, std::try_to_lock };
    if (!lock.owns_lock()) { return std::nullopt; }
    return internal->allRunningStacks.size();
}

// Current OS thread only. This is task-thread CPU, not process/GPU time or
// Papyrus budget usage. Resolution can be coarse; compare window totals.
std::optional<std::uint64_t> ReadScrapThreadCPU()
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!::GetThreadTimes(::GetCurrentThread(), &created, &exited, &kernel, &user)) { return std::nullopt; }
    const auto ticks = [](const FILETIME& value) {
        return (static_cast<std::uint64_t>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
    };
    return (ticks(kernel) + ticks(user)) / 10; // FILETIME 100-ns units -> microseconds
}

// Owned independently of the serialized coordinator. Never capture a functor
// pointer in the unsaveable F4SE task queue: load/revert can destroy it first.
struct PacedScrapTask
{
    PerformanceBatch::SliceHandoff handoff;
    PerformanceBatch::Progress progress;
    PerformanceBatch::ScrapBackpressure pressure;
    ScrapTiming::Recorder timing{ enableLogging.load() };
    RE::BSScript::Variable tool, references;
    std::shared_ptr<ImportLease> lease;
    std::shared_ptr<TerminalRelink::Session> terminal;
    std::optional<ScrapBatch> batch;
    std::uint32_t stackID{}, playerCellID{};
    std::chrono::steady_clock::time_point created{ std::chrono::steady_clock::now() };
    std::optional<std::uint32_t> lastStacks;
    std::optional<std::uint64_t> waitStarted;
    std::uint64_t nextWaitReport{};
    bool started{}, done{}, cancelled{}, waiting{}, repairOnly{};
    ScrapTiming::Stamp lastFinishedAt{};
    std::uint32_t firstThread{}, lastThread{}, threadChanges{}, cpuUnavailable{};
    std::array<std::uint32_t, static_cast<std::size_t>(ScrapPacing::Reason::Count)> pacingReasons{};
    std::uint32_t shortDelays{}, fullDelays{};
    std::int32_t nextDelayMs{ScrapPacing::kFullDelayMs};
    std::uint64_t finishedMs{}, classificationUs{};

    ~PacedScrapTask()
    {
        // The custom deleter retires this state on the engine queue, including
        // abandoned coordinators. Load epochs discard old-world IDs instead.
        try { if (terminal) { terminal->Flush(0); } }
        catch (...) { try { F4SE::log::error("Destroy terminal cleanup failed for stack {}", stackID); } catch (...) {} }
    }

    void FlushTerminalLinks(std::uint64_t nowMs)
    {
        if (terminal && terminal->Pending()) {
            ScrapTiming::MeasurePhase measure{ timing, ScrapTiming::Phase::TerminalLinks };
            terminal->Flush(nowMs);
        }
    }

    void ReleaseBatch()
    {
        if (batch) {
            ScrapTiming::MeasurePhase measure{ timing, ScrapTiming::Phase::Release };
            batch.reset();
        }
    }

    void LogTiming(const ScrapTiming::Durations& values, const char* scope, std::uint64_t nowMs)
    {
        F4SE::log::info("Destroy adaptive pacing stack {} {}: eligible={} type={} power={} resource={} script={} unknown={} short_delays={} full_delays={} last_delay_ms={} classification_ms={:.3f}; counters cumulative",
            stackID, scope, pacingReasons[0], pacingReasons[1], pacingReasons[2], pacingReasons[3],
            pacingReasons[4], pacingReasons[5], shortDelays, fullDelays, nextDelayMs, classificationUs / 1000.0);
        using enum ScrapTiming::Phase;
        const auto& slice = ScrapTiming::Get(values, Slice);
        const auto& queue = ScrapTiming::Get(values, Queue);
        const auto& coordinator = ScrapTiming::Get(values, CoordinatorGap);
        const auto& cpu = ScrapTiming::Get(values, ThreadCPU);
        const auto& target = ScrapTiming::Get(values, Target);
        F4SE::log::info("Destroy timing stack {} {} scheduler: elapsed_ms={} visited={}/{} submitted={} skipped={} failed={} slices={} task_wall_ms(sum/max)={:.3f}/{:.3f} task_over16ms={} task_over33ms={} task_cpu_ms={:.3f} cpu_samples={} cpu_unavailable_total={} queue_ms(sum/max)={:.3f}/{:.3f} coordinator_gap_ms(sum/max)={:.3f}/{:.3f} tid_first={} tid_last={} tid_changes_total={}",
            stackID, scope, nowMs, progress.cursor, progress.total, progress.dispatched, progress.skipped, progress.failed,
            slice.count, slice.total / 1000.0, slice.maximum / 1000.0, slice.over16ms, slice.over33ms,
            cpu.total / 1000.0, cpu.count, cpuUnavailable, queue.total / 1000.0, queue.maximum / 1000.0,
            coordinator.total / 1000.0, coordinator.maximum / 1000.0, firstThread, lastThread, threadChanges);
        const auto& snapshot = ScrapTiming::Get(values, Snapshot);
        const auto& probe = ScrapTiming::Get(values, Pressure);
        const auto& resolve = ScrapTiming::Get(values, Resolve);
        const auto& engine = ScrapTiming::Get(values, EngineScrap);
        const auto& release = ScrapTiming::Get(values, Release);
        const auto& pacingLog = ScrapTiming::Get(values, PacingLog);
        const auto& diagnosticLog = ScrapTiming::Get(values, DiagnosticLog);
        const auto& links = ScrapTiming::Get(values, TerminalLinks);
        F4SE::log::info("Destroy timing stack {} {} phases_ms(sum/max): snapshot={:.3f}/{:.3f} pressure={:.3f}/{:.3f} target={:.3f}/{:.3f} resolve={:.3f}/{:.3f} engine_scrap={:.3f}/{:.3f} release={:.3f}/{:.3f} pacing_log={:.3f}/{:.3f} previous_timing_logs={:.3f}/{:.3f}; calls={} target_over8ms={} target_over16ms={} target_over33ms={} target_over50ms={} engine_over16ms={} engine_over33ms={} engine_over50ms={}",
            stackID, scope, snapshot.total / 1000.0, snapshot.maximum / 1000.0, probe.total / 1000.0, probe.maximum / 1000.0,
            target.total / 1000.0, target.maximum / 1000.0, resolve.total / 1000.0, resolve.maximum / 1000.0,
            engine.total / 1000.0, engine.maximum / 1000.0, release.total / 1000.0, release.maximum / 1000.0,
            pacingLog.total / 1000.0, pacingLog.maximum / 1000.0, diagnosticLog.total / 1000.0, diagnosticLog.maximum / 1000.0,
            target.count, target.over8ms, target.over16ms, target.over33ms, target.over50ms, engine.over16ms, engine.over33ms, engine.over50ms);
        if (terminal) {
            const auto stats = terminal->Stats();
            F4SE::log::info("Destroy terminal links stack {} {}: refresh_ms(sum/max)={:.3f}/{:.3f} requests={} deferred={} rebuilt={} missing={} overflow={} pending={}",
                stackID, scope, links.total / 1000.0, links.maximum / 1000.0, stats.requests,
                stats.deferred, stats.rebuilt, stats.missing, stats.overflow, terminal->Pending());
        }
    }

    void LogSlowTarget(const ScrapTiming::TargetSample& sample, const char* scope, std::size_t rank)
    {
        F4SE::log::info("Destroy timing stack {} {} slow target rank={} row={} ref={:08X} base={:08X} type={} workshop={:08X} nearest={} success={} total_ms={:.3f} resolve_ms={:.3f} engine_scrap_ms={:.3f}",
            stackID, scope, rank, sample.row, sample.reference, sample.base, sample.baseType, sample.workshop,
            sample.usedNearestWorkshop, sample.succeeded, sample.totalUs / 1000.0, sample.resolveUs / 1000.0, sample.engineUs / 1000.0);
    }

    void ReportTiming(std::uint64_t nowMs) noexcept
    {
        if (!timing.ReportDue(nowMs, done)) { return; }
        const auto begin = ScrapTiming::Clock::now();
        try {
            if (enableLogging.load()) {
                LogTiming(done ? timing.total : timing.window, done ? (cancelled ? "final-cancelled" : "final") : "window", nowMs);
                if (done) {
                    for (std::size_t i = 0; i < timing.slowest.count; ++i) { LogSlowTarget(timing.slowest.rows[i], "final", i + 1); }
                } else if (ScrapTiming::Get(timing.window, ScrapTiming::Phase::Target).count) {
                    LogSlowTarget(timing.windowWorst, "window", 1);
                }
            }
        } catch (...) { /* Diagnostic output must not cancel or strand the job. */ }
        timing.Reported(nowMs);
        const auto emitUs = ScrapTiming::Microseconds(begin);
        timing.Add(ScrapTiming::Phase::DiagnosticLog, emitUs);
        if (done && enableLogging.load()) {
            try { F4SE::log::info("Destroy timing stack {} final report emission_ms={:.3f}; phase totals overlap; task wall/CPU exclude timing-report emission; CPU excludes other threads; no FPS/GPU measurement",
                stackID, emitUs / 1000.0); } catch (...) {}
        }
    }

    void RunSlice(ScrapTiming::Stamp queuedAt) noexcept
    {
        const auto start = std::chrono::steady_clock::now();
        bool eligibleSlice = true;
        bool stopForProtected = false;
        const auto submittedBefore = progress.dispatched;
        nextDelayMs = ScrapPacing::kFullDelayMs;
        const auto cpuStart = timing.enabled ? ReadScrapThreadCPU() : std::nullopt;
        if (timing.enabled) {
            timing.Add(ScrapTiming::Phase::Queue, ScrapTiming::Microseconds(queuedAt, start));
            if (lastFinishedAt != ScrapTiming::Stamp{}) { timing.Add(ScrapTiming::Phase::CoordinatorGap, ScrapTiming::Microseconds(lastFinishedAt, queuedAt)); }
            const auto thread = ::GetCurrentThreadId();
            if (!firstThread) { firstThread = thread; }
            if (lastThread && lastThread != thread) { ++threadChanges; }
            lastThread = thread;
        }
        const auto elapsed = [&] {
            return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - start).count());
        };
        const auto milliseconds = [&] {
            return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - created).count());
        };
        try {
            if (repairOnly) {
                // Version-2 saved jobs only repair links. Never replay scraps,
                // and do not require the old tool to have survived the save.
                FlushTerminalLinks(milliseconds());
                done = cancelled = true;
            }
            // Revert cancels the lease before stale VM values or references
            // can be unpacked by a task left in F4SE's queue.
            if (cancelled || !lease || lease->cancelled.load()) { done = cancelled = true; }
            if (!done) {
                auto* ownerTool = UnpackSafely<RE::TESObjectREFR*>(tool).value_or(nullptr);
                const auto* player = RE::PlayerCharacter::GetSingleton();
                if (!ownerTool || ownerTool->IsDeleted() || !player || !player->parentCell ||
                    (started && player->parentCell->formID != playerCellID)) { done = cancelled = true; }
                if (!done && !started) {
                    ScrapTiming::MeasurePhase measure{ timing, ScrapTiming::Phase::Snapshot };
                    auto rows = UnpackSafely<ReferenceArray>(references);
                    if (!rows) { done = cancelled = true; }
                    else {
                        playerCellID = player->parentCell->formID;
                        batch.emplace(g_callbacks.snapshotScrap(*rows));
                        progress.total = static_cast<std::uint32_t>(batch->Targets().size());
                        started = true;
                    }
                }
            }
            // Empty/all-skipped batches produced no callbacks to drain.
            if (!done && progress.cursor == progress.total && progress.dispatched == 0) { done = true; }
            if (!done) {
                const bool refreshDue = terminal && terminal->Due(milliseconds());
                if (refreshDue) { FlushTerminalLinks(milliseconds()); }
                {
                    ScrapTiming::MeasurePhase measure{ timing, ScrapTiming::Phase::Pressure };
                    lastStacks = ReadScrapStackPressure();
                }
                const auto nowMs = milliseconds();
                const auto admission = pressure.Observe(lastStacks, progress.cursor == progress.total, nowMs);
                const bool wasWaiting = waiting;
                waiting = admission == PerformanceBatch::ScrapAdmission::Wait;
                if (waiting && !waitStarted) { waitStarted = nowMs; }
                const auto waitedMs = waitStarted ? nowMs - *waitStarted : 0;
                if (enableLogging.load() &&
                    ((waiting && (!wasWaiting || nowMs >= nextWaitReport)) ||
                     (wasWaiting && admission == PerformanceBatch::ScrapAdmission::Submit))) {
                    ScrapTiming::MeasurePhase measure{ timing, ScrapTiming::Phase::PacingLog };
                    F4SE::log::info("Destroy pacing stack {}: {}, VM stacks {}, baseline {}, resume <= {}, pause >= {}, visited {}/{}, waited {} ms, phase {}",
                        stackID, waiting ? "waiting for VM pressure" : "resuming",
                        lastStacks ? std::to_string(*lastStacks) : "unavailable",
                        pressure.Baseline(), pressure.ResumeLimit(), pressure.PauseLimit(), progress.cursor, progress.total,
                        waitedMs, progress.cursor == progress.total ? "final quiet" : "submission");
                    nextWaitReport = nowMs + PerformanceBatch::kScrapWaitReportMs;
                }
                if (!waiting) { waitStarted.reset(); }
                if (admission == PerformanceBatch::ScrapAdmission::TimedOut) {
                    ScrapTiming::MeasurePhase measure{ timing, ScrapTiming::Phase::PacingLog };
                    F4SE::log::warn("Destroy pacing stack {} stopped waiting for VM pressure: stacks {}, baseline {}, resume <= {}, pause >= {}, visited {}/{}, waited {} ms; remaining rows were not submitted",
                        stackID, lastStacks ? std::to_string(*lastStacks) : "unavailable",
                        pressure.Baseline(), pressure.ResumeLimit(), pressure.PauseLimit(), progress.cursor, progress.total, waitedMs);
                    done = cancelled = true;
                } else if (admission == PerformanceBatch::ScrapAdmission::Complete) {
                    done = true;
                    if (enableLogging.load()) {
                        ScrapTiming::MeasurePhase measure{ timing, ScrapTiming::Phase::PacingLog };
                        F4SE::log::info("Destroy pacing stack {}: submission and VM quiet period complete; peak stacks {}, baseline {}, final {}, resume <= {}, quiet {} ms",
                            stackID, pressure.Peak(), pressure.Baseline(), lastStacks.value_or(UINT32_MAX),
                            pressure.ResumeLimit(), PerformanceBatch::kScrapFinalQuietMs);
                    }
                } else if (admission == PerformanceBatch::ScrapAdmission::Submit && !refreshDue) {
                    const auto dispatchedBefore = progress.dispatched;
                    PerformanceBatch::VisitSlice(progress, true, [&](std::uint32_t row) {
                        if (lease->cancelled.load()) { done = cancelled = true; return; }
                        const auto& target = batch->Targets()[row];
                        auto* ref = target.reference.get();
                        if (!ref || ref->IsDeleted()) { ++progress.skipped; }
                        else {
                            ScrapTiming::TargetSample sample;
                            ScrapTiming::MeasureTarget measure{ timing, sample };
                            const auto classificationStart = elapsed();
                            const auto reason = ScrapPacing::Classify(ref);
                            classificationUs += elapsed() - classificationStart;
                            ++pacingReasons[static_cast<std::size_t>(reason)];
                            if (reason != ScrapPacing::Reason::Eligible) {
                                eligibleSlice = false;
                                stopForProtected = true;
                            }
                            if (timing.enabled) {
                                sample.row = row;
                                sample.reference = ref->formID;
                                if (const auto* base = ref->data.objectReference) {
                                    sample.base = base->formID;
                                    sample.baseType = static_cast<std::uint32_t>(base->GetFormType());
                                }
                            }
                            auto* workshop = target.workshop;
                            if (workshop && workshop->IsDeleted()) { workshop = nullptr; }
                            TerminalRelink::Scope terminalScope{ terminal.get() };
                            sample.succeeded = g_callbacks.scrapTarget(stackID, ref, workshop, timing.enabled ? &sample : nullptr);
                            if (sample.succeeded) { ++progress.dispatched; }
                            else { ++progress.failed; eligibleSlice = false; stopForProtected = true; }
                        }
                    }, [&] { return (cancelled || stopForProtected) ? PerformanceBatch::kBudgetMicroseconds : elapsed(); });
                    if (progress.dispatched != dispatchedBefore) { pressure.Dispatched(milliseconds()); }
                    // Submission completion is not consumer completion. Continue
                    // polling pressure through the same cancellable task handoff.
                    if (progress.cursor == progress.total) {
                        FlushTerminalLinks(milliseconds());
                        ReleaseBatch();
                    }
                }
            }
        } catch (...) { done = cancelled = true; }
        // Final intrusive-reference release also occurs on the engine task
        // queue. A cancelled pending task owns its state until reaching here.
        if (done) {
            try { FlushTerminalLinks(milliseconds()); }
            catch (...) {
                // Keep the repair journal alive and retry on the engine queue;
                // never report completion while a native refresh failed.
                done = false;
                cancelled = true;
            }
            if (done) { ReleaseBatch(); }
        }
        // Preserve the existing pause/final-quiet poll rate. Only completed,
        // eligible submissions with low pressure receive a shorter cooldown.
        if (!done && !waiting && !cancelled && progress.cursor < progress.total) {
            nextDelayMs = ScrapPacing::Delay(eligibleSlice, progress.dispatched - submittedBefore,
                elapsed(), lastStacks, pressure.ResumeLimit());
        }
        if (nextDelayMs < ScrapPacing::kFullDelayMs) { ++shortDelays; }
        else { ++fullDelays; }
        if (timing.enabled) {
            const auto cpuEnd = ReadScrapThreadCPU();
            if (cpuStart && cpuEnd && *cpuEnd >= *cpuStart) { timing.Add(ScrapTiming::Phase::ThreadCPU, *cpuEnd - *cpuStart); }
            else { ++cpuUnavailable; }
            timing.Add(ScrapTiming::Phase::Slice, elapsed());
            ReportTiming(milliseconds());
            lastFinishedAt = ScrapTiming::Clock::now();
        }
        finishedMs = ScrapPacingMilliseconds();
        handoff.Publish();
    }
};

template<bool Scrap>
class PerformanceBatchFunctor final : public LatentFunctorBase
{
public:
    explicit PerformanceBatchFunctor(F4SE::SerializationTag tag) : LatentFunctorBase(tag) {}
    PerformanceBatchFunctor(std::uint32_t stackID, RE::TESObjectREFR* tool, ReferenceArray rows) : LatentFunctorBase(stackID)
    {
        if (rows.size() > PerformanceBatch::kMaximumRows) { throw std::length_error("Performance batch row limit"); }
        _progress.total = static_cast<std::uint32_t>(rows.size());
        RE::BSScript::PackVariable(_tool, tool);
        RE::BSScript::PackVariable(_references, std::move(rows));
    }
    ~PerformanceBatchFunctor() override
    {
        if constexpr (Scrap) {
            // An already queued slice must not outlive its tool/job as active
            // work, including when the functor is removed during revert.
            if (_lease && !_done) { _lease->cancelled.store(true); }
        }
    }
    const char* ClassName() const override { return Scrap ? kScrapObjectsPacedName : kGetImportedAnimationCandidatesName; }
    std::uint32_t ClassVersion() const override { return Scrap ? 2 : 1; }

    bool Save(const F4SE::SerializationInterface* intfc) override
    {
        try {
            if (!SaveStack(intfc) || !WriteVariable(intfc, _tool) || !WriteVariable(intfc, _references) ||
                !_progress.Save([&](const auto& value) { return WriteExact(intfc, value); })) { return false; }
            if constexpr (Scrap) {
                const auto recovery = _terminal ? _terminal->ForSave() : TerminalRelink::Recovery{};
                return recovery.Save([&](const auto& value) { return WriteExact(intfc, value); });
            }
            return true;
        } catch (...) { return false; }
    }
    bool Load(const F4SE::SerializationInterface* intfc, std::uint32_t version) override
    {
        try {
            if ((version != 1 && !(Scrap && version == 2)) || !LoadStack(intfc) || !ReadVariable(intfc, _tool) ||
                !ReadVariable(intfc, _references) || !_references.is<RE::BSScript::Array>()) { return false; }
            const auto array = RE::BSScript::get<RE::BSScript::Array>(_references);
            if (!array || !_progress.Load([&](auto& value) { return ReadExact(intfc, value); }, array->size())) { return false; }
            _done = true;
            _cancelled = true;
            if constexpr (Scrap) {
                if (version == 2) {
                    const auto saved = TerminalRelink::Recovery::Load([&](auto& value) { return ReadExact(intfc, value); });
                    if (!saved) { return false; }
                    TerminalRelink::Recovery resolved;
                    for (std::uint32_t i = 0; i < saved->count; ++i) {
                        if (const auto id = intfc->ResolveFormID(saved->workshops[i])) { resolved.Add(*id); }
                    }
                    if (resolved.count) {
                        _terminal = std::make_shared<TerminalRelink::Session>();
                        _terminal->Restore(resolved);
                        _repairOnly = true;
                        _started = true;
                        _done = false;
                    }
                }
            }
            return true;
        } catch (...) { return false; }
    }
    bool ShouldReschedule(std::int32_t& delay) override
    {
        if constexpr (Scrap) { delay = _scrapCooldown.PollDelay(_scrapInFlight, ScrapPacingMilliseconds()); }
        else { delay = 1; }
        return !_done;
    }
    bool ShouldResumeStack(std::uint32_t& stackID) override { stackID = _stackID; return _done; }

    bool Run(RE::BSScript::Variable& result) override
    {
        if constexpr (Scrap) { return RunScrap(result); }
        else {
        try {
            const auto start = std::chrono::steady_clock::now();
            if (_start == std::chrono::steady_clock::time_point{}) { _start = start; }
            auto* tool = UnpackSafely<RE::TESObjectREFR*>(_tool).value_or(nullptr);
            if (!_done && (!_started ? !Begin(tool) : !tool || tool->IsDeleted() || !_lease || _lease->cancelled.load())) {
                _done = _cancelled = true;
            }
            const auto array = _references.is<RE::BSScript::Array>() ? RE::BSScript::get<RE::BSScript::Array>(_references) : nullptr;
            if (!_done && !array) { _done = _cancelled = true; }
            if (!_done) { PerformanceBatch::VisitSlice(_progress, false, [&](std::uint32_t row) {
                auto* ref = UnpackSafely<RE::TESObjectREFR*>(array->elements[row]).value_or(nullptr);
                if (!ref) { ++_progress.skipped; }
                else {
                    const auto kind = ImportAnimation::GetKind(ref);
                    PerformanceBatch::Classify(row, kind, _pairs, _progress.failed);
                    if (kind >= 0 && kind <= 3) { ++_progress.dispatched; }
					// Non-animated objects finish their animation unit at classification;
					// candidates finish only after the Papyrus animation call returns.
					if (kind == 0 && _powerProgress) { _powerProgress->Complete(row, 2); }
                }
            }, [&] { return Microseconds(start); }); }
            _done = _done || _progress.cursor == _progress.total;
            if (_done) { Finish(result); }
            return true;
        } catch (...) {
            _done = _cancelled = true;
            try { Finish(result); } catch (...) { result = nullptr; _lease.reset(); }
            return true;
        }
        }
    }
private:
    bool RunScrap(RE::BSScript::Variable& result)
    {
        try {
            if (_start == std::chrono::steady_clock::time_point{}) { _start = std::chrono::steady_clock::now(); }
            if (!_done && !_started) {
                auto* tool = UnpackSafely<RE::TESObjectREFR*>(_tool).value_or(nullptr);
                if (!Begin(tool)) { _done = _cancelled = true; }
            }
            if (!_done && !_scrapTask) {
                _scrapTask = std::shared_ptr<PacedScrapTask>{ new PacedScrapTask, [](PacedScrapTask* task) { EngineTaskDispatch::Retire(task); } };
                if (!_terminal) { _terminal = std::make_shared<TerminalRelink::Session>(); }
                _scrapTask->terminal = _terminal;
                _scrapTask->repairOnly = _repairOnly;
                _scrapTask->tool = _tool;
                _scrapTask->references = _references;
                _scrapTask->lease = _lease;
                _scrapTask->progress = _progress;
                _scrapTask->stackID = _stackID;
            }
            if (!_done && _scrapTask->handoff.Consume()) {
                // Only completed task state is read here or included in Save.
                _progress = _scrapTask->progress;
                _done = _scrapTask->done;
                _cancelled = _scrapTask->cancelled;
                _scrapInFlight = false;
                _scrapCooldown.Completed(_scrapTask->finishedMs, _scrapTask->nextDelayMs);
            }
            if (_done) { Finish(result); }
            else if (_scrapCooldown.Ready(ScrapPacingMilliseconds()) && _scrapTask->handoff.TryQueue()) {
                _scrapInFlight = true;
                // F4SE AddTask executes after MessageQueueProcessTask, alongside
                // queued workshop power updates. DelayFunctorManager runs on a
                // different VM worker and must never call ScrapReference here.
                const auto* tasks = F4SE::GetTaskInterface();
                if (!tasks || tasks->Version() < F4SE::TaskInterface::kVersion) {
                    throw std::runtime_error("Paced scrap requires the F4SE task interface");
                }
                const auto queuedAt = _scrapTask->timing.enabled ? ScrapTiming::Clock::now() : ScrapTiming::Stamp{};
                if (!EngineTaskDispatch::Queue([job = _scrapTask, queuedAt] { job->RunSlice(queuedAt); })) {
                    throw std::runtime_error("Could not queue paced scrap task");
                }
            }
        } catch (...) {
            if (_lease) { _lease->cancelled.store(true); }
            _done = _cancelled = true;
            try { Finish(result); } catch (...) { result = nullptr; _scrapTask.reset(); _lease.reset(); }
        }
        return true;
    }

    static std::uint64_t Microseconds(std::chrono::steady_clock::time_point start)
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
    }
    std::uint64_t Milliseconds() const { return Microseconds(_start) / 1000; }
    bool Begin(RE::TESObjectREFR* tool)
    {
        _started = true;
		if constexpr (!Scrap) { _powerProgress = FindPowerProgress(_tool); }
        if (!tool || tool->IsDeleted() || g_registrationState.load() != RegistrationState::kReady) { return false; }
        const auto handle = ImportToolHandle(_tool);
        if (!handle) { return false; }
        {
            std::scoped_lock lock(g_importLock);
            auto& active = g_importLeases[handle];
            if (active.lock() || (Scrap && g_pacedScrapLease.lock())) { return false; }
            _lease = std::make_shared<ImportLease>();
            active = _lease;
            if constexpr (Scrap) { g_pacedScrapLease = _lease; }
        }
        return true;
    }
    void Finish(RE::BSScript::Variable& result)
    {
        ImportSummary summary;
        const auto elapsed = static_cast<std::int32_t>(std::min<std::uint64_t>(Milliseconds(), INT32_MAX));
        const std::int32_t status = _cancelled ? -1 : (Scrap && _progress.failed ? 0 : 1);
        if constexpr (Scrap) {
            for (const auto value : { status, static_cast<std::int32_t>(_progress.total), static_cast<std::int32_t>(_progress.cursor),
                static_cast<std::int32_t>(_progress.dispatched), static_cast<std::int32_t>(_progress.skipped),
                static_cast<std::int32_t>(_progress.failed), elapsed }) { summary.push_back(value); }
        } else {
            for (const auto value : { status, static_cast<std::int32_t>(_progress.total), static_cast<std::int32_t>(_progress.failed), elapsed }) { summary.push_back(value); }
            if (!_cancelled) { for (const auto value : _pairs) { summary.push_back(value); } }
        }
        if (status != 1 || _progress.failed) {
            F4SE::log::warn("{} stack {} incomplete: status {}, failed/unavailable {}, interrupted {}",
                ClassName(), _stackID, status, _progress.failed, _progress.interrupted);
        }
        _scrapTask.reset();
        _lease.reset();
        RE::BSScript::PackVariable(result, std::move(summary));
    }
    RE::BSScript::Variable _tool, _references;
    PerformanceBatch::Progress _progress;
    std::shared_ptr<PacedScrapTask> _scrapTask;
    ScrapPacing::Cooldown _scrapCooldown;
    bool _scrapInFlight{};
    std::shared_ptr<TerminalRelink::Session> _terminal;
    std::vector<std::int32_t> _pairs;
    std::shared_ptr<ImportLease> _lease;
	std::shared_ptr<PowerProgressSession> _powerProgress;
    std::chrono::steady_clock::time_point _start{};
    bool _started{}, _done{}, _cancelled{}, _repairOnly{};
};
using ScrapObjectsPacedFunctor = PerformanceBatchFunctor<true>;
using GetImportedAnimationCandidatesFunctor = PerformanceBatchFunctor<false>;
