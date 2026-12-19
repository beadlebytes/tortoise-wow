// K-8 (wow's review): FarCellPolicy::Rate with K-8 off is K-6's FullRateSource as it was before K-8, over every
// consistent combination of facts; with K-8 on only a bot's fight moves to the combat cadence.
//   cl /EHsc /std:c++17 /Isrc/game/Maps tools/far_cell_policy/test_far_rate.cpp
#include "FarCellPolicy.h"

#include <cstdio>

using namespace FarCellPolicy;

static int g_fail = 0, g_checks = 0;
#define CHECK(x) do { ++g_checks; if (!(x)) { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

// K-6's FullRateSource before K-8 (core c93a9160c, Map.cpp:1635), over the same facts.
static bool OldFullRate(Facts const& f)
{
    if (f.realPlayer || f.botCombat || f.creatureCombatSource)
        return true;
    if (f.player)
        return f.playerLooksOrCharmed;
    if (f.viewers)
        return true;
    if (!f.creature)
        return false;
    if (f.inCombat)
        return true;
    if (!f.ownedByPlayer)
        return false;
    if (f.botOwnerInfo)
        return f.botOwnerInCombat || f.botOwnerLooksOrCharmed;
    return true;
}

// Combinations CellSourceOf and FarRateOf can produce.
static bool Consistent(Facts const& f)
{
    if (f.player && f.creature)
        return false;
    if ((f.realPlayer || f.botCombat || f.playerLooksOrCharmed) && !f.player)
        return false;
    if (f.realPlayer && f.botCombat)
        return false;
    if (f.creatureCombatSource && !(f.creature && f.inCombat && !f.ownedByPlayer))
        return false;
    if ((f.inCombat || f.ownedByPlayer || f.botOwnerInfo || f.ownerLooksOrCharmed || f.botFight) && !f.creature)
        return false;
    if (f.botOwnerInfo && !f.ownedByPlayer)
        return false;
    if ((f.botOwnerLooksOrCharmed || f.botOwnerInCombat) && !f.botOwnerInfo)
        return false;
    if (f.ownerLooksOrCharmed && !f.ownedByPlayer)
        return false;
    if (f.botFight && !f.inCombat)
        return false;
    return true;
}

static Facts FromBits(unsigned b)
{
    Facts f;
    bool* const fields[] = { &f.realPlayer, &f.player, &f.playerLooksOrCharmed, &f.botCombat, &f.viewers, &f.creature,
        &f.creatureCombatSource, &f.inCombat, &f.ownerLooksOrCharmed, &f.botFight, &f.ownedByPlayer, &f.botOwnerInfo,
        &f.botOwnerLooksOrCharmed, &f.botOwnerInCombat };
    for (unsigned i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i)
        *fields[i] = (b >> i) & 1u;
    return f;
}

int main()
{
    unsigned consistent = 0;
    for (unsigned b = 0; b < (1u << 14); ++b)
    {
        Facts const f = FromBits(b);
        if (!Consistent(f))
            continue;
        ++consistent;
        FarRate const off = Rate(f, false);
        CHECK(off != FAR_RATE_COMBAT);
        CHECK((off == FAR_RATE_FULL) == OldFullRate(f));
        // K-8 on: only a full-rate source can move, and only to the combat cadence; far stays far.
        FarRate const on = Rate(f, true);
        if (off == FAR_RATE_FAR)
            CHECK(on == FAR_RATE_FAR);
        else
            CHECK(on == FAR_RATE_FULL || on == FAR_RATE_COMBAT);
    }
    // Counted by hand: a player 12 (6 player-fact sets, viewers or not), neither 2 (viewers), a creature 70 (35, viewers
    // or not): 84. A change here means Consistent() changed.
    CHECK(consistent == 84);

    // The K-8 cases by name.
    Facts bot; bot.player = true; bot.botCombat = true;
    CHECK(Rate(bot, false) == FAR_RATE_FULL && Rate(bot, true) == FAR_RATE_COMBAT);
    Facts botLooks = bot; botLooks.playerLooksOrCharmed = true;
    CHECK(Rate(botLooks, true) == FAR_RATE_FULL);
    Facts real; real.player = true; real.realPlayer = true;
    CHECK(Rate(real, true) == FAR_RATE_FULL);
    Facts mob; mob.creature = true; mob.inCombat = true; mob.creatureCombatSource = true; mob.botFight = true;
    CHECK(Rate(mob, true) == FAR_RATE_COMBAT);
    Facts mobReal = mob; mobReal.botFight = false; // fights a real player too
    CHECK(Rate(mobReal, true) == FAR_RATE_FULL);
    Facts mobSeen = mob; mobSeen.viewers = true;
    CHECK(Rate(mobSeen, true) == FAR_RATE_FULL);
    Facts pet; pet.creature = true; pet.ownedByPlayer = true; pet.botOwnerInfo = true; pet.botOwnerInCombat = true;
    CHECK(Rate(pet, false) == FAR_RATE_FULL && Rate(pet, true) == FAR_RATE_COMBAT);
    Facts petIdle = pet; petIdle.botOwnerInCombat = false;
    CHECK(Rate(petIdle, true) == FAR_RATE_FAR);

    if (g_fail)
    {
        std::printf("test_far_rate: %d of %d checks failed\n", g_fail, g_checks);
        return 1;
    }
    std::printf("test_far_rate: %d checks passed (%u consistent fact sets)\n", g_checks, consistent);
    return 0;
}
