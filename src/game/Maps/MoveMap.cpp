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

#include "Log.h"
#include "World.h"
#include "VMapFactory.h"
#include "MoveMap.h"
#include "MoveMapSharedDefines.h"
#include "NavMeshGate.h"
#include "ThreadWaits.h"
#include "Detour/Include/DetourNode.h"
#include <chrono>
#include <mutex>
#include <set>
#include <vector>

namespace MMAP
{
// ######################## MMapFactory ########################
// our global singelton copy
MMapManager *g_MMapManager = nullptr;

MMapManager* MMapFactory::createOrGetMMapManager()
{
    if (g_MMapManager == nullptr)
        g_MMapManager = new MMapManager();

    return g_MMapManager;
}

void MMapFactory::clear()
{
    if (g_MMapManager)
    {
        delete g_MMapManager;
        g_MMapManager = nullptr;
    }
}

// ######################## MMapManager ########################
MMapManager::~MMapManager()
{
    for (const auto& loadedMMap : loadedMMaps)
        delete loadedMMap.second;

    // by now we should not have maps loaded
    // if we had, tiles in MMapData->mmapLoadedTiles, their actual data is lost!
}

bool MMapManager::loadMapData(uint32 mapId)
{
    std::shared_lock<std::shared_mutex> rlock(loadedMMaps_lock);
    // we already have this map loaded?
    if (loadedMMaps.find(mapId) != loadedMMaps.end())
    {
        return true;
    }
    rlock.unlock();

    if (!sWorld.getConfig(CONFIG_BOOL_MMAP_ENABLED))
        return false;

    // load and init dtNavMesh - read parameters from file
    uint32 pathLen = sWorld.GetDataPath().length() + strlen("mmaps/%03i.mmap") + 1;
    char *fileName = new char[pathLen];
    snprintf(fileName, pathLen, (sWorld.GetDataPath() + "mmaps/%03i.mmap").c_str(), mapId);

    FILE* file = fopen(fileName, "rb");
    if (!file)
    {
        DEBUG_LOG("MMAP:loadMapData: Error: Could not open mmap file '%s'", fileName);
        delete [] fileName;
        return false;
    }

    dtNavMeshParams params;
    fread(&params, sizeof(dtNavMeshParams), 1, file);
    fclose(file);

    dtNavMesh* mesh = dtAllocNavMesh();
    MANGOS_ASSERT(mesh);
    dtStatus dtResult = mesh->init(&params);
    if (dtStatusFailed(dtResult))
    {
        dtFreeNavMesh(mesh);
        sLog.outError("MMAP:loadMapData: Failed to initialize dtNavMesh for mmap %03u from file %s with %u tiles. Result 0x%x.", mapId, fileName, params.maxTiles, dtResult);
        delete [] fileName;
        return false;
    }

    delete [] fileName;

    DETAIL_LOG("MMAP:loadMapData: Loaded %03i.mmap", mapId);

    // store inside our map list
    MMapData* mmap_data = new MMapData(mesh);
    mmap_data->mmapLoadedTiles.clear();

    std::unique_lock<std::shared_mutex> wlock(loadedMMaps_lock);
    if (loadedMMaps.find(mapId) == loadedMMaps.end())
        loadedMMaps.insert(std::pair<uint32, MMapData*>(mapId, mmap_data));
    else
        delete mmap_data;

    return true;
}

uint32 MMapManager::packTileID(int32 x, int32 y)
{
    return uint32(x << 16 | y);
}

bool MMapManager::loadMap(uint32 mapId, int32 x, int32 y)
{
    // make sure the mmap is loaded and ready to load tiles
    if (!loadMapData(mapId))
        return false;

    // get this mmap data
    std::shared_lock<std::shared_mutex> rlock(loadedMMaps_lock);
    MMapData* mmap = loadedMMaps[mapId];
    rlock.unlock();
    MANGOS_ASSERT(mmap->navMesh);

    // check if we already have this tile loaded
    uint32 packedGridPos = packTileID(x, y);
    std::unique_lock<std::mutex> wlock(mmap->tilesLoading_lock, std::defer_lock);
    ThreadWaits::TakeTileLock(wlock);
    if (mmap->mmapLoadedTiles.find(packedGridPos) != mmap->mmapLoadedTiles.end())
        return false;

    // load this tile :: mmaps/MMMXXYY.mmtile
    ThreadWaits::Counts& waits = ThreadWaits::Mine();
    ThreadWaits::Timer const loadTimer(waits.tileLoads, waits.tileLoadUs);
    uint32 pathLen = sWorld.GetDataPath().length() + strlen("mmaps/%03i%02i%02i.mmtile") + 1;
    char *fileName = new char[pathLen];
    snprintf(fileName, pathLen, (sWorld.GetDataPath() + "mmaps/%03i%02i%02i.mmtile").c_str(), mapId, y, x);

    FILE *file = fopen(fileName, "rb");
    if (!file)
    {
        //mmaps not generated on every tile. But it's often generating, where vmap placed (most of the time)
        if (VMAP::VMapFactory::createOrGetVMapManager()->existsMap((sWorld.GetDataPath() + "vmaps").c_str(), mapId, x, y))
        {
            DEBUG_LOG("MMAP:loadMap: Could not open mmtile file '%s' and vmap is exist in this tile", fileName);
        }
        delete [] fileName;
        return false;
    }
    delete [] fileName;

    // read header
    MmapTileHeader fileHeader;
    fread(&fileHeader, sizeof(MmapTileHeader), 1, file);

    if (fileHeader.mmapMagic != MMAP_MAGIC)
    {
        sLog.outError("MMAP:loadMap: Bad header in mmap %03u%02i%02i.mmtile", mapId, x, y);
        fclose(file);
        return false;
    }

    if (fileHeader.mmapVersion != MMAP_VERSION)
    {
        sLog.outError("MMAP:loadMap: %03u%02i%02i.mmtile was built with generator v%i, expected v%i",
                      mapId, x, y, fileHeader.mmapVersion, MMAP_VERSION);
        fclose(file);
        return false;
    }

    unsigned char* data = (unsigned char*)dtAlloc(fileHeader.size, DT_ALLOC_PERM);
    MANGOS_ASSERT(data);

    size_t result = fread(data, fileHeader.size, 1, file);
    if (!result)
    {
        sLog.outError("MMAP:loadMap: Bad header or data in mmap %03u%02i%02i.mmtile", mapId, x, y);
        fclose(file);
        return false;
    }

    fclose(file);
    dtTileRef tileRef = 0;

    // memory allocated for data is now managed by detour, and will be deallocated when the tile is removed
    dtStatus dResult = mmap->navMesh->addTile(data, fileHeader.size, DT_TILE_FREE_DATA, 0, &tileRef);
    if (dtStatusSucceed(dResult))
    {
        mmap->mmapLoadedTiles.insert(std::pair<uint32, dtTileRef>(packedGridPos, tileRef));
        ++loadedTiles;
        return true;
    }
    else
    {
        sLog.outError("MMAP:loadMap: Could not load %03u%02i%02i.mmtile into navmesh [result 0x%x]", mapId, x, y, dResult);
        dtFree(data);
        return false;
    }

    return false;
}

bool MMapManager::unloadMap(uint32 mapId, int32 x, int32 y)
{
    // check if we have this map loaded
    if (loadedMMaps.find(mapId) == loadedMMaps.end())
    {
        // file may not exist, therefore not loaded
        DEBUG_LOG("MMAP:unloadMap: Asked to unload not loaded navmesh map. %03u%02i%02i.mmtile", mapId, x, y);
        return false;
    }

    MMapData* mmap = loadedMMaps[mapId];

    // check if we have this tile loaded
    uint32 packedGridPos = packTileID(x, y);
    if (mmap->mmapLoadedTiles.find(packedGridPos) == mmap->mmapLoadedTiles.end())
    {
        // file may not exist, therefore not loaded
        DEBUG_LOG("MMAP:unloadMap: Asked to unload not loaded navmesh tile. %03u%02i%02i.mmtile", mapId, x, y);
        return false;
    }

    dtTileRef tileRef = mmap->mmapLoadedTiles[packedGridPos];

    // unload, and mark as non loaded
    dtStatus dtResult = mmap->navMesh->removeTile(tileRef, nullptr, nullptr);
    if (dtStatusFailed(dtResult))
    {
        // this is technically a memory leak
        // if the grid is later reloaded, dtNavMesh::addTile will return error but no extra memory is used
        // we cannot recover from this error - assert out
        sLog.outError("MMAP:unloadMap: Could not unload %03u%02i%02i.mmtile from navmesh", mapId, x, y);
        MANGOS_ASSERT(false);
    }
    else
    {
        mmap->mmapLoadedTiles.erase(packedGridPos);
        --loadedTiles;
        return true;
    }

    return false;
}

bool MMapManager::unloadMap(uint32 mapId)
{
    if (loadedMMaps.find(mapId) == loadedMMaps.end())
    {
        // file may not exist, therefore not loaded
        DEBUG_LOG("MMAP:unloadMap: Asked to unload not loaded navmesh map %03u", mapId);
        return false;
    }

    // unload all tiles from given map
    MMapData* mmap = loadedMMaps[mapId];
    for (MMapTileSet::iterator i = mmap->mmapLoadedTiles.begin(); i != mmap->mmapLoadedTiles.end(); ++i)
    {
        uint32 x = (i->first >> 16);
        uint32 y = (i->first & 0x0000FFFF);
        dtStatus dtResult = mmap->navMesh->removeTile(i->second, nullptr, nullptr);
        if (dtStatusFailed(dtResult))
            sLog.outError("MMAP:unloadMap: Could not unload %03u%02i%02i.mmtile from navmesh", mapId, x, y);
        else
            --loadedTiles;
    }

    delete mmap;
    loadedMMaps.erase(mapId);
    DETAIL_LOG("MMAP:unloadMap: Unloaded %03i.mmap", mapId);

    return true;
}

bool MMapManager::unloadMapInstance(uint32 mapId, std::thread::id instanceId)
{
    // check if we have this map loaded
    if (loadedMMaps.find(mapId) == loadedMMaps.end())
    {
        // file may not exist, therefore not loaded
        DEBUG_LOG("MMAP:unloadMapInstance: Asked to unload not loaded navmesh map %03u", mapId);
        return false;
    }

    MMapData* mmap = loadedMMaps[mapId];
    NavMeshQuerySet::iterator const longQuery = mmap->longNavMeshQueries.find(instanceId);
    if (longQuery != mmap->longNavMeshQueries.end())
    {
        dtFreeNavMeshQuery(longQuery->second);
        mmap->longNavMeshQueries.erase(longQuery);
    }

    if (mmap->navMeshQueries.find(instanceId) == mmap->navMeshQueries.end())
    {
        DEBUG_LOG("MMAP:unloadMapInstance: Asked to unload not loaded dtNavMeshQuery mapId %03u instanceId %u", mapId, instanceId);
        return false;
    }

    dtNavMeshQuery* query = mmap->navMeshQueries[instanceId];

    dtFreeNavMeshQuery(query);
    mmap->navMeshQueries.erase(instanceId);
    DETAIL_LOG("MMAP:unloadMapInstance: Unloaded mapId %03u instanceId %u", mapId, instanceId);

    return true;
}

bool MMapManager::isTileLoaded(uint32 mapId, int32 x, int32 y)
{
    std::shared_lock<std::shared_mutex> rlock(loadedMMaps_lock);
    MMapDataSet::const_iterator const itr = loadedMMaps.find(mapId);
    if (itr == loadedMMaps.end())
        return false;
    MMapData* const mmap = itr->second;
    rlock.unlock();

    std::unique_lock<std::mutex> guard(mmap->tilesLoading_lock, std::defer_lock);
    ThreadWaits::TakeTileLock(guard);
    return mmap->mmapLoadedTiles.find(packTileID(x, y)) != mmap->mmapLoadedTiles.end();
}

namespace
{
// Links between a square and the others, both ways, and how many squares they lead to. The way back is counted in the
// squares this one links to and in its eight neighbours: a link only one of the two has is a lost join too.
void CountJoins(dtNavMesh const* mesh, dtTileRef ref, uint32& joins, uint32& neighbours)
{
    joins = 0;
    neighbours = 0;
    dtMeshTile const* const tile = mesh->getTileByRef(ref);
    if (!tile || !tile->header)
        return;
    unsigned int const self = mesh->decodePolyIdTile(static_cast<dtPolyRef>(ref));

    std::vector<unsigned int> others;
    auto const note = [&others](unsigned int index)
    {
        for (unsigned int known : others)
            if (known == index)
                return;
        others.push_back(index);
    };
    for (int i = 0; i < tile->header->polyCount; ++i)
        for (unsigned int j = tile->polys[i].firstLink; j != DT_NULL_LINK; j = tile->links[j].next)
        {
            unsigned int const index = mesh->decodePolyIdTile(tile->links[j].ref);
            if (index == self)
                continue;
            ++joins;
            note(index);
        }

    for (int dx = -1; dx <= 1; ++dx)
        for (int dy = -1; dy <= 1; ++dy)
        {
            dtMeshTile const* const other = dx || dy ? mesh->getTileAt(tile->header->x + dx, tile->header->y + dy, 0) : nullptr;
            if (!other || !other->header)
                continue;
            uint32 back = 0;
            for (int i = 0; i < other->header->polyCount; ++i)
                for (unsigned int j = other->polys[i].firstLink; j != DT_NULL_LINK; j = other->links[j].next)
                    if (mesh->decodePolyIdTile(other->links[j].ref) == self)
                        ++back;
            if (back)
                note(mesh->decodePolyIdTile(static_cast<dtPolyRef>(mesh->getTileRef(other))));
            joins += back;
        }
    neighbours = static_cast<uint32>(others.size());
}
}

void MMapManager::countJoins(uint32 mapId, int32 x, int32 y, uint32& joins, uint32& neighbours)
{
    joins = 0;
    neighbours = 0;
    std::shared_lock<std::shared_mutex> rlock(loadedMMaps_lock);
    MMapDataSet::const_iterator const itr = loadedMMaps.find(mapId);
    if (itr == loadedMMaps.end())
        return;
    MMapData* const mmap = itr->second;
    rlock.unlock();

    std::lock_guard<std::mutex> guard(mmap->tilesLoading_lock);
    MMapTileSet::const_iterator const loaded = mmap->mmapLoadedTiles.find(packTileID(x, y));
    if (loaded != mmap->mmapLoadedTiles.end())
        CountJoins(mmap->navMesh, loaded->second, joins, neighbours);
}

bool MMapManager::replaceTile(uint32 mapId, int32 x, int32 y, unsigned char* data, int32 size, MMapTileReplace& result)
{
    result = MMapTileReplace();

    std::shared_lock<std::shared_mutex> rlock(loadedMMaps_lock);
    MMapDataSet::const_iterator const itr = loadedMMaps.find(mapId);
    if (itr == loadedMMaps.end())
    {
        result.error = "the map has no navmesh loaded";
        result.oldPutBack = true; // nothing was taken out
        return false;
    }
    MMapData* const mmap = itr->second;
    rlock.unlock();
    dtNavMesh* const mesh = mmap->navMesh;

    std::lock_guard<std::mutex> guard(mmap->tilesLoading_lock);
    MMapTileSet::iterator const loaded = mmap->mmapLoadedTiles.find(packTileID(x, y));
    // const_cast: Detour hands out its squares read-only; only the flag below is written.
    dtMeshTile* const oldTile = loaded == mmap->mmapLoadedTiles.end() ? nullptr :
        const_cast<dtMeshTile*>(mesh->getTileByRef(loaded->second));
    if (!oldTile || !oldTile->header)
    {
        result.error = "the square is not loaded, there is nothing to replace";
        result.oldPutBack = true;
        return false;
    }
    dtTileRef const oldRef = loaded->second;
    dtMeshHeader const* const newHeader = reinterpret_cast<dtMeshHeader const*>(data);
    if (newHeader->x != oldTile->header->x || newHeader->y != oldTile->header->y || newHeader->layer != oldTile->header->layer)
    {
        result.error = "the new data is of another square";
        result.oldPutBack = true;
        return false;
    }

    result.oldPolys = static_cast<uint32>(oldTile->header->polyCount);
    result.newPolys = static_cast<uint32>(newHeader->polyCount);

    std::chrono::steady_clock::time_point const start = std::chrono::steady_clock::now();
    auto const took = [&start]()
    {
        return static_cast<uint32>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
    };

    // Without the flag removeTile hands the old data back instead of freeing it: it is kept until the new square is in.
    int const oldFlags = oldTile->flags;
    oldTile->flags &= ~DT_TILE_FREE_DATA;
    unsigned char* oldData = nullptr;
    int oldSize = 0;
    dtStatus const removed = mesh->removeTile(oldRef, &oldData, &oldSize);
    if (dtStatusFailed(removed) || !oldData)
    {
        // Only for a reference that is not valid, which was ruled out above; nothing was changed then.
        oldTile->flags = oldFlags;
        result.error = "Detour did not take the old square out";
        result.oldPutBack = true;
        return false;
    }

    // No lastRef: the square gets a new salt, so a reference into the old one is refused by every Detour call.
    dtTileRef newRef = 0;
    dtStatus const added = mesh->addTile(data, size, DT_TILE_FREE_DATA, 0, &newRef);
    if (dtStatusFailed(added))
    {
        result.error = "Detour did not take the new square";
        dtTileRef backRef = 0;
        if (dtStatusSucceed(mesh->addTile(oldData, oldSize, oldFlags, oldRef, &backRef)))
        {
            loaded->second = backRef;
            result.oldPutBack = true;
        }
        else
        {
            if (oldFlags & DT_TILE_FREE_DATA)
                dtFree(oldData);
            mmap->mmapLoadedTiles.erase(loaded);
            --loadedTiles;
        }
        result.swapUs = took();
        return false;
    }

    loaded->second = newRef;
    result.swapUs = took();
    if (oldFlags & DT_TILE_FREE_DATA)
        dtFree(oldData);
    return true;
}

dtNavMesh const* MMapManager::GetNavMesh(uint32 mapId)
{
    NavMeshGate::Instance().NoteLookup();
    if (loadedMMaps.find(mapId) == loadedMMaps.end())
        return nullptr;

    return loadedMMaps[mapId]->navMesh;
}

dtNavMeshQuery const* MMapManager::GetNavMeshQuery(uint32 mapId)
{
    NavMeshGate::Instance().NoteLookup();
    if (loadedMMaps.find(mapId) == loadedMMaps.end())
        return nullptr;

    std::thread::id tid= std::this_thread::get_id();
    MMapData* mmap = loadedMMaps[mapId];
    std::shared_lock<std::shared_mutex> lock(mmap->navMeshQueries_lock);

    NavMeshQuerySet::iterator it = mmap->navMeshQueries.find(tid);
    dtNavMeshQuery* navMeshQuery = nullptr;
    if (it == mmap->navMeshQueries.end())
    {
        lock.unlock();
        std::unique_lock<std::shared_mutex> ulock(mmap->navMeshQueries_lock);

        // allocate mesh query
        navMeshQuery = dtAllocNavMeshQuery();
        MANGOS_ASSERT(navMeshQuery);
        dtStatus dtResult = navMeshQuery->init(mmap->navMesh, 2048);
        if (dtStatusFailed(dtResult))
        {
            ulock.unlock();
            dtFreeNavMeshQuery(navMeshQuery);
            sLog.outError("MMAP:GetNavMeshQuery: Failed to initialize dtNavMeshQuery for mapId %03u thread %u", mapId, tid);
            return nullptr;
        }

        DETAIL_LOG("MMAP:GetNavMeshQuery: created dtNavMeshQuery for mapId %03u thread %u", mapId, tid);
        mmap->navMeshQueries.insert(std::pair<std::thread::id, dtNavMeshQuery*>(tid, navMeshQuery));
    }
    else
        navMeshQuery = it->second;

    return navMeshQuery;
}

dtNavMeshQuery const* MMapManager::GetLongNavMeshQuery(uint32 mapId, int32 maxNodes)
{
    NavMeshGate::Instance().NoteLookup();
    MMapData* mmap = nullptr;
    {
        std::shared_lock<std::shared_mutex> lock(loadedMMaps_lock);
        MMapDataSet::const_iterator const itr = loadedMMaps.find(mapId);
        if (itr == loadedMMaps.end())
            return nullptr;
        mmap = itr->second;
    }

    std::thread::id const tid = std::this_thread::get_id();
    {
        std::shared_lock<std::shared_mutex> lock(mmap->navMeshQueries_lock);
        NavMeshQuerySet::const_iterator const it = mmap->longNavMeshQueries.find(tid);
        if (it != mmap->longNavMeshQueries.end() && it->second->getNodePool()->getMaxNodes() == maxNodes)
            return it->second;
    }

    dtNavMeshQuery* const query = dtAllocNavMeshQuery();
    MANGOS_ASSERT(query);
    if (dtStatusFailed(query->init(mmap->navMesh, maxNodes)))
    {
        dtFreeNavMeshQuery(query);
        // Once per map and size: the caller asks again at each search and uses the usual query meanwhile.
        static std::mutex saidLock;
        static std::set<std::pair<uint32, int32>> said;
        std::lock_guard<std::mutex> lock(saidLock);
        if (said.emplace(mapId, maxNodes).second)
            sLog.outError("MMAP:GetLongNavMeshQuery: Failed to initialize dtNavMeshQuery for mapId %03u, %i nodes", mapId, maxNodes);
        return nullptr;
    }

    // Only this thread uses its entry; the lock is for the container.
    std::unique_lock<std::shared_mutex> lock(mmap->navMeshQueries_lock);
    dtNavMeshQuery*& mine = mmap->longNavMeshQueries[tid];
    if (mine)
        dtFreeNavMeshQuery(mine);
    mine = query;
    return query;
}

bool MMapManager::loadGameObject(uint32 displayId)
{
    // we already have this map loaded?
    if (loadedModels.find(displayId) != loadedModels.end())
        return true;

    // load and init dtNavMesh - read parameters from file
    uint32 pathLen = sWorld.GetDataPath().length() + strlen("mmaps/go%04i.mmap") + 1;
    char *fileName = new char[pathLen];
    snprintf(fileName, pathLen, (sWorld.GetDataPath() + "mmaps/go%04i.mmap").c_str(), displayId);

    FILE* file = fopen(fileName, "rb");
    if (!file)
    {
        DEBUG_LOG("MMAP:loadGameObject: Error: Could not open mmap file %s", fileName);
        delete [] fileName;
        return false;
    }

    MmapTileHeader fileHeader;
    fread(&fileHeader, sizeof(MmapTileHeader), 1, file);

    if (fileHeader.mmapMagic != MMAP_MAGIC)
    {
        sLog.outError("MMAP:loadGameObject: Bad header in mmap %s", fileName);
        fclose(file);
        return false;
    }

    if (fileHeader.mmapVersion != MMAP_VERSION)
    {
        sLog.outError("MMAP:loadGameObject: %s was built with generator v%i, expected v%i",
                      fileName, fileHeader.mmapVersion, MMAP_VERSION);
        fclose(file);
        return false;
    }
    unsigned char* data = (unsigned char*)dtAlloc(fileHeader.size, DT_ALLOC_PERM);
    MANGOS_ASSERT(data);

    size_t result = fread(data, fileHeader.size, 1, file);
    if (!result)
    {
        sLog.outError("MMAP:loadGameObject: Bad header or data in mmap %s", fileName);
        fclose(file);
        return false;
    }

    fclose(file);

    dtNavMesh* mesh = dtAllocNavMesh();
    MANGOS_ASSERT(mesh);
    dtStatus r = mesh->init(data, fileHeader.size, DT_TILE_FREE_DATA);
    if (dtStatusFailed(r))
    {
        dtFreeNavMesh(mesh);
        sLog.outError("MMAP:loadGameObject: Failed to initialize dtNavMesh from file %s. Result 0x%x.", fileName, r);
        delete [] fileName;
        return false;
    }
    DETAIL_LOG("MMAP:loadGameObject: Loaded file %s [size=%u]", fileName, fileHeader.size);
    delete [] fileName;

    MMapData* mmap_data = new MMapData(mesh);
    loadedModels.insert(std::pair<uint32, MMapData*>(displayId, mmap_data));
    return true;
}

dtNavMeshQuery const* MMapManager::GetModelNavMeshQuery(uint32 displayId)
{
    if (loadedModels.find(displayId) == loadedModels.end())
        return nullptr;

    std::thread::id tid = std::this_thread::get_id();
    MMapData* mmap = loadedModels[displayId];
    if (mmap->navMeshQueries.find(tid) == mmap->navMeshQueries.end())
    {
        std::unique_lock<std::mutex> g(lockForModels);
        if (mmap->navMeshQueries.find(tid) == mmap->navMeshQueries.end())
        {
            // allocate mesh query
            dtNavMeshQuery* query = dtAllocNavMeshQuery();
            MANGOS_ASSERT(query);
            if (dtStatusFailed(query->init(mmap->navMesh, 2048)))
            {
                dtFreeNavMeshQuery(query);
                sLog.outError("MMAP:GetNavMeshQuery: Failed to initialize dtNavMeshQuery for displayid %03u tid %u", displayId, tid);
                return nullptr;
            }

            DETAIL_LOG("MMAP:GetNavMeshQuery: created dtNavMeshQuery for displayid %03u tid %u", displayId, tid);
            mmap->navMeshQueries.insert(std::pair<std::thread::id, dtNavMeshQuery*>(tid, query));
        }
    }

    return mmap->navMeshQueries[tid];
}
}
