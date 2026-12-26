// Who may be in one offer of the dungeon finder.
//   cl /EHsc /std:c++17 /Isrc/game/LFT tools/lft_offer_rules/test_lft_offer_rules.cpp
#include "LFTOfferRules.h"

#include <cstdio>
#include <initializer_list>

using namespace LFTOfferRules;

static int g_fail = 0, g_checks = 0;
#define CHECK(x) do { ++g_checks; if (!(x)) { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static void OneParty()
{
    int first = 0, second = 0;
    CHECK(FitsParty(nullptr, nullptr) && FitsParty(&first, nullptr) && FitsParty(nullptr, &first));
    CHECK(FitsParty(&first, &first) && !FitsParty(&first, &second));
}

static void WholeParty()
{
    auto const upTo = [](int last) { return [last](int member) { return member <= last; }; };
    std::initializer_list<int> const party = { 1, 2, 3 };
    CHECK(IsWhole(false, party, upTo(3)) && IsWhole(false, party, upTo(5)));
    CHECK(!IsWhole(false, party, upTo(2)) && !IsWhole(true, party, upTo(3)));
}

static unsigned const A = 469, H = 67;

static Entry One(unsigned long long guid, unsigned team, bool real) { return { guid, team, SideOf(team, team), real }; }
static Entry Member(unsigned long long leader, unsigned leaderTeam, unsigned team, bool real)
{
    return { leader, team, SideOf(team, leaderTeam), real };
}
static bool Both(Entry const& a, Entry const& b, bool mixes)
{
    CHECK(MayMatch(a, b, mixes) == MayMatch(b, a, mixes));
    return MayMatch(a, b, mixes);
}

static void Sides()
{
    CHECK(SideOf(A, 0) == A && SideOf(H, A) == A && SideOf(H, H) == H);
    // Alone: bots with their own side only, players of both sides with each other where the server allows it.
    for (bool const mixes : { false, true })
    {
        for (unsigned const team : { A, H })
            for (bool const real : { false, true })
                CHECK(Both(One(1, team, real), One(2, team, false), mixes));
        for (bool const real : { false, true })
            CHECK(!Both(One(1, A, real), One(2, H, false), mixes) && !Both(One(1, H, real), One(2, A, false), mixes));
        CHECK(Both(One(1, A, true), One(2, H, true), mixes) == mixes);
    }
}

static void MixedParty()
{
    // An Alliance player leads a Horde player: bots of the leader's side join both of them, Horde bots neither.
    Entry const leader = Member(1, A, A, true), other = Member(1, A, H, true);
    Entry const botA = One(5, A, false), botH = One(6, H, false);
    CHECK(Both(leader, other, true) && Both(leader, botA, true) && Both(other, botA, true));
    CHECK(!Both(leader, botH, true) && !Both(other, botH, true) && !Both(botA, botH, true));
    // Not where the server keeps the sides apart.
    CHECK(!Both(leader, other, false) && !Both(other, botA, false) && !Both(other, botH, false));
    // The same with a Horde leader, and with a bot in the party.
    Entry const lead = Member(2, H, H, true), second = Member(2, H, A, false);
    CHECK(Both(lead, second, true) && Both(second, botH, true) && !Both(second, botA, true) && !Both(lead, botA, true));
    // The lead passes to the Horde player: Horde bots from now on.
    CHECK(Both(Member(1, H, A, true), botH, true) && !Both(Member(1, H, A, true), botA, true));
    // A party of one side stays as it was.
    CHECK(Both(Member(3, H, H, true), botH, true) && !Both(Member(3, H, H, true), botA, true));
}

int main()
{
    Sides();
    MixedParty();
    OneParty();
    WholeParty();
    std::printf("%s: %d checks, %d failed\n", g_fail ? "FAILED" : "passed", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
