#pragma once

namespace WhirlwindSprint {

    // Called from RequestCastHook when the player casts a voice power while falling.
    // Checks whether the equipped shout is Whirlwind Sprint and, if so, applies the
    // forward impulse the root motion system would normally provide on the ground.
    void HandleMidAirCast(RE::Actor* a_actor);

}
