// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "ScrapPacingPolicy.h"

namespace RE { class TESObjectREFR; }

namespace Clipboard::ScrapPacing
{
    // Read immediately before mutation on the engine task queue. No negative
    // eligibility cache, script dispatch, binding, or forced resource update.
    [[nodiscard]] Reason Classify(RE::TESObjectREFR* reference) noexcept;
}
