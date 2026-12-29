/*
 * Copyright (C) 2005-2011 MaNGOS <http://getmangos.com/>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#ifndef _NAV_MESH_GATE_H
#define _NAV_MESH_GATE_H

// Keeps a navmesh swap (NavMeshSwap.h) and the readers that run outside the world tick apart.
//
// The swap runs on the world thread between two world updates. By then every map, cell, motion and visibility thread of
// the update has finished, so path searches of the tick need no lock at all. Only work that runs on across ticks (a
// module's worker threads) can still be inside the navmesh. Such work holds an OffTickRead for as long as it runs.
//
// The world thread never waits here: TryBeginSwap closes the gate for new readers and says no while old ones are still
// in, and the caller tries again next tick. A reader at a closed gate waits kMaxEnterWaitMs at most and then opens it
// again: the world thread may itself be waiting for that reader (a joined worker, the destructor of a std::async
// future), and then only the reader can end it. While a swap is really running (one tick's pause) it waits for its end.
//
// Work that may run inline on a tick's own thread (std::launch::deferred) must not take an OffTickRead: it is covered
// already, and at a closed gate it would hold up the tick.
//
// Standard library only: tools/navmesh_swap/test_navmesh_swap.cpp runs it without the game.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace MMAP
{
    class NavMeshGate
    {
        public:
            static constexpr int kMaxEnterWaitMs = 1000;

            static NavMeshGate& Instance()
            {
                static NavMeshGate gate;
                return gate;
            }

            NavMeshGate() = default;
            NavMeshGate(NavMeshGate const&) = delete;
            NavMeshGate& operator=(NavMeshGate const&) = delete;

            // Held by a job outside the world tick while it reads any navmesh. Nests on one thread. Take it before any
            // other lock.
            class OffTickRead
            {
                public:
                    explicit OffTickRead(NavMeshGate& gate = Instance()) : m_gate(gate), m_outer(Depth()++ == 0)
                    {
                        if (m_outer)
                            m_gate.Enter();
                    }
                    ~OffTickRead()
                    {
                        --Depth();
                        if (m_outer)
                            m_gate.Leave();
                    }
                    OffTickRead(OffTickRead const&) = delete;
                    OffTickRead& operator=(OffTickRead const&) = delete;

                private:
                    static int& Depth()
                    {
                        thread_local int depth = 0;
                        return depth;
                    }

                    NavMeshGate& m_gate;
                    bool m_outer;
            };

            // World thread, between two updates. True: no off-tick reader is in and none gets in until EndSwap.
            // False: some are still in; new ones wait, call again next tick (or Open to give up).
            bool TryBeginSwap()
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_closed = true;
                if (m_readers)
                    return false;
                m_swapThread = std::this_thread::get_id();
                m_swapping.store(true, std::memory_order_seq_cst);
                return true;
            }

            void EndSwap()
            {
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_swapping.store(false, std::memory_order_seq_cst);
                    m_closed = false;
                }
                m_change.notify_all();
            }

            // World thread: lets waiting readers in again without a swap.
            void Open()
            {
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_closed = false;
                }
                m_change.notify_all();
            }

            // Called for each navmesh lookup (MMapManager::GetNavMeshQuery, GetLongNavMeshQuery, GetNavMesh): one atomic read.
            // A lookup by another thread during a swap is a reader nobody registered: counted, and held until the swap ends.
            void NoteLookup()
            {
                if (!m_swapping.load(std::memory_order_seq_cst))
                    return;
                std::unique_lock<std::mutex> lock(m_mutex);
                if (!m_swapping.load(std::memory_order_relaxed) || m_swapThread == std::this_thread::get_id())
                    return;
                m_strays.fetch_add(1, std::memory_order_relaxed);
                m_change.wait(lock, [this] { return !m_swapping.load(std::memory_order_relaxed); });
            }

            uint32_t Strays() const { return m_strays.load(std::memory_order_relaxed); }
            uint32_t ForcedOpen() const { return m_forcedOpen.load(std::memory_order_relaxed); }
            uint32_t Readers() const
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                return m_readers;
            }

        private:
            void Enter()
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                auto const until = std::chrono::steady_clock::now() + std::chrono::milliseconds(kMaxEnterWaitMs);
                while (m_closed)
                {
                    if (m_swapping.load(std::memory_order_relaxed))
                        m_change.wait(lock);
                    else if (m_change.wait_until(lock, until) == std::cv_status::timeout && m_closed &&
                        !m_swapping.load(std::memory_order_relaxed))
                    {
                        m_closed = false;
                        m_forcedOpen.fetch_add(1, std::memory_order_relaxed);
                        m_change.notify_all();
                    }
                }
                ++m_readers;
            }

            void Leave()
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                --m_readers;
            }

            mutable std::mutex m_mutex;
            std::condition_variable m_change;
            uint32_t m_readers = 0;             // under m_mutex
            bool m_closed = false;              // under m_mutex; true all through a swap
            std::thread::id m_swapThread;       // under m_mutex
            std::atomic<bool> m_swapping{ false }; // written under m_mutex
            std::atomic<uint32_t> m_strays{ 0 };
            std::atomic<uint32_t> m_forcedOpen{ 0 };
    };
}

#endif  // _NAV_MESH_GATE_H
