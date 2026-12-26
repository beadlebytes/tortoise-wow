// Who may be in one offer of the dungeon finder.
//   cl /EHsc /std:c++17 /Isrc/game/LFT tools/lft_offer_rules/test_lft_offer_rules.cpp
#include "LFTOfferRules.h"

#include <cstdio>

using namespace LFTOfferRules;

static int g_fail = 0, g_checks = 0;
#define CHECK(x) do { ++g_checks; if (!(x)) { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static void OneParty()
{
    int first = 0, second = 0;
    CHECK(FitsParty(nullptr, nullptr) && FitsParty(&first, nullptr) && FitsParty(nullptr, &first));
    CHECK(FitsParty(&first, &first) && !FitsParty(&first, &second));
}

int main()
{
    OneParty();
    std::printf("%s: %d checks, %d failed\n", g_fail ? "FAILED" : "passed", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
