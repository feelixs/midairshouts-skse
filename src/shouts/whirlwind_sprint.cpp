#include "whirlwind_sprint.h"

namespace logger = SKSE::log;

namespace WhirlwindSprint {

namespace {

    // TESShout form ID for Whirlwind Sprint in Skyrim.esm.
    // GetCurrentSpell(kOther) returns the per-tier SpellItem, so we check via the
    // parent shout form on the player's currently selected power instead.
    constexpr RE::FormID kWhirlwindSprintFormID = 0x0002F7BA;

    bool IsWhirlwindSprintEquipped(RE::Actor* a_actor) {
        // selectedPower is the TESShout (or standalone power) form the player has
        // equipped — compare its form ID directly, no spell → shout walk needed.
        const auto* power = a_actor->GetActorRuntimeData().selectedPower;
        if (!power) {
            logger::trace("WhirlwindSprint: no selected power");
            return false;
        }
        logger::trace("WhirlwindSprint: selected power {:08X} ({})",
            power->GetFormID(), power->GetName());
        return power->GetFormID() == kWhirlwindSprintFormID;
    }

}

void HandleMidAirCast(RE::Actor* a_actor) {
    logger::trace("WhirlwindSprint: HandleMidAirCast called");
    if (!IsWhirlwindSprintEquipped(a_actor)) {
        logger::trace("WhirlwindSprint: shout is not Whirlwind Sprint, skipping");
        return;
    }

    auto* ctrl = a_actor->GetCharController();
    if (!ctrl) return;
    const auto cs = ctrl->context.currentState;
    if (cs != RE::hkpCharacterStateType::kJumping &&
        cs != RE::hkpCharacterStateType::kInAir) {
        logger::trace("WhirlwindSprint: player is not in air, skipping");
        return;
    }

    const float yaw = a_actor->data.angle.z;
    RE::NiPoint3 curVel{};
    a_actor->GetLinearVelocity(curVel);

    RE::hkVector4 vel{
        -std::sin(yaw) * 1000.f,  // X east/west
         std::cos(yaw) * 1000.f,  // Y north/south
         curVel.z,                 // preserve Z so gravity continues
         0.f
    };

    logger::trace("WhirlwindSprint: applying mid-air impulse ({:.1f}, {:.1f})",
        vel.quad.m128_f32[0], vel.quad.m128_f32[1]);
    a_actor->ApplyCurrent(0.6f, vel);
}

}
