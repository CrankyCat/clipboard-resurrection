// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string_view>

namespace Clipboard::ScrapPacing
{
    enum class Reason : std::uint32_t
    {
        Eligible, ObjectType, Power, Resource, Script, Unknown, Count
    };

    enum class ScriptDomain : std::uint8_t
    {
        Form, MiscBase, CollectionAlias
    };

    inline constexpr std::int32_t kFullDelayMs = 100;
    inline constexpr std::int32_t kPendingPollMs = 10;

    // Only exactly known-zero values qualify. Damaged, overridden, negative,
    // or non-finite values must not turn a resource/power object into clutter.
    constexpr bool IsZero(float current, float base, float permanent) noexcept
    {
        return current == 0.0F && base == 0.0F && permanent == 0.0F;
    }

    constexpr bool IsNativeWrapper(std::string_view name, ScriptDomain domain = ScriptDomain::Form) noexcept
    {
        if (domain == ScriptDomain::CollectionAlias) { return name == "Alias" || name == "RefCollectionAlias"; }
        // MiscObject is a native base-form wrapper, not a placed-reference or
        // alias wrapper. Authored bindings are checked before this exception.
        return name == "ObjectReference" || name == "Form" ||
            (domain == ScriptDomain::MiscBase && name == "MiscObject");
    }

    // GameScript::HandlePolicy uses the quest FormID plus a 16-bit alias ID.
    // 0xffff is the ordinary-form sentinel, not a usable alias index.
    constexpr std::optional<std::uint64_t> AliasHandle(std::uint32_t questID, std::uint32_t aliasID) noexcept
    {
        if (!questID || aliasID >= 0xFFFF) { return std::nullopt; }
        return static_cast<std::uint64_t>(questID) | (static_cast<std::uint64_t>(aliasID) << 32);
    }

    constexpr Reason ScriptAttachment(bool valid, std::string_view name, ScriptDomain domain) noexcept
    {
        if (!valid || name.empty()) { return Reason::Unknown; }
        return IsNativeWrapper(name, domain) ? Reason::Eligible : Reason::Script;
    }

    // Positive yields only. Eligibility never bypasses pressure admission;
    // rising pressure or an expensive call restores the full delay immediately.
    constexpr std::int32_t Delay(bool eligibleSlice, std::uint32_t submitted,
        std::uint64_t workUs, std::optional<std::uint32_t> stacks,
        std::uint32_t resumeLimit) noexcept
    {
        if (!eligibleSlice || !submitted || !stacks || *stacks > resumeLimit || workUs > 25000) {
            return kFullDelayMs;
        }
        if (workUs > 16000) { return 50; }
        if (workUs > 8000) { return 32; }
        return 16;
    }

    // A cooldown starts at actual engine completion, not at dispatch. The
    // coordinator may poll an in-flight task, but can never queue another one
    // early. All fields are coordinator-owned after the completion handoff.
    class Cooldown
    {
    public:
        void Completed(std::uint64_t finishedMs, std::int32_t delay) noexcept
        {
            readyAt = finishedMs + static_cast<std::uint64_t>(std::clamp(delay, 1, kFullDelayMs));
        }
        bool Ready(std::uint64_t nowMs) const noexcept { return nowMs >= readyAt; }
        std::int32_t PollDelay(bool inFlight, std::uint64_t nowMs) const noexcept
        {
            if (inFlight) { return kPendingPollMs; }
            if (Ready(nowMs)) { return 1; }
            return static_cast<std::int32_t>(std::min<std::uint64_t>(readyAt - nowMs, kFullDelayMs));
        }
    private:
        std::uint64_t readyAt{};
    };
}
