#ifndef MANGOS_THREADWAITS_H
#define MANGOS_THREADWAITS_H

#include <chrono>
#include <cstdint>
#include <mutex>

// What this thread has waited for outside its own work, counted up since it started. A caller that wants to know what one
// stretch of its work waited for takes a copy before and compares after (the bot module's "slow turn" line).
// Plain numbers of the thread's own: no lock, no atomic. Each thread reads only its own.
namespace ThreadWaits
{
struct Part
{
    std::uint32_t count = 0;
    std::uint64_t us = 0;
    std::uint32_t depth = 0; // open now: one inside another of the same kind counts once
};

struct Counts
{
    Part log;       // calls to the functions of Log.cpp, with the wait for the log's lock (not the named files of Log::out)
    Part mapLoad;   // map squares (ground, buildings, navmesh) read from disk or looked for there in vain, with the wait for
                    // another thread that reads one of the same map
    Part tileLock;  // times another thread held the lock of a map's navmesh squares
};

inline Counts& Mine()
{
    static thread_local Counts counts;
    return counts;
}

inline std::uint64_t NowUs()
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Adds the time from construction to destruction to one part. Stands before the lock whose wait it counts.
class Timer
{
public:
    explicit Timer(Part& part) : m_part(part), m_outer(part.depth++ == 0), m_startUs(m_outer ? NowUs() : 0) {}
    ~Timer()
    {
        --m_part.depth;
        if (!m_outer)
            return;
        ++m_part.count;
        m_part.us += NowUs() - m_startUs;
    }
    Timer(Timer const&) = delete;
    Timer& operator=(Timer const&) = delete;
private:
    Part& m_part;
    bool m_outer;
    std::uint64_t m_startUs;
};

// Takes the lock of a map's navmesh squares. The clock is read only when another thread has it.
inline void TakeTileLock(std::unique_lock<std::mutex>& lock)
{
    if (lock.try_lock())
        return;
    Timer const timer(Mine().tileLock);
    lock.lock();
}
}

#endif
