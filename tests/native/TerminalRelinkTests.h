// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "TerminalRelinkState.h"
#include <vector>

template<class Check>
void CheckTerminalRelink(Check&& check)
{
    using namespace Clipboard::TerminalRelink;
    State state;
    check(!state.Due(10000), "an empty Destroy has no terminal refresh");
    check(state.Track(42) && state.ForSave().count == 1 && state.Pending().count == 0,
        "save repair coverage is recorded before native mutation without inventing pending work");
    for (unsigned i = 0; i < 63; ++i) { check(state.Defer(42), "repeat workshop request deferred"); }
    check(state.Pending().count == 1 && !state.Due(4999), "repeated calls coalesce without dropping the workshop");
    check(state.Due(5000), "time checkpoint bounds pending terminal refresh");
    check(state.Defer(42) && state.Due(0), "request checkpoint bounds repeated refresh suppression");
    state.Reconciled(42, true);
    state.Checkpoint(5000);
    check(state.Pending().count == 0 && state.Stats().rebuilt == 1, "64 requests become one refresh");
    check(state.ForSave().count == 1, "checkpoint keeps conservative save repair coverage");
    state.Defer(77);
    state.Defer(42);
    check(state.Pending().count == 2 && !state.Due(9999) && state.Due(10000), "distinct workshops and subsequent checkpoint retained");
    state.Reconciled(77, false);
    check(state.Pending().count == 1 && state.Stats().missing == 1, "deleted workshop retires without engine call");
    const auto saved = state.ForSave();
    State restored;
    restored.Restore(saved);
    check(restored.Pending().count == 2, "load repairs all touched workshops without replaying any scrap");
    state.Abandon();
    check(state.Pending().count == 0 && state.ForSave().count == 0, "load epoch abandonment drops old-world IDs");
    for (std::uint32_t i = 1; i <= kMaximumWorkshops; ++i) { check(state.Defer(i), "bounded journal admits workshop"); }
    check(!state.Defer(9999) && state.Pending().count == kMaximumWorkshops, "overflow falls through to original refresh without losing existing repairs");
    check(state.Defer(1), "a full journal still coalesces known workshops");

    std::vector<std::uint32_t> bytes;
    check(saved.Save([&](auto v) { bytes.push_back(v); return true; }), "recovery serialization succeeds");
    const auto load = [&](const auto& input) {
        std::size_t offset{};
        return Recovery::Load([&](auto& v) { if (offset == input.size()) { return false; } v = input[offset++]; return true; });
    };
    check(load(bytes) && load(bytes)->count == 2, "recovery round trip retains both workshop IDs");
    check(!load(std::vector<std::uint32_t>{257}), "oversized recovery is rejected");
    check(!load(std::vector<std::uint32_t>{1}), "truncated recovery is rejected");
    check(!load(std::vector<std::uint32_t>{1,0}), "zero recovery ID is rejected");
    check(!load(std::vector<std::uint32_t>{2,42,42}), "duplicate recovery ID is rejected");
    check(load(std::vector<std::uint32_t>{0})->count == 0, "empty recovery is supported");
    check(!saved.Save([](auto) { return false; }), "serialization failure propagates");
}
