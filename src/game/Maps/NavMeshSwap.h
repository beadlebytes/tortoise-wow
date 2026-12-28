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

#ifndef _NAV_MESH_SWAP_H
#define _NAV_MESH_SWAP_H

// Replaces squares of the navmesh while the server runs (console command .mmaps reload).
//
// Queue reads the files and checks every byte that Detour would trust (NavMeshTileCheck.h) before anything is touched;
// one bad file refuses the whole list. Update swaps one square per world tick, at the point of the tick where no map
// thread runs, once no reader outside the tick is in the navmesh (NavMeshGate.h). Reading the files, the checks and the
// swap all belong to the world thread.
//
// Only the walking map is replaced. The building shapes (vmaps) of the square stay as loaded, so both must have been
// made from the same buildings. Files are read, never written.

#include "Platform/Define.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace MMAP
{
    // The numbers of a square as its file has them: MMMAABB.mmtile. first counts along world x (north to south),
    // second along world y (west to east); MMapManager::loadMap takes them the other way round.
    struct NavMeshSquare
    {
        uint32 mapId = 0;
        int32 first = 0;
        int32 second = 0;

        std::string Name() const;
    };

    class NavMeshSwap
    {
        public:
            static constexpr size_t kMaxSquares = 9;           // one square and all around it
            static constexpr uint32 kGiveUpAfterMs = 30000;    // of waiting for readers, per square
            static constexpr size_t kMaxDone = 64;             // swaps remembered for Done()

            // One finished swap, for a module that keeps routes: the world box of the square.
            struct DoneSwap
            {
                uint32 number = 0;      // 1, 2, 3 ... : the Count() right after it
                uint32 mapId = 0;
                float minX = 0.0f, maxX = 0.0f, minY = 0.0f, maxY = 0.0f;
            };

            static NavMeshSwap& Instance();

            // "0002930" or "0002930.mmtile"
            static bool ParseName(std::string const& name, NavMeshSquare& square);

            // World thread. Reads and checks the files; nothing is queued unless all are good. message: what was
            // queued, or why not (one line per square).
            bool Queue(std::vector<NavMeshSquare> const& squares, std::vector<std::string>& message);
            // World thread, between two world updates only (World::Update).
            void Update();
            // World thread. Drops what waits; the squares not yet swapped stay as they are, those swapped stay new.
            void Cancel(char const* why);

            // Any thread. How many squares were swapped since the start.
            uint32 Count() const { return m_count.load(std::memory_order_acquire); }
            // The last kMaxDone swaps, oldest first. Changed only inside a swap: read it from a thread of the world
            // tick or under a NavMeshGate::OffTickRead.
            std::vector<DoneSwap> const& Done() const { return m_done; }

        private:
            struct TileDataFree
            {
                void operator()(unsigned char* data) const;
            };
            struct Joins
            {
                NavMeshSquare square;
                uint32 links = 0;       // before the list
                uint32 neighbours = 0;
            };
            struct Pending
            {
                NavMeshSquare square;
                Joins before;
                std::unique_ptr<unsigned char, TileDataFree> data;
                int32 size = 0;
                uint32 fileBytes = 0;
                uint32 fileCrc = 0;     // CRC-32 of the whole file: Detour writes into data later
                std::chrono::steady_clock::time_point since;
                uint32 ticks = 0;       // ticks it found readers in
            };

            NavMeshSwap() = default;
            static bool ReadSquare(NavMeshSquare const& square, Pending& pending, std::string& why);
            void SwapFirst();
            void ListDone();

            std::vector<Pending> m_pending;     // world thread
            std::vector<Joins> m_swapped;       // world thread; the squares of this list that are in
            uint32 m_forcedBefore = 0;          // world thread; NavMeshGate::ForcedOpen when the first of m_pending began to wait
            std::vector<DoneSwap> m_done;
            std::atomic<uint32> m_count{ 0 };
    };
}

#endif  // _NAV_MESH_SWAP_H
