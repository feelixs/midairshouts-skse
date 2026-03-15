#include "whirlwind_sprint.h"

namespace logger = SKSE::log;

namespace WhirlwindSprint {

namespace {

    // TESShout form ID for Whirlwind Sprint in Skyrim.esm.
    // GetCurrentSpell(kOther) returns the per-tier SpellItem, so we check via the
    // parent shout form on the player's currently selected power instead.
    constexpr RE::FormID kWhirlwindSprintFormID = 0x0003F9EC;

    bool IsWhirlwindSprintEquipped() {
        auto* pc = RE::PlayerCharacter::GetSingleton();
        if (!pc) return false;
        auto* power = pc->GetCurrentSpell(RE::MagicSystem::CastingSource::kOther);
        if (!power) return false;
        // The SpellItem for each word tier has an associated TESShout as its source.
        // Walk up to the parent shout and compare form IDs.
        auto* spell = power->As<RE::SpellItem>();
        if (!spell) return false;
        auto* shout = spell->GetAssociatedShout();
        return shout && shout->GetFormID() == kWhirlwindSprintFormID;
    }

}

void HandleMidAirCast(RE::Actor* a_actor) {
    if (!IsWhirlwindSprintEquipped()) return;

    auto* ctrl = a_actor->GetCharController();
    if (!ctrl) return;
    const auto cs = ctrl->context.currentState;
    if (cs != RE::hkpCharacterStateType::kJumping &&
        cs != RE::hkpCharacterStateType::kInAir)
        return;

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
