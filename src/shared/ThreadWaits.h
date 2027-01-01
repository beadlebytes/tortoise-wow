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
struct Counts
{
    std::uint32_t logLines = 0;     // lines through the functions of Log.cpp (not the named log files of Log::out)
    std::uint64_t logUs = 0;        // writing and flushing them, and waiting for the log's lock
    std::uint32_t tileWaits = 0;    // times a map's navmesh square lock was taken by another thread
    std::uint64_t tileWaitUs = 0;
    std::uint32_t tileLoads = 0;    // navmesh squares read from disk, or looked for there in vain
    std::uint64_t tileLoadUs = 0;
    std::uint32_t logDepth = 0;     // log functions open: one that calls another counts once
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

// One line through the log, from construction to destruction. Stands before the log's lock.
class LogTimer
{
public:
    LogTimer() : m_outer(Mine().logDepth++ == 0), m_startUs(m_outer ? NowUs() : 0) {}
    ~LogTimer()
    {
        Counts& counts = Mine();
        --counts.logDepth;
        if (!m_outer)
            return;
        ++counts.logLines;
        counts.logUs += NowUs() - m_startUs;
    }
    LogTimer(LogTimer const&) = delete;
    LogTimer& operator=(LogTimer const&) = delete;
private:
    bool m_outer;
    std::uint64_t m_startUs;
};

// Adds the time from construction to destruction to one count and its time.
class Timer
{
public:
    Timer(std::uint32_t& count, std::uint64_t& us) : m_count(count), m_us(us), m_startUs(NowUs()) {}
    ~Timer()
    {
        ++m_count;
        m_us += NowUs() - m_startUs;
    }
    Timer(Timer const&) = delete;
    Timer& operator=(Timer const&) = delete;
private:
    std::uint32_t& m_count;
    std::uint64_t& m_us;
    std::uint64_t m_startUs;
};

// Takes the lock of a map's navmesh squares. The clock is read only when another thread has it.
inline void TakeTileLock(std::unique_lock<std::mutex>& lock)
{
    if (lock.try_lock())
        return;
    Counts& counts = Mine();
    Timer const timer(counts.tileWaits, counts.tileWaitUs);
    lock.lock();
}
}

#endif
