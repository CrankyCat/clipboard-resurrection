// SPDX-License-Identifier: GPL-3.0-or-later
#include "PCH.h"
#include "TerminalRelink.h"
#include "TerminalRelinkPatch.h"
#include "EngineAPI.h"
#include "EngineSymbols.h"
#include <F4SE/Trampoline.h>

namespace Clipboard::TerminalRelink
{
    namespace
    {
        std::atomic<std::uint64_t> loadEpoch{1};
        thread_local Session* activeSession{};
        thread_local RE::TESObjectREFR* expectedWorkshop{};
        thread_local RE::BGSKeyword* ownerKeyword{};
        thread_local bool ownerPrepared{};
        EngineAPI::EstablishTerminalLinks_t original{};

        void Intercept(RE::TESObjectREFR* reference)
        {
            // All other callers/threads, and ownership mismatches, retain the
            // exact engine refresh. Attached-wire recursion is covered only
            // when it belongs to this scrap call's validated workshop.
            if (activeSession && ownerPrepared && reference && expectedWorkshop && ownerKeyword && !expectedWorkshop->IsDeleted() &&
                (reference == expectedWorkshop || EngineAPI::GetLinkedRef(reference, ownerKeyword) == expectedWorkshop) &&
                activeSession->Defer(expectedWorkshop->formID)) { return; }
            original(reference);
        }
    }

    Session::Session() noexcept : epoch(loadEpoch.load()) {}
    bool Session::Current() const noexcept { return epoch == loadEpoch.load(); }
    bool Session::Prepare(std::uint32_t workshop) noexcept
    {
        try { std::scoped_lock lock(mutex); return Current() && state.Track(workshop); }
        catch (...) { return false; }
    }
    bool Session::Defer(std::uint32_t workshop) noexcept
    {
        try { std::scoped_lock lock(mutex); return Current() && state.Defer(workshop); }
        catch (...) { return false; } // Original engine refresh on any admission failure.
    }
    bool Session::Due(std::uint64_t nowMs) const
    {
        std::scoped_lock lock(mutex);
        return Current() && state.Due(nowMs);
    }
    bool Session::Pending() const
    {
        std::scoped_lock lock(mutex);
        return state.Pending().count != 0;
    }
    Recovery Session::ForSave() const
    {
        std::scoped_lock lock(mutex);
        return Current() ? state.ForSave() : Recovery{};
    }
    void Session::Restore(const Recovery& recovery)
    {
        std::scoped_lock lock(mutex);
        state.Restore(recovery);
    }
    Statistics Session::Stats() const
    {
        std::scoped_lock lock(mutex);
        return state.Stats();
    }
    void Session::Flush(std::uint64_t nowMs)
    {
        Recovery pending;
        {
            std::scoped_lock lock(mutex);
            if (!Current()) { state.Abandon(); return; }
            pending = state.Pending();
        }
        Scope normalEngineBehavior{nullptr};
        for (std::uint32_t i = 0; i < pending.count; ++i) {
            // Cancellation is cooperative, as for the original scrap calls.
            if (!Current()) { std::scoped_lock lock(mutex); state.Abandon(); return; }
            auto* workshop = RE::TESForm::GetFormByID<RE::TESObjectREFR>(pending.workshops[i]);
            const bool exists = workshop && !workshop->IsDeleted() && workshop->extraList &&
                workshop->extraList->GetByType<RE::Workshop::ExtraData>();
            if (exists) {
                const RE::NiPointer<RE::TESObjectREFR> keepAlive{workshop};
                EngineAPI::EstablishTerminalLinks(workshop);
            }
            std::scoped_lock lock(mutex);
            state.Reconciled(pending.workshops[i], exists);
        }
        std::scoped_lock lock(mutex);
        state.Checkpoint(nowMs);
    }
    void ResetForLoad() noexcept { ++loadEpoch; }
    Scope::Scope(Session* session) noexcept : previous(activeSession) { activeSession = session; }
    Scope::~Scope() { activeSession = previous; }
    OwnerScope::OwnerScope(RE::TESObjectREFR* workshop, RE::BGSKeyword* keyword) noexcept :
        previousWorkshop(expectedWorkshop), previousKeyword(ownerKeyword), previousPrepared(ownerPrepared)
    {
        expectedWorkshop = workshop; ownerKeyword = keyword;
        // Journal the resolved workshop before any native mutation, not only
        // when its terminal refresh is intercepted later in the call.
        ownerPrepared = activeSession && workshop && activeSession->Prepare(workshop->formID);
    }
    OwnerScope::~OwnerScope()
    { expectedWorkshop = previousWorkshop; ownerKeyword = previousKeyword; ownerPrepared = previousPrepared; }

    bool Install() noexcept
    {
        try {
            const auto anchor = EngineAPI::ResolveRequiredSymbol(*EngineAPI::FindRequiredSymbol(EngineAPI::kRemovalTerminalRelink.followingFunctionKey));
            const auto terminal = EngineAPI::ResolveRequiredSymbol(*EngineAPI::FindRequiredSymbol(EngineAPI::kRemovalTerminalRelink.targetKey));
            const auto& module = REL::Module::get();
            const bool og = REL::runtime_family(module.version()) == REL::RuntimeFamily::kOG;
            if (!anchor || !anchor.rva || !terminal || !terminal.rva) { return false; }
            const auto site = Patch::Find({reinterpret_cast<const std::byte*>(module.base()), module.image_size()},
                static_cast<std::uint32_t>(*anchor.rva), static_cast<std::uint32_t>(*terminal.rva), og);
            if (!site) {
                F4SE::log::warn("Destroy terminal coalescing unavailable: removal call site differs from reviewed instructions; original engine refresh retained");
                return false;
            }
            original = reinterpret_cast<EngineAPI::EstablishTerminalLinks_t>(module.base() + *terminal.rva);
            F4SE::AllocTrampoline(64);
            F4SE::GetTrampoline().write_call<5>(module.base() + site->call, Intercept);
            F4SE::log::info("Destroy terminal coalescing enabled: removal RVA 0x{:X}, call RVA 0x{:X}, original target RVA 0x{:X}; checkpoints {} requests/{} ms; power updates unchanged",
                site->function, site->call, *terminal.rva, kRequestsPerCheckpoint, kCheckpointMs);
            return true;
        } catch (...) {
            try { F4SE::log::error("Destroy terminal coalescing initialization failed; original behavior required"); } catch (...) {}
            return false;
        }
    }
}
