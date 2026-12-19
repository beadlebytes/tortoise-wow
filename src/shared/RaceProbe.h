/*
 * RaceProbe: measures whether two threads are ever inside the same unlocked code at once (diag only, P3).
 *
 * A data race on a shared container rarely crashes, so waiting for a crash proves nothing. This counts it instead:
 * a RACE_W / RACE_R scope marks a write or a read of one shared thing (a Cell), and a second thread entering while
 * a writer is inside counts an overlap. Overlaps > 0 = the race window is reachable on this server. Proving a fix:
 * the same scope inside the new lock reads overlaps=0 with the same entries.
 *
 * Off (Diag.RaceProbe = 0, the default) a scope costs one relaxed atomic load: nothing is counted, nothing spins,
 * nothing is printed. On, World::Update writes one line per site that was entered, every
 * Diag.RaceProbe.IntervalSec (30), to perf.log:
 *   RACEPROBE <site> entries=<n> overlaps=<n> roles=<thread roles that entered> overlapRoles=<roles that overlapped>
 * and one "RACEPROBE window sites=<n> entered=<n>" line, so no lines never means "the probe died".
 * Diag.RaceProbe.SpinUs = N busy-waits N us inside every scope to widen the window (minutes instead of hours);
 * it corrupts nothing by itself. Keep it off per-tick hot sites above 50.
 *
 * A Cell is the thing being shared: a member of the object (CreatureGroup's m_raceCell), or a static for a global
 * container. A Site is the code that touches it (stats by name). Overlap is per Cell, so two maps touching their
 * own copies never count: with per-map CreatureGroup copies (2fb1c4d) the group sites read 0.
 *
 * The thread role (SetRole) is a thread_local tag set where a thread starts: the pools by name (ThreadPool.cpp),
 * the world thread, the async packet thread; a module tags its own threads (RoleBotPool).
 */
#ifndef MANGOS_RACEPROBE_H
#define MANGOS_RACEPROBE_H

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>

namespace RaceProbe
{
enum Role : std::uint8_t
{
    RoleNone, RoleWorld, RoleInst, RoleContinent, RoleCell, RoleMotion, RoleObject, RoleVisibility, RoleAsync,
    RoleBotPool, RolePool, RoleCount
};

inline char const* RoleName(int role)
{
    static char const* const names[RoleCount] = { "none", "world", "inst", "continent", "cell", "motion", "object",
        "visibility", "async", "botpool", "pool" };
    return role >= 0 && role < RoleCount ? names[role] : "none";
}

inline std::atomic<bool>& EnabledFlag() { static std::atomic<bool> on{false}; return on; }
inline std::atomic<std::uint32_t>& SpinUsValue() { static std::atomic<std::uint32_t> us{0}; return us; }
inline std::atomic<std::uint32_t>& IntervalSecValue() { static std::atomic<std::uint32_t> sec{30}; return sec; }
inline bool Enabled() { return EnabledFlag().load(std::memory_order_relaxed); }

inline std::uint8_t& ThreadRole() { thread_local std::uint8_t role = RoleNone; return role; }
inline void SetRole(Role role) { ThreadRole() = role; }

// A ThreadPool's name to a role (Map.cpp, MapManager.cpp name them).
inline Role RoleOfPool(char const* name)
{
    if (!std::strcmp(name, "MapManager")) return RoleInst;
    if (!std::strcmp(name, "ContinentUpdate")) return RoleContinent;
    if (!std::strcmp(name, "CellUpdate")) return RoleCell;
    if (!std::strcmp(name, "MotionUpdate")) return RoleMotion;
    if (!std::strcmp(name, "ObjectUpdate")) return RoleObject;
    if (!std::strcmp(name, "Visibility")) return RoleVisibility;
    return RolePool;
}

// The shared thing's occupancy.
struct Cell
{
    std::atomic<std::int32_t> writers{0};
    std::atomic<std::int32_t> readers{0};
    Cell() = default;
    Cell(Cell const&) {}             // a copied object gets its own empty cell
    Cell& operator=(Cell const&) { return *this; }
};

// One code site's stats; sites link themselves into a lock-free list on first use (a function-local static).
struct Site
{
    char const* name;
    std::atomic<std::uint64_t> entries{0};
    std::atomic<std::uint64_t> overlaps{0};
    std::atomic<std::uint32_t> roles{0};
    std::atomic<std::uint32_t> overlapRoles{0};
    Site* next = nullptr;

    static std::atomic<Site*>& Head() { static std::atomic<Site*> head{nullptr}; return head; }

    explicit Site(char const* siteName) : name(siteName)
    {
        Site* head = Head().load(std::memory_order_relaxed);
        do
            next = head;
        while (!Head().compare_exchange_weak(head, this, std::memory_order_release, std::memory_order_relaxed));
    }
};

inline void Spin()
{
    std::uint32_t const us = SpinUsValue().load(std::memory_order_relaxed);
    if (!us)
        return;
    auto const until = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < until)
    {
    }
}

// The cells this thread is inside: a nested scope on the same cell (OnMemberDied -> Respawn) is the same thread,
// not an overlap, so it is not counted.
struct Held
{
    static int const kMax = 8;
    Cell const* cells[kMax] = {};
    int depth = 0;
    bool Has(Cell const* c) const
    {
        for (int i = 0; i < depth && i < kMax; ++i)
            if (cells[i] == c)
                return true;
        return false;
    }
};
inline Held& ThreadHeld() { thread_local Held held; return held; }

class Scope
{
public:
    Scope(Site& site, Cell& cell, bool write) : m_cell(Enabled() ? &cell : nullptr), m_write(write)
    {
        if (!m_cell)
            return;
        Held& held = ThreadHeld();
        if (held.Has(m_cell))
        {
            m_cell = nullptr;
            return;
        }
        if (held.depth < Held::kMax)
            held.cells[held.depth] = m_cell;
        ++held.depth;
        bool overlap;
        if (write)
            overlap = m_cell->writers.fetch_add(1) > 0 || m_cell->readers.load() > 0;
        else
        {
            m_cell->readers.fetch_add(1);
            overlap = m_cell->writers.load() > 0;
        }
        std::uint32_t const roleBit = 1u << ThreadRole();
        site.entries.fetch_add(1, std::memory_order_relaxed);
        site.roles.fetch_or(roleBit, std::memory_order_relaxed);
        if (overlap)
        {
            site.overlaps.fetch_add(1, std::memory_order_relaxed);
            site.overlapRoles.fetch_or(roleBit, std::memory_order_relaxed);
        }
        Spin();
    }
    ~Scope()
    {
        if (!m_cell)
            return;
        Held& held = ThreadHeld();
        --held.depth;
        if (held.depth < Held::kMax)
            held.cells[held.depth] = nullptr;
        if (m_write)
            m_cell->writers.fetch_sub(1);
        else
            m_cell->readers.fetch_sub(1);
    }
    Scope(Scope const&) = delete;
    Scope& operator=(Scope const&) = delete;

private:
    Cell* m_cell;
    bool m_write;
};

inline std::string RoleList(std::uint32_t mask)
{
    std::string out;
    for (int r = 0; r < RoleCount; ++r)
        if (mask & (1u << r))
            out += (out.empty() ? "" : ",") + std::string(RoleName(r));
    return out.empty() ? "-" : out;
}

// Takes the window's counts (resets them) and hands one line per entered site, then the window line, to out.
template <class Out>
void Report(Out&& out)
{
    std::uint32_t sites = 0, entered = 0;
    for (Site* s = Site::Head().load(std::memory_order_acquire); s; s = s->next)
    {
        ++sites;
        std::uint64_t const entries = s->entries.exchange(0, std::memory_order_relaxed);
        std::uint64_t const overlaps = s->overlaps.exchange(0, std::memory_order_relaxed);
        std::uint32_t const roles = s->roles.exchange(0, std::memory_order_relaxed);
        std::uint32_t const overlapRoles = s->overlapRoles.exchange(0, std::memory_order_relaxed);
        if (!entries)
            continue;
        ++entered;
        out("RACEPROBE " + std::string(s->name) + " entries=" + std::to_string(entries) + " overlaps=" +
            std::to_string(overlaps) + " roles=" + RoleList(roles) + " overlapRoles=" + RoleList(overlapRoles));
    }
    out("RACEPROBE window sites=" + std::to_string(sites) + " entered=" + std::to_string(entered) + " spinUs=" +
        std::to_string(SpinUsValue().load(std::memory_order_relaxed)));
}
}

#define RACEPROBE_CAT2(a, b) a##b
#define RACEPROBE_CAT(a, b) RACEPROBE_CAT2(a, b)
// RACE_W("CreatureGroup::OnMemberDied", m_raceCell); at the top of the code that writes the shared thing (RACE_R
// for a read). One unique id per use (__COUNTER__), so two scopes may share a line.
#define RACEPROBE_SCOPE(siteName, cell, write, id) \
    static RaceProbe::Site RACEPROBE_CAT(raceProbeSite_, id)(siteName); \
    RaceProbe::Scope RACEPROBE_CAT(raceProbeScope_, id)(RACEPROBE_CAT(raceProbeSite_, id), (cell), write)
#define RACE_W(siteName, cell) RACEPROBE_SCOPE(siteName, cell, true, __COUNTER__)
#define RACE_R(siteName, cell) RACEPROBE_SCOPE(siteName, cell, false, __COUNTER__)

#endif
