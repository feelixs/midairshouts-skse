#include "pch.h"

namespace logger = SKSE::log;

// ---------------------------------------------------------------------------
// MidAirShouts
//
// Removes vanilla restrictions that prevent the player from shouting while
// swimming or casting a spell. These two conditions are enforced via
// ActorMagicCaster::CheckCast, which returns a CannotCastReason code.
//
// Falling: the check for that lives somewhere in ShoutHandler::ProcessButton
// and requires Ghidra analysis — added separately once located.
// ---------------------------------------------------------------------------

namespace {

    // -----------------------------------------------------------------------
    // CheckCastHook
    //
    // Hooks ActorMagicCaster::CheckCast (vtable slot 0x0A).
    // When the caster is the player and the spell is a VoicePower, we clear
    // the two reason codes that block shouting while swimming or casting:
    //   kRangedUnderWater  (3) — player is submerged
    //   kShoutWhileCasting (7) — player has a spell actively charging/casting
    // -----------------------------------------------------------------------
    // -----------------------------------------------------------------------
    // RequestCastHook — diagnostic only
    //
    // Hooks ActorMagicCaster::RequestCastImpl (vtable slot 0x03) to confirm
    // whether the voice caster ever reaches this point when the player tries
    // to shout while a spell is actively being cast.
    // -----------------------------------------------------------------------
    // -----------------------------------------------------------------------
    // AnimGraphHook — diagnostic only
    //
    // Logs every NotifyAnimationGraph event sent to the player so we can see
    // exactly which event name fires during a normal ground shout.
    // That event is what we'll need to replay for mid-air/swimming shouts.
    // -----------------------------------------------------------------------
    struct AnimGraphHook {
        static bool thunk(RE::IAnimationGraphManagerHolder* a_this, const RE::BSFixedString& a_event)
        {
            // IAnimationGraphManagerHolder is a base of Actor — cast up to check
            auto* actor = skyrim_cast<RE::Actor*>(a_this);
            if (actor && actor->IsPlayerRef()) {
                logger::trace("AnimGraph event: '{}'", a_event.c_str());
            }
            return func(a_this, a_event);
        }
        static inline REL::Relocation<decltype(thunk)> func;

        static void Install()
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_IAnimationGraphManagerHolder[0] };
            func = vtbl.write_vfunc(0x01, thunk);
            logger::info("AnimGraphHook installed");
        }
    };

    struct RequestCastHook {
        static void thunk(RE::ActorMagicCaster* a_this)
        {
            RE::Actor* caster = a_this->GetCasterAsActor();
            bool       isPlayer = caster && caster->IsPlayerRef();
            logger::trace("RequestCastImpl: source={} state={} isPlayer={}",
                static_cast<int>(a_this->castingSource),
                static_cast<int>(a_this->state.underlying()),
                isPlayer);
            func(a_this);
        }
        static inline REL::Relocation<decltype(thunk)> func;

        static void Install()
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_ActorMagicCaster[0] };
            func = vtbl.write_vfunc(0x03, thunk);
            std::uintptr_t base       = REL::Module::get().base();
            std::uintptr_t ghidraAddr = func.address() - base + 0x140000000;
            logger::info("RequestCastImpl Ghidra addr: 0x{:X}", ghidraAddr);
        }
    };

    struct CheckCastHook {
        static bool thunk(
            RE::ActorMagicCaster*               a_this,
            RE::MagicItem*                      a_spell,
            bool                                a_dualCast,
            float*                              a_effectStrength,
            RE::MagicSystem::CannotCastReason*  a_reason,
            bool                                a_useBaseValueForCost)
        {
            bool result = func(a_this, a_spell, a_dualCast, a_effectStrength, a_reason, a_useBaseValueForCost);

            if (!result && a_reason && a_spell) {
                // Only bypass for the player's voice powers
                RE::Actor* caster = a_this->GetCasterAsActor();
                if (caster && caster->IsPlayerRef()) {
                    auto spellType = a_spell->GetSpellType();
                    if (spellType == RE::MagicSystem::SpellType::kVoicePower) {
                        using Reason = RE::MagicSystem::CannotCastReason;
                        if (*a_reason == Reason::kRangedUnderWater ||
                            *a_reason == Reason::kShoutWhileCasting) {
                            logger::trace("CheckCastHook: bypassing reason {} for VoicePower",
                                static_cast<int>(*a_reason));
                            *a_reason = Reason::kOK;
                            result = true;
                        }
                    }
                }
            }

            return result;
        }
        static inline REL::Relocation<decltype(thunk)> func;

        static void Install()
        {
            // ActorMagicCaster vtable slot 0x0A = CheckCast
            // VTABLE_ActorMagicCaster[0] is the primary vtable (CastingSource::kLeftHand base)
            REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_ActorMagicCaster[0] };
            func = vtbl.write_vfunc(0x0A, thunk);
            logger::info("CheckCastHook installed");
        }
    };

}  // namespace

// ---------------------------------------------------------------------------
// SKSE plugin boilerplate
// ---------------------------------------------------------------------------

void InitLogger()
{
    auto path = SKSE::log::log_directory();
    if (!path) {
        SKSE::stl::report_and_fail("Unable to locate SKSE log directory.");
    }
    *path /= SKSE::PluginDeclaration::GetSingleton()->GetName();
    *path += L".log";

    auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
    auto log  = std::make_shared<spdlog::logger>("global", std::move(sink));

    log->set_level(spdlog::level::trace);   // trace during development
    log->flush_on(spdlog::level::trace);

    spdlog::set_default_logger(std::move(log));
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
    SKSE::Init(a_skse);
    InitLogger();

    auto* plugin = SKSE::PluginDeclaration::GetSingleton();
    logger::info("MidAirShouts v{} loading", plugin->GetVersion());

    SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* msg) {
        if (msg->type == SKSE::MessagingInterface::kDataLoaded) {
            AnimGraphHook::Install();
            RequestCastHook::Install();
            CheckCastHook::Install();
            logger::info("MidAirShouts hooks installed");
        }
    });

    return true;
}
