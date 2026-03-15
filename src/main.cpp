#include "pch.h"
#include "shouts/whirlwind_sprint.h"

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
    // RequestCastHook
    //
    // Hooks ActorMagicCaster::RequestCastImpl (vtable slot 0x03).
    //
    // For the player's voice caster (source == kOther) while swimming or
    // falling, the 1hm_behavior sub-behavior is not active so its
    // EvaluateBeginCast modifier never fires the BeginCast animation event.
    // We fire it directly here after the original runs, which causes the
    // shout animation (and its keyframe-driven audio) to play.
    // -----------------------------------------------------------------------
    struct RequestCastHook {
        static void thunk(RE::ActorMagicCaster* a_this)
        {
            // Evaluate conditions BEFORE calling the original.
            // RequestCastImpl sets bVoiceReady = false as part of cast initiation, so
            // we can't check it after.  No cooldown guard is needed here: if the shout
            // is on cooldown, CheckCast returns a reason we don't bypass, so
            // RequestCastImpl is never called and this hook never fires.
            bool fireAnim   = false;
            bool isSwimming = false;
            bool isFalling  = false;

            if (a_this->castingSource == RE::MagicSystem::CastingSource::kOther) {
                RE::Actor* actor = a_this->GetCasterAsActor();
                if (actor && actor->IsPlayerRef()) {
                    auto* state = actor->AsActorState();
                    if (state) {
                        // RequestCastImpl is called even during cooldown (the charge-up
                        // animation triggers it).  Don't fire BeginCastVoice then — it
                        // would interrupt the animation needed for the next CheckCast.
                        auto* pc = RE::PlayerCharacter::GetSingleton();
                        const bool onCooldown = pc && pc->GetVoiceRecoveryTime() > 0.0f;

                        if (!onCooldown) {
                            isSwimming = state->IsSwimming();
                            if (auto* ctrl = actor->GetCharController(); ctrl) {
                                auto cs = ctrl->context.currentState;
                                isFalling = (cs == RE::hkpCharacterStateType::kJumping ||
                                             cs == RE::hkpCharacterStateType::kInAir);
                            }
                            fireAnim = isSwimming || isFalling;
                        }
                    }
                }
            }

            func(a_this);

            if (!fireAnim)
                return;

            RE::Actor* actor = a_this->GetCasterAsActor();
            if (!actor)
                return;

            logger::trace("RequestCastHook: firing shout anim for {} player",
                isSwimming ? "swimming" : "falling");
            // The Nemesis wildcard on BeginCastVoice transitions the root state machine
            // to Default_State (activating 1hm_behavior), but consumes the event in the
            // process.  Firing it a second time delivers it to 1hm_behavior already in
            // Default_State, which triggers the shout animation and its keyframe-driven audio.
            actor->NotifyAnimationGraph("BeginCastVoice"); // consumed → transition to Default_State
            actor->NotifyAnimationGraph("BeginCastVoice"); // handled by 1hm_behavior → animation + audio

            if (isFalling)
                WhirlwindSprint::HandleMidAirCast(actor);

            // Restore animation state after the shout completes.
            // AddTask re-enqueues drain synchronously in the same game tick — using one
            // to poll would block the main thread.  Instead, sleep on a background thread
            // and schedule a single restore task when the time has elapsed.
            auto handle = actor->GetHandle();
            std::thread([handle]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                SKSE::GetTaskInterface()->AddTask([handle]() {
                    const auto actor = handle.get();
                    if (!actor) return;

                    // If the shout active window is still open, the behavior graph will
                    // clean up naturally — don't interfere.
                    bool graceActive = false;
                    actor->GetGraphVariableBool("bVoiceGracePeriod", graceActive);
                    if (graceActive) return;

                    auto* state = actor->AsActorState();
                    if (!state) return;
                    const bool stillSwimming = state->IsSwimming();

                    RE::hkpCharacterStateType cs = RE::hkpCharacterStateType::kOnGround;
                    if (auto* ctrl = actor->GetCharController(); ctrl)
                        cs = ctrl->context.currentState;
                    const bool stillInAir = (cs == RE::hkpCharacterStateType::kJumping ||
                                             cs == RE::hkpCharacterStateType::kInAir);

                    if (stillSwimming) {
                        logger::trace("RequestCastHook: restoring swim state");
                        actor->NotifyAnimationGraph("SwimStart");
                    } else if (stillInAir) {
                        logger::trace("RequestCastHook: restoring fall state");
                        actor->NotifyAnimationGraph("JumpFall");
                    }
                });
            }).detach();
        }
        static inline REL::Relocation<decltype(thunk)> func;

        static void Install()
        {
            REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_ActorMagicCaster[0] };
            func = vtbl.write_vfunc(0x03, thunk);
            logger::info("RequestCastHook installed");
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
            RequestCastHook::Install();
            CheckCastHook::Install();
            logger::info("MidAirShouts hooks installed");
        }
    });

    return true;
}
