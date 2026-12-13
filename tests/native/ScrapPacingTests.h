// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "ScrapPacingPolicy.h"
#include "ScrapBackpressure.h"
#include <limits>

template<class Check> void CheckScrapPacing(Check&& check)
{
    using namespace Clipboard::ScrapPacing;
    constexpr auto form = ScriptDomain::Form;
    constexpr auto miscBase = ScriptDomain::MiscBase;
    constexpr auto collection = ScriptDomain::CollectionAlias;
    check(IsZero(0, 0, 0), "known zero current/base/permanent values allow ordinary clutter");
    for (const auto value : {1.0F, -1.0F, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()}) {
        check(!IsZero(value, 0, 0) && !IsZero(0, value, 0) && !IsZero(0, 0, value),
            "nonzero/damaged/nonfinite resource or power values never bypass the delay");
    }
    check(IsNativeWrapper("ObjectReference") && IsNativeWrapper("Form") &&
        !IsNativeWrapper("WorkshopObjectScript") && !IsNativeWrapper("CustomClutterScript") &&
        !IsNativeWrapper(""), "only marshalling wrappers are exempt from the attached-script exclusion");
    check(AliasHandle(0x6903790B, 7) == 0x000000076903790BULL &&
        AliasHandle(0x16006415, 2) == 0x0000000216006415ULL,
        "Clipboard and WSFW collection identities address their own alias bindings, not quest scripts");
    check(AliasHandle(0x123, 0) == 0x123 && !AliasHandle(0, 1) &&
        !AliasHandle(0x123, 0xFFFF) && !AliasHandle(0x123, 0x10007),
        "alias zero is valid; absent owners, the form sentinel and truncated alias IDs cannot qualify");
    check(ScriptAttachment(true, "Alias", collection) == Reason::Eligible &&
        ScriptAttachment(true, "RefCollectionAlias", collection) == Reason::Eligible,
        "native collection wrappers alone do not make scriptless membership a gameplay script");
    check(ScriptAttachment(true, "MiscObject", miscBase) == Reason::Eligible &&
        ScriptAttachment(true, "Form", miscBase) == Reason::Eligible &&
        ScriptAttachment(true, "MiscObject", form) == Reason::Script &&
        ScriptAttachment(true, "MiscObject", collection) == Reason::Script,
        "build 138 clutter wrappers qualify only on a validated MISC base, never a reference or alias");
    for (const auto domain : {form, miscBase, collection}) {
        for (const auto name : {"DLC06:PipboyMiscItemScript", "CustomCollectionScript", "ReferenceAlias", "CustomMiscObjectScript"}) {
            check(ScriptAttachment(true, name, domain) == Reason::Script,
                "Pip-Boys, custom scripts and non-collection alias wrappers retain full pacing in every domain");
        }
        check(ScriptAttachment(false, "MiscObject", domain) == Reason::Unknown &&
            ScriptAttachment(true, "", domain) == Reason::Unknown,
            "invalid or unnamed script objects never qualify, including MISC base wrappers");
    }
    check(ScriptAttachment(true, "ObjectReference", collection) == Reason::Script &&
        ScriptAttachment(true, "Form", collection) == Reason::Script &&
        ScriptAttachment(true, "RefCollectionAlias", form) == Reason::Script &&
        ScriptAttachment(true, "Alias", form) == Reason::Script &&
        ScriptAttachment(true, "RefCollectionAlias", miscBase) == Reason::Script &&
        ScriptAttachment(true, "Alias", miscBase) == Reason::Script,
        "a wrapper exemption is restricted to the inspected native handle domain");
    check(ScriptAttachment(false, "RefCollectionAlias", collection) == Reason::Unknown &&
        ScriptAttachment(true, "", collection) == Reason::Unknown,
        "invalid or unnamed collection script objects never qualify for shorter pacing");
    for (const auto cost : {0ULL, 2000ULL, 8000ULL, 16000ULL, 25000ULL, 500000ULL}) {
        check(Delay(false, 1, cost, 20, 64) == 100, "protected objects always retain the full cooldown regardless of cost");
        check(Delay(true, 1, cost, std::nullopt, 64) == 100 && Delay(true, 1, cost, 65, 64) == 100,
            "missing or elevated pressure cannot receive an adaptive shortcut");
    }
    check(Delay(true, 1, 8000, 20, 64) == 16 && Delay(true, 1, 8001, 20, 64) == 32 &&
        Delay(true, 1, 16000, 20, 64) == 32 && Delay(true, 1, 16001, 20, 64) == 50 &&
        Delay(true, 1, 25000, 20, 64) == 50 && Delay(true, 1, 25001, 20, 64) == 100,
        "adaptive cooldown increases at measured cost boundaries and never becomes zero");
    check(Delay(true, 0, 1, 20, 64) == 100, "refresh-only, skipped-only and pressure-wait slices keep the full interval");
    {
        Cooldown cooldown;
        check(cooldown.Ready(0), "first task needs no artificial cooldown");
        cooldown.Completed(1017, 100);
        check(!cooldown.Ready(1116) && cooldown.Ready(1117), "protected cooldown is measured from actual engine completion");
        check(cooldown.PollDelay(false, 1020) == 97 && cooldown.PollDelay(true, 1020) == 10,
            "coordinator waits the remaining cooldown and only polls pending work");
        cooldown.Completed(1200, 16);
        check(!cooldown.Ready(1215) && cooldown.Ready(1216), "short cooldown cannot queue early");
        cooldown.Completed(1300, 100);
        check(!cooldown.Ready(1399), "an excluded object restores full delay after an eligible object");
    }
    {
        using namespace Clipboard::PerformanceBatch;
        ScrapBackpressure pressure;
        check(pressure.Observe(20, false, 0) == ScrapAdmission::Wait &&
            pressure.Observe(20, false, 500) == ScrapAdmission::Submit, "adaptive run retains initial quiet admission");
        pressure.Dispatched(500);
        check(pressure.Observe(140, false, 516) == ScrapAdmission::Wait,
            "pressure rising after a short cooldown still stops submission");
        check(pressure.Observe(20, false, 616) == ScrapAdmission::Wait &&
            pressure.Observe(20, false, 1116) == ScrapAdmission::Submit,
            "adaptive run retains the pressure recovery quiet period");
        pressure.Dispatched(1116);
        for (std::uint64_t now = 1216; now < 6216; now += 100) {
            check(pressure.Observe(20, true, now) == ScrapAdmission::Wait, "final quiet cannot be shortened by fast pacing");
        }
        check(pressure.Observe(20, true, 6216) == ScrapAdmission::Complete, "full final quiet still completes");
    }
}
