// AppearInAir: the time since a take-off, also when none is noted, an old one is, it is still to come, or the clock wraps.
//   cl /EHsc /std:c++17 /Isrc/game/Movement tools/appear_in_air/test_appear_in_air.cpp
#include "AppearInAir.h"

#include <cstdio>

static int g_fail = 0, g_checks = 0;
#define CHECK(x) do { ++g_checks; if (!(x)) { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static long long Since(std::uint32_t takeOff, std::uint32_t now)
{
    std::uint32_t ms = 77;
    return AppearInAir::SinceTakeOff(takeOff, now, ms) ? static_cast<long long>(ms) : -1;
}

int main()
{
    CHECK(Since(0, 5000) == -1);                     // none noted
    CHECK(Since(5000, 5000) == 0);
    CHECK(Since(5000, 5350) == 350);
    CHECK(Since(5100, 5000) == 0);                   // announced, not off the ground yet
    CHECK(Since(6000, 5000) == 0);
    CHECK(Since(6001, 5000) == -1);
    CHECK(Since(5000, 15000) == 10000);
    CHECK(Since(5000, 15001) == -1);                 // an old jump's
    CHECK(Since(0xFFFFFF00u, 0x000000FFu) == 511);   // the clock went over its end
    CHECK(Since(0x00000010u, 0xFFFFFFF0u) == 0);
    CHECK(Since(5000, 5000 + 0x80000000u) == -1);

    CHECK(AppearInAir::TopMs(-7.96f) == 412);
    CHECK(AppearInAir::TopMs(0.f) == 0);
    CHECK(AppearInAir::TopMs(5.f) == 0);

    std::printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
