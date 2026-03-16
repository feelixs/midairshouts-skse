#include "pch.h"

namespace logger = SKSE::log;

// ---------------------------------------------------------------------------
// MidAirShouts
//
// Removes vanilla restrictions that prevent the player from shouting while
// swimming, casting a spell, or in the tailFall (long-fall) state.
//
// Swimming / casting: blocked by ActorMagicCaster::CheckCast returning a
//   CannotCastReason — cleared by CheckCastHook.
//
// Falling / tailFall: ActorMagicCaster::Func20 (0x5b1bc0) contains an
//   early-exit that aborts voice casts when tailFallCheck (0x6c6760, called
//   at 0x5b1bd5) returns non-zero.  TailFallCheckHook patches both known
//   call sites to always return 0, so RequestCastImpl is reached normally
//   and RequestCastHook fires the shout animation.
//
// tailFall extra blocker: the game re-sends JumpFall(690) every frame while
//   the tailFall physics condition holds.  The JumpFall wildcard in
//   RootBehaviorGraph re-enters JumpFallState (stateId=2) from Default_State,
//   firing the enterNotifyEvent InterruptCast(371) which cancels the pending
//   voice cast.  JumpFallNotifyHook intercepts actor->NotifyAnimationGraph for
//   the player and suppresses "JumpFall" during the brief shout window.
// ---------------------------------------------------------------------------

namespace {

    // -----------------------------------------------------------------------
    // JumpFallNotifyHook
    //
    // Hooks IAnimationGraphManagerHolder::NotifyAnimationGraph (vtable slot
    // 0x01) on the PlayerCharacter sub-vtable (VTABLE_PlayerCharacter[3]).
    //
    // When s_suppress is true, "JumpFall" events are silently dropped so the
    // behavior graph cannot transition back to JumpFallState (which would fire
    // InterruptCast and cancel the pending voice cast).
    //
    // s_suppress is set by RequestCastHook when a tailFall shout begins and
    // cleared after 1500 ms by the restore callback.
    // -----------------------------------------------------------------------
    struct JumpFallNotifyHook {
        static bool thunk(RE::IAnimationGraphManagerHolder* a_this, const RE::BSFixedString& a_eventName)
        {
            if (s_suppress && a_eventName == "JumpFall") {
                logger::trace("JumpFallNotifyHook: suppressing JumpFall (shout window active)");
                return true;
            }
            return func(a_this, a_eventName);
        }
        static inline REL::Relocation<decltype(thunk)> func;
        static inline bool s_suppress = false;

        static void Install()
        {
            // IAnimationGraphManagerHolder is the 4th sub-vtable in TESObjectREFR
            // (offset 0x38, after TESForm/BSHandleRefObject/BSTEventSink).
            // NotifyAnimationGraph is slot 0x01 within that sub-vtable.
            REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_PlayerCharacter[3] };
            func = vtbl.write_vfunc(0x01, thunk);
            logger::info("JumpFallNotifyHook installed");
        }
    };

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
    //
    // tailFall case: additionally suppresses "JumpFall" notifications via
    // JumpFallNotifyHook and defers BeginCastVoice to the next tick so there
    // are no JumpFall events in flight when BeginCastVoice is processed.
    // -----------------------------------------------------------------------
    struct RequestCastHook {
        static void thunk(RE::ActorMagicCaster* a_this)
        {
            if (a_this->castingSource == RE::MagicSystem::CastingSource::kOther) {
                if (RE::Actor* a = a_this->GetCasterAsActor(); a && a->IsPlayerRef()) {
                    int cs = -1;
                    if (auto* ctrl = a->GetCharController(); ctrl)
                        cs = static_cast<int>(ctrl->context.currentState);
                    logger::trace("RequestCastHook: called, ctrl state={}", cs);
                }
            }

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
            bool isTailFallAnim = false;
            if (isFalling) {
                RE::NiPoint3 vel{};
                actor->GetLinearVelocity(vel);
                constexpr float kTailFallThreshold = -500.0f;
                isTailFallAnim = vel.z < kTailFallThreshold;
            }

            if (isTailFallAnim) {
                // Suppress per-frame JumpFall notifications so the behavior graph
                // cannot return to JumpFallState (which would fire InterruptCast and
                // cancel the cast) between now and when BeginCastVoice is processed.
                // Defer BeginCastVoice to the next tick so no JumpFall events are
                // in-flight when the behavior update runs.
                JumpFallNotifyHook::s_suppress = true;
                logger::trace("RequestCastHook: tailFall — JumpFall suppressed, deferring BeginCastVoice");
                auto h = actor->GetHandle();
                SKSE::GetTaskInterface()->AddTask([h]() {
                    const auto a = h.get();
                    if (!a) return;
                    // If InterruptCast fired in the previous tick and cancelled the cast,
                    // bVoiceReady is back to true — re-initiate before sending BeginCastVoice.
                    bool voiceReady = true;
                    a->GetGraphVariableBool("bVoiceReady", voiceReady);
                    logger::trace("RequestCastHook: deferred tailFall — bVoiceReady={}", voiceReady);
                    if (voiceReady) {
                        auto* caster = static_cast<RE::ActorMagicCaster*>(
                            a->GetMagicCaster(RE::MagicSystem::CastingSource::kOther));
                        if (caster)
                            func(caster);  // original RequestCastImpl, not thunk — no recursion
                    }
                    a->NotifyAnimationGraph("BeginCastVoice");
                    a->NotifyAnimationGraph("BeginCastVoice");
                });
            } else {
                logger::trace("RequestCastHook: sending BeginCastVoice×2");
                actor->NotifyAnimationGraph("BeginCastVoice");
                actor->NotifyAnimationGraph("BeginCastVoice");
            }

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

                    JumpFallNotifyHook::s_suppress = false;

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
                        logger::trace("RequestCastHook: restoring JumpFall state");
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

            if (a_reason && a_spell) {
                RE::Actor* caster = a_this->GetCasterAsActor();
                if (caster && caster->IsPlayerRef()) {
                    auto spellType = a_spell->GetSpellType();
                    if (spellType == RE::MagicSystem::SpellType::kVoicePower) {
                        logger::trace("CheckCastHook: caller offset {:08X}",
                            reinterpret_cast<std::uintptr_t>(_ReturnAddress()) - REL::Module::get().base());
                        using Reason = RE::MagicSystem::CannotCastReason;
                        if (!result) {
                            if (*a_reason == Reason::kRangedUnderWater ||
                                *a_reason == Reason::kShoutWhileCasting) {
                                logger::trace("CheckCastHook: bypassing reason {} for VoicePower",
                                    static_cast<int>(*a_reason));
                                *a_reason = Reason::kOK;
                                result = true;
                            } else {
                                logger::trace("CheckCastHook: VoicePower blocked, unhandled reason {}",
                                    static_cast<int>(*a_reason));
                            }
                        } else {
                            logger::trace("CheckCastHook: VoicePower allowed (kOK)");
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

    // -----------------------------------------------------------------------
    // TailFallCheckHook
    //
    // Patches two call sites of tailFallCheck (0x6c6760) using write_call<5>:
    //
    // 1) 0x5b1bd5 — inside ActorMagicCaster::Func20 (0x5b1bc0).
    //    Early-exit guard that aborts voice casts before RequestCastImpl is
    //    reached.  Returning 0 allows RequestCastImpl to run normally.
    //
    // 2) 0x5c7107 — inside the shout availability gate (0x5c70b0).
    //    Gate returns 0 (blocked) for all shouts when tailFallCheck != 0,
    //    which causes the behavior graph's 1hm_behavior to silently skip
    //    the BeginCastVoice animation even after RequestCastImpl runs.
    //    Returning 0 makes the gate return 1 (allowed) in tailFall.
    // -----------------------------------------------------------------------
    struct TailFallCheckHook {
        static int thunk() { return 0; }
        static inline REL::Relocation<decltype(thunk)> func;

        static void Install()
        {
            REL::Relocation<std::uintptr_t> site1{ REL::Offset(0x5b1bd5) };
            func = SKSE::GetTrampoline().write_call<5>(
                site1.address(), reinterpret_cast<std::uintptr_t>(thunk));

            REL::Relocation<std::uintptr_t> site2{ REL::Offset(0x5c7107) };
            SKSE::GetTrampoline().write_call<5>(
                site2.address(), reinterpret_cast<std::uintptr_t>(thunk));

            logger::info("TailFallCheckHook installed (2 sites)");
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

    SKSE::AllocTrampoline(32);  // TailFallCheckHook: 2× write_call<5> = 28B

    SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* msg) {
        if (msg->type == SKSE::MessagingInterface::kDataLoaded) {
            JumpFallNotifyHook::Install();
            RequestCastHook::Install();
            CheckCastHook::Install();
            TailFallCheckHook::Install();
            logger::info("MidAirShouts hooks installed");
        }
    });

    return true;
}
