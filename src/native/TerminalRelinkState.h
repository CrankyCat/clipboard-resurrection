// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace Clipboard::TerminalRelink
{
    inline constexpr std::size_t kMaximumWorkshops = 256;
    inline constexpr std::uint64_t kCheckpointMs = 5000;
    inline constexpr std::uint64_t kRequestsPerCheckpoint = 64;

    struct Recovery
    {
        std::array<std::uint32_t, kMaximumWorkshops> workshops{};
        std::uint32_t count{};

        bool Add(std::uint32_t id) noexcept
        {
            if (!id) { return false; }
            for (std::uint32_t i = 0; i < count; ++i) {
                if (workshops[i] == id) { return true; }
            }
            if (count == workshops.size()) { return false; }
            workshops[count++] = id;
            return true;
        }

        template<class Write> bool Save(Write&& write) const
        {
            if (!write(count)) { return false; }
            for (std::uint32_t i = 0; i < count; ++i) {
                if (!write(workshops[i])) { return false; }
            }
            return true;
        }

        template<class Read> static std::optional<Recovery> Load(Read&& read)
        {
            Recovery result;
            std::uint32_t count{};
            if (!read(count) || count > kMaximumWorkshops) { return std::nullopt; }
            for (std::uint32_t i = 0; i < count; ++i) {
                std::uint32_t id{};
                if (!read(id) || !id || !result.Add(id) || result.count != i + 1) { return std::nullopt; }
            }
            return result;
        }
    };

    struct Statistics
    {
        std::uint64_t requests{}, deferred{}, rebuilt{}, missing{}, overflow{};
    };

    // Fixed storage makes interception fail open without an allocation. Retain
    // all touched IDs for a conservative save recovery even after a checkpoint:
    // serializing a job must never lose repair coverage for an in-flight slice.
    class State
    {
    public:
        bool Track(std::uint32_t workshop) noexcept { return touched.Add(workshop); }
        bool Defer(std::uint32_t workshop) noexcept
        {
            ++stats.requests;
            if (!Track(workshop)) { ++stats.overflow; return false; }
            for (std::uint32_t i = 0; i < touched.count; ++i) {
                if (touched.workshops[i] == workshop) { dirty[i] = true; break; }
            }
            ++stats.deferred;
            ++sinceCheckpoint;
            return true;
        }

        Recovery Pending() const noexcept
        {
            Recovery result;
            for (std::uint32_t i = 0; i < touched.count; ++i) {
                if (dirty[i]) { result.Add(touched.workshops[i]); }
            }
            return result;
        }
        Recovery ForSave() const noexcept { return touched; }
        Statistics Stats() const noexcept { return stats; }
        bool Due(std::uint64_t nowMs) const noexcept
        {
            return Pending().count != 0 && (sinceCheckpoint >= kRequestsPerCheckpoint ||
                (nowMs >= lastCheckpoint && nowMs - lastCheckpoint >= kCheckpointMs));
        }
        void Reconciled(std::uint32_t workshop, bool exists) noexcept
        {
            for (std::uint32_t i = 0; i < touched.count; ++i) {
                if (touched.workshops[i] == workshop && dirty[i]) {
                    dirty[i] = false;
                    if (exists) { ++stats.rebuilt; } else { ++stats.missing; }
                    break;
                }
            }
        }
        void Checkpoint(std::uint64_t nowMs) noexcept { lastCheckpoint = nowMs; sinceCheckpoint = 0; }
        void Abandon() noexcept { dirty.fill(false); touched = {}; sinceCheckpoint = 0; }
        void Restore(const Recovery& recovery) noexcept
        {
            for (std::uint32_t i = 0; i < recovery.count; ++i) { Defer(recovery.workshops[i]); }
        }
    private:
        Recovery touched;
        std::array<bool, kMaximumWorkshops> dirty{};
        Statistics stats;
        std::uint64_t sinceCheckpoint{}, lastCheckpoint{};
    };
}
