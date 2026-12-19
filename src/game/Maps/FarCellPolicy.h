// K-6 / K-8 far-cell rate policy (pure; Map.cpp fills the facts). Tested by tools/far_cell_policy/test_far_rate.cpp:
//   cl /EHsc /std:c++17 /Isrc/game/Maps tools/far_cell_policy/test_far_rate.cpp
#pragma once

#include <cstdint>

namespace FarCellPolicy
{
enum FarRate : std::uint8_t { FAR_RATE_FAR, FAR_RATE_COMBAT, FAR_RATE_FULL };

// What Map.cpp's FarRateOf knows about one cell-marking source.
struct Facts
{
    bool realPlayer = false;             // source CELL_SRC_PLAYER (a client)
    bool player = false;                 // the object is a player
    bool playerLooksOrCharmed = false;   // that player has bind sight, or a player charms it
    bool botCombat = false;              // source CELL_SRC_BOT_COMBAT (a headless player in combat)
    bool viewers = false;                // someone looks through the object (its view point has viewers)
    bool creature = false;               // the object is a creature
    bool creatureCombatSource = false;   // source CELL_SRC_CREATURE_COMBAT
    bool inCombat = false;               // the creature is in combat
    bool ownerLooksOrCharmed = false;    // the creature's charmer or owner player has bind sight or a player charms it
    bool botFight = false;               // K-8: the creature's fight is a bot's (HeadlessCombatCreature); filled only with k8
    bool ownedByPlayer = false;          // a player owns or charms the creature
    bool botOwnerInfo = false;           // K-7 knows its headless owner (info.owner, kind not off)
    bool botOwnerLooksOrCharmed = false; // that owner has bind sight or a player charms it
    bool botOwnerInCombat = false;       // that owner is in combat
};

// The rate a source's cells keep: full, far (K-6's N) or K-8's combat cadence (M). With k8 false only full or far,
// as K-6's FullRateSource before K-8.
inline FarRate Rate(Facts const& f, bool k8)
{
    if (f.realPlayer)
        return FAR_RATE_FULL;
    if (f.player)
    {
        if (f.playerLooksOrCharmed)
            return FAR_RATE_FULL;
        if (f.botCombat)
            return k8 ? FAR_RATE_COMBAT : FAR_RATE_FULL;
        return FAR_RATE_FAR;
    }
    if (f.viewers)
        return FAR_RATE_FULL;
    if (!f.creature)
        return f.creatureCombatSource ? FAR_RATE_FULL : FAR_RATE_FAR;
    if (f.inCombat) // K-7: an owned creature in combat is no longer counted as "creature combat"
    {
        if (!k8 || f.ownerLooksOrCharmed)
            return FAR_RATE_FULL;
        return f.botFight ? FAR_RATE_COMBAT : FAR_RATE_FULL;
    }
    if (!f.ownedByPlayer)
        return FAR_RATE_FAR;
    // K-7: a headless player's creature has its owner's rate.
    if (f.botOwnerInfo)
    {
        if (f.botOwnerLooksOrCharmed)
            return FAR_RATE_FULL;
        if (f.botOwnerInCombat)
            return k8 ? FAR_RATE_COMBAT : FAR_RATE_FULL;
        return FAR_RATE_FAR;
    }
    return FAR_RATE_FULL;
}
} // namespace FarCellPolicy
