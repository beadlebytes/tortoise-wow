// RaceProbe unit test (standalone, no server): cl /EHsc /std:c++17 /I ..\..\src\shared race_probe_test.cpp
// 1. off: nothing counted. 2. two threads in one unlocked cell: overlaps > 0. 3. the same scope inside a mutex:
// overlaps = 0, same entries. 4. a nested scope on the same thread is not an overlap. 5. separate cells (per-map
// copies) never overlap. 6. Report lines.
#include "RaceProbe.h"
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static RaceProbe::Cell g_shared;
static std::mutex g_lock;

static void Unlocked() { RACE_W("test unlocked", g_shared); }
static void Locked() { std::lock_guard<std::mutex> guard(g_lock); RACE_W("test locked", g_shared); }
static void Outer() { RACE_W("test outer", g_shared); RACE_R("test inner", g_shared); }
static void OwnCell(RaceProbe::Cell& cell) { RACE_W("test own cell", cell); }

template <class F>
static void Run(F f, int threads = 4, int calls = 2000)
{
    std::vector<std::thread> ts;
    for (int t = 0; t < threads; ++t)
        ts.emplace_back([&, t] { RaceProbe::SetRole(t % 2 ? RaceProbe::RoleInst : RaceProbe::RoleCell); for (int i = 0; i < calls; ++i) f(t); });
    for (auto& t : ts)
        t.join();
}

struct Line { std::string text; };
static std::vector<std::string> Take()
{
    std::vector<std::string> lines;
    RaceProbe::Report([&](std::string const& l) { lines.push_back(l); });
    return lines;
}
static std::string Find(std::vector<std::string> const& lines, char const* site)
{
    std::string const key = std::string("RACEPROBE ") + site + " ";
    for (auto const& l : lines)
        if (!l.compare(0, key.size(), key))
            return l;
    return "";
}
static unsigned long long Field(std::string const& line, char const* name)
{
    auto const at = line.find(std::string(" ") + name + "=");
    return at == std::string::npos ? ~0ull : std::stoull(line.substr(at + std::strlen(name) + 2));
}

int main()
{
    // 1. off
    Run([](int) { Unlocked(); }, 2, 100);
    auto lines = Take();
    CHECK(Find(lines, "test unlocked").empty());
    CHECK(lines.back().find("RACEPROBE window") == 0);

    RaceProbe::EnabledFlag() = true;
    RaceProbe::SpinUsValue() = 20;
    // 2 + 3
    Run([](int) { Unlocked(); });
    Run([](int) { Locked(); });
    // 4
    Run([](int) { Outer(); }, 1, 500);
    // 5
    std::vector<RaceProbe::Cell> cells(4);
    Run([&](int t) { OwnCell(cells[t]); });
    lines = Take();
    for (auto const& l : lines)
        std::printf("%s\n", l.c_str());
    std::string const un = Find(lines, "test unlocked"), lo = Find(lines, "test locked");
    CHECK(Field(un, "entries") == 8000 && Field(un, "overlaps") > 0);
    CHECK(Field(lo, "entries") == 8000 && Field(lo, "overlaps") == 0);
    CHECK(Field(Find(lines, "test outer"), "overlaps") == 0);
    CHECK(Find(lines, "test inner").empty()); // the nested scope on a held cell is skipped
    CHECK(Field(Find(lines, "test own cell"), "overlaps") == 0);
    CHECK(un.find("roles=inst,cell") != std::string::npos || un.find("roles=cell,inst") != std::string::npos);
    CHECK(lines.back() == "RACEPROBE window sites=5 entered=4 spinUs=20");
    // 6. the window resets
    lines = Take();
    CHECK(lines.size() == 1);

    std::printf("race_probe_test: %s\n", g_fail ? "FAILED" : "passed");
    return g_fail ? 1 : 0;
}
