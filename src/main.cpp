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
// Falling / tailFall: tailFallCheck (0x6c6760) is called from 20+ sites
//   to gate shout casts, UI equips, camera, conditions, etc.
//   TailFallCheckHook hooks the function entry and returns 0 for the player
//   during the shout window, bypassing all callers at once.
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
    // AnimGraphEventHook
    //
    // Hooks BSTEventSink<BSAnimationGraphEvent>::ProcessEvent (vtable slot
    // 0x01) on PlayerCharacter sub-vtable [2] (offset 0x30 in TESObjectREFR).
    //
    // The behavior graph fires "InterruptCast" as an enterNotifyEvent every
    // time JumpFallState (stateId=2) is entered.  This cancels any pending
    // voice cast.  During the shout window (s_suppress=true) we drop
    // InterruptCast events so the cast survives the per-frame JumpFall
    // re-entry.
    // -----------------------------------------------------------------------
    struct AnimGraphEventHook {
        static RE::BSEventNotifyControl thunk(
            RE::BSTEventSink<RE::BSAnimationGraphEvent>* a_this,
            const RE::BSAnimationGraphEvent* a_event,
            RE::BSTEventSource<RE::BSAnimationGraphEvent>* a_source)
        {
            if (a_event) {
                if (s_suppress) {
                    logger::trace("AnimGraphEventHook: [{}]", a_event->tag.c_str());
                    if (a_event->tag == "InterruptCast") {
                        return RE::BSEventNotifyControl::kContinue;
                    }
                    if (a_event->tag == "Voice_SpellFire_Event") {
                        // The bVoiceReady modifier resets bVoiceReady=true every frame
                        // because JumpFall replaces the shout animation. Force it false
                        // so the spell fire handler sees the cast as still active.
                        if (auto* pc = RE::PlayerCharacter::GetSingleton())
                            pc->SetGraphVariableBool("bVoiceReady", false);
                        logger::trace("AnimGraphEventHook: Voice_SpellFire_Event — forced bVoiceReady=false");
                    }
                }
            }
            return func(a_this, a_event, a_source);
        }
        static inline REL::Relocation<decltype(thunk)> func;
        static inline bool s_suppress = false;

        static void Install()
        {
            // BSTEventSink<BSAnimationGraphEvent> is the 3rd sub-vtable
            // in TESObjectREFR (offset 0x30), ProcessEvent is slot 0x01.
            REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_PlayerCharacter[2] };
            func = vtbl.write_vfunc(0x01, thunk);
            logger::info("AnimGraphEventHook installed");
        }
    };

    // -----------------------------------------------------------------------
    // TailFallCheckHook
    //
    // Patches call sites of tailFallCheck (0x6c6760) using write_call<5>.
    // When s_suppress is true and the actor is the player, returns 0
    // (pretending tailFall is not active) so nothing can block the shout.
    // s_suppress is set by RequestCastHook during the shout window and
    // cleared after 1500 ms by the restore callback.
    //
    // Patched sites (cast-critical):
    //   0x5b1bd5 — Func20, aborts voice casts before RequestCastImpl
    //   0x5b1d35 — secondary cast gate (returns 1 if tailFall + type 0xb)
    //   0x5b09f6 — projectile launcher, early exit if tailFall
    //   0x5c7107 — shout availability gate (blocks BeginCastVoice anim)
    //   0x79f6e6 — shout charge handler (gates shout equip/fire)
    //   0x6b8fe5 — player state check
    // -----------------------------------------------------------------------
    struct TailFallCheckHook {
        static int thunk(RE::Actor* a_actor)
        {
            if (s_suppress && a_actor && a_actor->IsPlayerRef()) {
                return 0;
            }
            return func(a_actor);
        }
        static inline REL::Relocation<decltype(thunk)> func;
        static inline bool s_suppress = false;

        static void Install()
        {
            constexpr std::array sites{
                0x5b1bd5,  // Func20
                0x5b1d35,  // secondary cast gate
                0x5b09f6,  // projectile launcher
                0x5c7107,  // shout availability gate
                0x79f6e6,  // shout charge handler
                0x6b8fe5,  // player state check
            };
            for (std::size_t i = 0; i < sites.size(); ++i) {
                REL::Relocation<std::uintptr_t> site{ REL::Offset(sites[i]) };
                auto orig = SKSE::GetTrampoline().write_call<5>(
                    site.address(), reinterpret_cast<std::uintptr_t>(thunk));
                if (i == 0)
                    func = orig;  // all sites call the same original
            }
            logger::info("TailFallCheckHook installed ({} sites)", sites.size());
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
                // Suppress InterruptCast events from the behavior graph so the
                // per-frame JumpFall re-entry doesn't cancel the voice cast.
                // Also suppress tailFallCheck returns for C++ call sites.
                AnimGraphEventHook::s_suppress = true;
                TailFallCheckHook::s_suppress = true;
                logger::trace("RequestCastHook: tailFall — suppressed, sending BeginCastVoice×2");
            } else {
                logger::trace("RequestCastHook: sending BeginCastVoice×2");
            }
            actor->NotifyAnimationGraph("BeginCastVoice");
            actor->NotifyAnimationGraph("BeginCastVoice");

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

                    AnimGraphEventHook::s_suppress = false;
                    TailFallCheckHook::s_suppress = false;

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

    SKSE::AllocTrampoline(96);  // TailFallCheckHook: 6× write_call<5> = 84B + padding

    SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* msg) {
        if (msg->type == SKSE::MessagingInterface::kDataLoaded) {
            AnimGraphEventHook::Install();
            RequestCastHook::Install();
            CheckCastHook::Install();
            TailFallCheckHook::Install();
            logger::info("MidAirShouts hooks installed");
        }
    });

    return true;
}
