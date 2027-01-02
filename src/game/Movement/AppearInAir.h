// A player without a client (a bot) that comes into view in the middle of a jump: where on its arc is it?
// Pure, no core types: tools/appear_in_air/test_appear_in_air.cpp runs it alone. Used by Object::BuildMovementUpdate.
#ifndef MANGOS_APPEAR_IN_AIR_H
#define MANGOS_APPEAR_IN_AIR_H

#include <cstdint>

namespace AppearInAir
{
// As Movement::gravity (spline/util.cpp).
constexpr float GRAVITY = 19.29110527f;
// Longer than any jump or knockback: then the noted take-off is an old one.
constexpr std::int32_t LONGEST_MS = 10000;
// A take-off is announced at most this long before it happens (the bots' ShowJumpLeadMs ends at 300).
constexpr std::int32_t LONGEST_NOTICE_MS = 1000;

// Time since the take-off. False when none is noted (0) or it can't be this jump's. 0 when it is still to come.
// The clock may wrap in between.
inline bool SinceTakeOff(std::uint32_t takeOffMs, std::uint32_t nowMs, std::uint32_t& ms)
{
    if (!takeOffMs)
        return false;
    std::int32_t const passed = static_cast<std::int32_t>(nowMs - takeOffMs);
    if (passed > LONGEST_MS || passed < -LONGEST_NOTICE_MS)
        return false;
    ms = passed > 0 ? static_cast<std::uint32_t>(passed) : 0;
    return true;
}

// Time from the take-off to the top of the arc. startSpeed as in MovementInfo: negative is up.
inline std::uint32_t TopMs(float startSpeed)
{
    return startSpeed < 0.f ? static_cast<std::uint32_t>(-startSpeed / GRAVITY * 1000.f) : 0;
}
}

#endif
