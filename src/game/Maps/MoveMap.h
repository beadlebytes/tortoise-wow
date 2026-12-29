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

#ifndef _MOVE_MAP_H
#define _MOVE_MAP_H

#include "Platform/CompilerDefs.h"
#include "Platform/Define.h"
#include <unordered_map>

#include "Detour/Include/DetourAlloc.h"
#include "Detour/Include/DetourNavMesh.h"
#include "Detour/Include/DetourNavMeshQuery.h"

#include <thread>
#include <shared_mutex>

//  memory management
inline void* dtCustomAlloc(size_t size, dtAllocHint /*hint*/)
{
    return (void*)new unsigned char[size];
}

inline void dtCustomFree(void* ptr)
{
    delete [] (unsigned char*)ptr;
}

//  move map related classes
namespace MMAP
{
    typedef std::unordered_map<uint32, dtTileRef> MMapTileSet;
    typedef std::unordered_map<std::thread::id, dtNavMeshQuery*> NavMeshQuerySet;

    // dummy struct to hold map's mmap data
    struct MMapData
    {
        MMapData(dtNavMesh* mesh) : navMesh(mesh) {}
        ~MMapData()
        {
            for (const auto& itr : navMeshQueries)
                dtFreeNavMeshQuery(itr.second);
            for (const auto& itr : longNavMeshQueries)
                dtFreeNavMeshQuery(itr.second);

            if (navMesh)
                dtFreeNavMesh(navMesh);
        }

        dtNavMesh* navMesh;

        // we have to use single dtNavMeshQuery for every instance, since those are not thread safe
        NavMeshQuerySet navMeshQueries; // threadId to query
        NavMeshQuerySet longNavMeshQueries; // the same with more nodes, only for threads that asked (GetLongNavMeshQuery)
        std::shared_mutex navMeshQueries_lock;
        MMapTileSet mmapLoadedTiles; // maps [map grid coords] to [dtTile]
        std::mutex tilesLoading_lock;
    };

    typedef std::unordered_map<uint32, MMapData*> MMapDataSet;

    // What MMapManager::replaceTile did (NavMeshSwap.h logs it).
    struct MMapTileReplace
    {
        uint32 oldPolys = 0;
        uint32 newPolys = 0;
        uint32 swapUs = 0;          // taking the old one out and putting the new one in
        bool oldPutBack = false;    // on failure: the old square is in the navmesh as before
        char const* error = nullptr;
    };

    // singelton class
    // holds all all access to mmap loading unloading and meshes
    class MMapManager
    {
        public:
            MMapManager() : loadedTiles(0) {}
            ~MMapManager();

            bool loadMap(uint32 mapId, int32 x, int32 y);
            bool loadGameObject(uint32 displayId);
            bool unloadMap(uint32 mapId, int32 x, int32 y);
            bool unloadMap(uint32 mapId);
            bool isTileLoaded(uint32 mapId, int32 x, int32 y);
            // Links between the loaded square x, y and others, both ways, and with how many squares. 0, 0 if not loaded.
            void countJoins(uint32 mapId, int32 x, int32 y, uint32& joins, uint32& neighbours);
            // Puts data (checked, from dtAlloc) in the place of the loaded square x, y (as in loadMap). Every polygon
            // reference into the old square is invalid afterwards. True: the navmesh owns data. False: the caller
            // still does. Only while no other thread reads the navmesh (NavMeshGate.h).
            bool replaceTile(uint32 mapId, int32 x, int32 y, unsigned char* data, int32 size, MMapTileReplace& result);
            bool unloadMapInstance(uint32 mapId, std::thread::id instanceId);

            // The returned [dtNavMeshQuery const*] is NOT threadsafe
            // Returns a NavMeshQuery valid for current thread only.
            dtNavMeshQuery const* GetNavMeshQuery(uint32 mapId);
            // The same with room for maxNodes nodes instead of 2048, for a long search. A thread that never asks has none.
            // Asking with another number replaces this thread's: do not keep the pointer over a second call.
            dtNavMeshQuery const* GetLongNavMeshQuery(uint32 mapId, int32 maxNodes);
            dtNavMeshQuery const* GetModelNavMeshQuery(uint32 displayId);
            dtNavMesh const* GetNavMesh(uint32 mapId);

            uint32 getLoadedTilesCount() const { return loadedTiles; }
            uint32 getLoadedMapsCount() const { return loadedMMaps.size(); }
        private:
            bool loadMapData(uint32 mapId);
            static uint32 packTileID(int32 x, int32 y);

            MMapDataSet loadedMMaps;
            std::shared_mutex loadedMMaps_lock;
            MMapDataSet loadedModels;

            uint32 loadedTiles;
            std::mutex lockForModels;
    };

    // static class
    // holds all mmap global data
    // access point to MMapManager singelton
    class MMapFactory
    {
        public:
            static MMapManager* createOrGetMMapManager();
            static void clear();
    };
}

#endif  // _MOVE_MAP_H
