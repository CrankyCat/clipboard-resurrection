// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "TerminalRelinkState.h"
#include <mutex>

namespace RE { class TESObjectREFR; class BGSKeyword; }

namespace Clipboard::TerminalRelink
{
    // Install only after the DLL has been retained for published callbacks.
    // A rejected/modified call site leaves the engine's original behavior intact.
    bool Install() noexcept;
    void ResetForLoad() noexcept;

    class Session
    {
    public:
        Session() noexcept;
        bool Prepare(std::uint32_t workshop) noexcept;
        bool Defer(std::uint32_t workshop) noexcept;
        bool Due(std::uint64_t nowMs) const;
        bool Pending() const;
        Recovery ForSave() const;
        void Restore(const Recovery& recovery);
        Statistics Stats() const;
        // Engine task queue only. Never dereferences IDs from an old load epoch.
        void Flush(std::uint64_t nowMs);
    private:
        bool Current() const noexcept;
        const std::uint64_t epoch;
        mutable std::mutex mutex;
        State state;
    };

    class Scope
    {
    public:
        explicit Scope(Session* session) noexcept;
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
    private:
        Session* previous;
    };

    // Created after ScrapLatent has resolved and validated the real workshop.
    // Interception additionally checks the removed reference's WorkshopItem link.
    class OwnerScope
    {
    public:
        OwnerScope(RE::TESObjectREFR* workshop, RE::BGSKeyword* keyword) noexcept;
        ~OwnerScope();
        OwnerScope(const OwnerScope&) = delete;
        OwnerScope& operator=(const OwnerScope&) = delete;
    private:
        RE::TESObjectREFR* previousWorkshop;
        RE::BGSKeyword* previousKeyword;
        bool previousPrepared;
    };
}
