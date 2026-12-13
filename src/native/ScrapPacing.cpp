// SPDX-License-Identifier: GPL-3.0-or-later
#include "PCH.h"
#include "ScrapPacing.h"
#include "EngineTaskDispatch.h"

#include <array>
#include <span>

namespace Clipboard::ScrapPacing
{
    namespace
    {
        struct Value
        {
            std::uint32_t id;
            std::string_view name;
            Reason reason;
        };

        // Engine-built actor values. Verify identity at use, not just FormID.
        // See DESTROY_ADAPTIVE136_2026_12_10.md for offline registration evidence.
        constexpr Value values[]{
            {0x32E, "PowerGenerated", Reason::Power},
            {0x32F, "PowerRadiation", Reason::Power},
            {0x330, "PowerRequired", Reason::Power},
            {0x331, "Food", Reason::Resource},
            {0x332, "Water", Reason::Resource},
            {0x333, "Safety", Reason::Resource},
            {0x334, "Bed", Reason::Resource},
            {0x354, "WorkshopSnapTransmitsPower", Reason::Power},
            {0x2D0, "WorkshopPowerConnection", Reason::Power},
        };

        constexpr std::size_t kMaxAliases = 32;
        // Official F4SE kFormType_RefCollectionAlias; audited in the four
        // supported-family fixtures. This is a VM type, not a TESForm type.
        constexpr std::uint32_t kCollectionAliasVMType = 165;

        class TryReadLock
        {
        public:
            explicit TryReadLock(RE::BSReadWriteLock& lock) : held(lock.try_lock_read() ? &lock : nullptr) {}
            ~TryReadLock() { if (held) { held->unlock_read(); } }
            TryReadLock(const TryReadLock&) = delete;
            TryReadLock& operator=(const TryReadLock&) = delete;
            explicit operator bool() const noexcept { return held != nullptr; }
        private:
            RE::BSReadWriteLock* held;
        };

        struct AliasSnapshot
        {
            std::array<std::uint64_t, kMaxAliases> handles{};
            std::size_t count{};
        };

        Reason ExtraAttachments(RE::TESObjectREFR& reference, AliasSnapshot& aliases)
        {
            // Hold the extra list while copying identities; alias/quest pointers
            // never escape these scopes. No VM map lock is nested with them.
            auto& extras = *reference.extraList;
            static_assert(offsetof(RE::ExtraDataList, extraData) == 0x8);
            static_assert(offsetof(RE::ExtraDataList, extraRWLock) == 0x20);
            const TryReadLock extraLock{extras.extraRWLock};
            if (!extraLock) { return Reason::Unknown; }
            if (extras.extraData.HasType(RE::EXTRA_DATA_TYPE::kPowerLinks)) { return Reason::Power; }
            if (!extras.extraData.HasType(RE::ExtraAliasInstanceArray::TYPE)) { return Reason::Eligible; }
            auto* extra = static_cast<RE::ExtraAliasInstanceArray*>(extras.extraData.GetByType(RE::ExtraAliasInstanceArray::TYPE));
            if (!extra) { return Reason::Unknown; }
            static_assert(offsetof(RE::ExtraAliasInstanceArray, aliasArray) == 0x18);
            static_assert(offsetof(RE::ExtraAliasInstanceArray, aliasArrayLock) == 0x30);
            const TryReadLock aliasLock{extra->aliasArrayLock};
            if (!aliasLock) { return Reason::Unknown; }
            if (extra->aliasArray.size() > kMaxAliases ||
                (extra->aliasArray.size() != 0 && !extra->aliasArray.data())) { return Reason::Unknown; }
            static_assert(offsetof(RE::BGSRefAliasInstanceData, quest) == 0x0);
            static_assert(offsetof(RE::BGSRefAliasInstanceData, alias) == 0x8);
            static_assert(sizeof(RE::BGSRefAliasInstanceData) == 0x18);
            static_assert(offsetof(RE::BGSBaseAlias, owningQuest) == 0x10);
            static_assert(offsetof(RE::BGSBaseAlias, aliasID) == 0x18);
            for (const auto& entry : extra->aliasArray) {
                const RE::BGSBaseAlias* alias = entry.alias;
                if (!alias || !entry.quest || alias->owningQuest != entry.quest ||
                    !entry.quest->Is(RE::ENUM_FORM_ID::kQUST) || entry.quest->IsDeleted()) { return Reason::Unknown; }
                // Linked/forced aliases and quest-object aliases keep the full
                // delay; this exception is only for ordinary collection membership.
                if (alias->flags.any(RE::BGSBaseAlias::FLAGS::kExternalLink,
                    RE::BGSBaseAlias::FLAGS::kForcedFromAlias, RE::BGSBaseAlias::FLAGS::kQuestObject)) {
                    return Reason::Script;
                }
                const auto handle = AliasHandle(entry.quest->formID, alias->aliasID);
                if (!handle) { return Reason::Unknown; }
                aliases.handles[aliases.count++] = *handle;
            }
            return Reason::Eligible;
        }

        Reason Scripts(RE::TESObjectREFR& reference, const AliasSnapshot& aliases)
        {
            auto* game = RE::GameVM::GetSingleton();
            if (!game) { return Reason::Unknown; }
            const auto vm = game->GetVM();
            if (!vm) { return Reason::Unknown; }
            static_assert(offsetof(RE::GameVM, fragmentSystem) == 0x368);
            static_assert(offsetof(RE::GameScript::FragmentSystem, boundScripts) == 0x150);
            static_assert(offsetof(RE::GameScript::FragmentSystem, kBindInfoSpinLock) == 0x180);
            {
                auto& authored = game->fragmentSystem;
                const std::unique_lock lock{ authored.kBindInfoSpinLock, std::try_to_lock };
                if (!lock.owns_lock()) { return Reason::Unknown; }
                if (authored.boundScripts.find(reference.formID) != authored.boundScripts.end() ||
                    authored.boundScripts.find(reference.data.objectReference->formID) != authored.boundScripts.end()) {
                    return Reason::Script;
                }
            }
            const auto& handles = vm->GetObjectHandlePolicy();
            const auto refHandle = handles.GetHandleForObject(RE::BSScript::GetVMTypeID<RE::TESObjectREFR>(), &reference);
            const auto* base = reference.data.objectReference;
            const auto baseHandle = handles.GetHandleForObject(static_cast<std::uint32_t>(base->GetFormType()), base);
            if (refHandle == handles.EmptyHandle() || baseHandle == handles.EmptyHandle() ||
                !handles.IsHandleObjectAvailable(refHandle) || !handles.IsHandleObjectAvailable(baseHandle)) {
                return Reason::Unknown;
            }

            struct Target { std::uint64_t handle; ScriptDomain domain; };
            const auto baseDomain = base->Is(RE::ENUM_FORM_ID::kMISC) ? ScriptDomain::MiscBase : ScriptDomain::Form;
            std::array<Target, kMaxAliases + 2> storage{{{refHandle, ScriptDomain::Form}, {baseHandle, baseDomain}}};
            for (std::size_t i = 0; i < aliases.count; ++i) {
                const auto handle = aliases.handles[i];
                if (!handles.IsHandleObjectAvailable(handle)) { return Reason::Unknown; }
                if (!handles.HandleIsType(kCollectionAliasVMType, handle)) { return Reason::Script; }
                storage[i + 2] = {handle, ScriptDomain::CollectionAlias};
            }
            const std::span<const Target> targets{storage.data(), aliases.count + 2};

            // Authored bindings on the placed reference, its base, or any
            // collection alias remain protected even if instantiation failed.
            // The owning quest is not a member's script target. Alias VMAD
            // definitions live in this handle-keyed bind-policy map; the
            // fragment-system form cache above does not hold alias definitions.
            auto& bindings = vm->GetObjectBindPolicy();
            if (&bindings != &game->objectBindPolicy) { return Reason::Unknown; }
            static_assert(offsetof(RE::BSScript::ObjectBindPolicy, attachedScriptsLock) == 0x18);
            static_assert(offsetof(RE::BSScript::ObjectBindPolicy, attachedScripts) == 0x20);
            {
                const std::unique_lock lock{ bindings.attachedScriptsLock, std::try_to_lock };
                if (!lock.owns_lock()) { return Reason::Unknown; }
                for (const auto& target : targets) {
                    const auto found = bindings.attachedScripts.find(target.handle);
                    // Pinned BSTSmallSharedArray::empty() has inverted semantics;
                    // read its size directly and never copy its owned storage.
                    if (found != bindings.attachedScripts.end() && found->second.size() != 0) { return Reason::Script; }
                }
            }
            {
                auto& pending = game->objectBindPolicy;
                static_assert(offsetof(RE::GameScript::ObjectBindPolicy, queueLock) == 0x50);
                static_assert(offsetof(RE::GameScript::ObjectBindPolicy, queuedObjects) == 0x60);
                static_assert(offsetof(RE::GameScript::ObjectBindPolicy, queuedAliases) == 0x90);
                const std::unique_lock lock{ pending.queueLock, std::try_to_lock };
                if (!lock.owns_lock()) { return Reason::Unknown; }
                // Alias bindings can wait for an available script type before
                // creating a queued object. Bound the scan and never bind one.
                if (aliases.count != 0 && (pending.queuedAliases.size() > 1024 ||
                    (pending.queuedAliases.size() != 0 && !pending.queuedAliases.data()))) { return Reason::Unknown; }
                for (const auto& target : targets) {
                    const auto found = pending.queuedObjects.find(target.handle);
                    if (found != pending.queuedObjects.end() && found->second.size() != 0) { return Reason::Script; }
                    if (target.domain == ScriptDomain::CollectionAlias && std::find(pending.queuedAliases.begin(),
                        pending.queuedAliases.end(), target.handle) != pending.queuedAliases.end()) { return Reason::Script; }
                }
            }

            // Also catch runtime attachments. Bare native wrappers are created
            // by Papyrus reference marshalling and are not authored scripts.
            auto& internal = static_cast<RE::BSScript::Internal::VirtualMachine&>(*vm);
            static_assert(offsetof(RE::BSScript::Internal::VirtualMachine, attachedScriptsLock) == 0xBDF8);
            static_assert(offsetof(RE::BSScript::Internal::VirtualMachine, attachedScripts) == 0xBE00);
            const std::unique_lock lock{ internal.attachedScriptsLock, std::try_to_lock };
            if (!lock.owns_lock()) { return Reason::Unknown; }
            for (const auto& target : targets) {
                const auto found = internal.attachedScripts.find(target.handle);
                if (found == internal.attachedScripts.end()) { continue; }
                for (const auto& attached : found->second) {
                    const auto* object = attached.get();
                    const bool valid = object && object->IsConstructed() && object->IsInitialized() &&
                        object->IsValid() && object->type && object->type->Valid();
                    const auto* name = valid ? object->type->name.c_str() : nullptr;
                    const auto reason = ScriptAttachment(valid, name ? name : "", target.domain);
                    if (reason != Reason::Eligible) { return reason; }
                }
            }
            return Reason::Eligible;
        }
    }

    Reason Classify(RE::TESObjectREFR* reference) noexcept
    {
        try {
            if (!EngineTaskDispatch::InTask() || !reference || reference->IsDeleted() ||
                !reference->data.objectReference || !reference->extraList) { return Reason::Unknown; }
            // Start with ordinary static/movable clutter and loose misc items.
            // Actors, terminals, lights, furniture and other interactive types
            // keep the original delay even when their current values are zero.
            if (!reference->Is(RE::ENUM_FORM_ID::kREFR) ||
                !reference->data.objectReference->Is(RE::ENUM_FORM_ID::kSTAT, RE::ENUM_FORM_ID::kMSTT, RE::ENUM_FORM_ID::kMISC)) {
                return Reason::ObjectType;
            }
            AliasSnapshot aliases;
            const auto extraReason = ExtraAttachments(*reference, aliases);
            if (extraReason != Reason::Eligible) { return extraReason; }
            for (const auto& value : values) {
                const auto* av = RE::TESForm::GetFormByID<RE::ActorValueInfo>(value.id);
                // ActorValueInfo's std::function members grow on NG/AE; its
                // editor-ID field moves from +0x68 to +0x88. Use the reviewed
                // TESForm virtual getter instead of a vendor field offset.
                const auto* name = av ? av->GetFormEditorID() : nullptr;
                if (!name || std::string_view{name} != value.name) { return Reason::Unknown; }
                if (!IsZero(reference->GetActorValue(*av), reference->GetBaseActorValue(*av),
                    reference->GetPermanentActorValue(*av))) { return value.reason; }
            }
            return Scripts(*reference, aliases);
        } catch (...) { return Reason::Unknown; }
    }
}
