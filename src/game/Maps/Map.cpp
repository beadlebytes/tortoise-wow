/*
 * Copyright (C) 2005-2011 MaNGOS <http://getmangos.com/>
 * Copyright (C) 2009-2011 MaNGOSZero <https://github.com/mangos/zero>
 * Copyright (C) 2011-2016 Nostalrius <https://nostalrius.org>
 * Copyright (C) 2016-2017 Elysium Project <https://github.com/elysium-project>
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

#include "Map.h"
#include <chrono>
#include <mutex>
#include <unordered_map>
#include <atomic>
#include "Config/Config.h"
#include "MapManager.h"
#include "Player.h"
#include "GridNotifiers.h"
#include "Log.h"
#include "GridStates.h"
#include "CellImpl.h"
#include "InstanceData.h"
#include "GridNotifiersImpl.h"
#include "Transport.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "ScriptObjects.h"
#include "World.h"
#include "Group.h"
#include "MapRefManager.h"
#include "DBCEnums.h"
#include "MapPersistentStateMgr.h"
#include "VMapFactory.h"
#include "BattleGroundMgr.h"
#include "DynamicTree.h"
#include "RegularGrid.h"
#include "PathFinder.h"
#include "Detour/Include/DetourNavMesh.h"
#include "Detour/Include/DetourNavMeshQuery.h"
#include "MoveMap.h"
#include "SocialMgr.h"
#include "Chat.h"
#include "Weather.h"
#include "MovementBroadcaster.h"
#include "PlayerBroadcaster.h"
#include "GridSearchers.h"
#include "ThreadPool.h"
#include "AuraRemovalMgr.h"
#include "GameEventMgr.h"
#include "events/event_wareffort.h"
#include "LFGMgr.h"
#include "Geometry.h"
#include "CreatureGroups.h"
#include "ThreatManager.h"
#include "Logging/DatabaseLogger.hpp"
#include "PerfStats.h"
#include "Config/Config.h"
#include "FarCellPolicy.h"
#include "CellWalk.h"
#include <chrono>
#include <unordered_map>
#include <unordered_set>

#ifdef ENABLE_ELUNA
#include "LuaEngine.h"
#include "ElunaConfig.h"

// ElunaMgr keeps its states in an unlocked container; maps can be made and
// destroyed from more than one thread, so changes to it are serialised here.
static std::mutex s_elunaMgrLock;
#endif
Map::~Map()
{
#ifdef ENABLE_ELUNA
    if (Eluna* eluna = GetEluna())
    {
        eluna->OnDestroy(this);
        if (Instanceable())
            eluna->FreeInstanceId(GetInstanceId());
    }
#endif
    UnloadAll(true);

    for (auto const& itr : m_creatureGroupCopies)
        delete itr.second;
    m_creatureGroupCopies.clear();

    if (!m_scriptSchedule.empty())
        sScriptMgr.DecreaseScheduledScriptCount(m_scriptSchedule.size());

    if (m_persistentState)
        m_persistentState->SetUsedByMapState(nullptr);         // field pointer can be deleted after this

    if (i_data)
    {
        delete i_data;
        i_data = nullptr;
    }

    //release reference count
    if (m_TerrainData->Release())
        sTerrainMgr.UnloadTerrain(m_TerrainData->GetMapId());

    if (!_corpseToRemove.empty())
        sLog.outError("[MAP] Map %u (instance %u) deleted while there are still corpses to remove", GetId(), GetInstanceId());

    delete m_weatherSystem;
    m_weatherSystem = nullptr;
#ifdef ENABLE_ELUNA
    // Last, after the objects and the instance data that may hold event
    // processors or references into this state are gone.
    if (m_eluna)
    {
        std::lock_guard<std::mutex> guard(s_elunaMgrLock);
        m_eluna = nullptr;
        sElunaMgr->Destroy(m_elunaInfo);
    }
#endif

    --PerfStats::g_totalMaps;
}

void Map::LoadMapAndVMap(int gx, int gy)
{
    // This test read [gx][gx]. A grid whose diagonal grid (gx, gx) was already loaded then
    // returned here without taking its reference in TerrainInfo, so its tile counted 0
    // references and TerrainInfo::CleanUpGrids (every 60 s per map) deleted it with its vmap
    // and mmap tile; the next height or path lookup read all three from disk again. With
    // players spread over a continent that is a stall of one to three seconds every minute.
    if (m_bLoadedGrids[gx][gy])
        return;

    GridMap * pInfo = m_TerrainData->Load(gx, gy);
    if (pInfo)
        m_bLoadedGrids[gx][gy] = true;
}

Map::Map(uint32 id, time_t expiry, uint32 InstanceId)
    : i_mapEntry(sMapStorage.LookupEntry<MapEntry>(id)),
      i_id(id), i_InstanceId(InstanceId), m_unloadTimer(0),
      m_VisibleDistance(DEFAULT_VISIBILITY_DISTANCE), m_persistentState(nullptr),
      m_activeNonPlayersIter(m_activeNonPlayers.end()),
      m_createTime(time(nullptr)), i_gridExpiry(expiry), m_TerrainData(sTerrainMgr.LoadTerrain(id)),
      i_data(nullptr), i_script_id(0), m_unloading(false), m_crashed(false),
      _processingSendObjUpdates(false), _processingUnitsRelocation(false),
      m_updateFinished(false), m_updateDiffMod(0), m_GridActivationDistance(DEFAULT_VISIBILITY_DISTANCE),
      _lastPlayersUpdate(WorldTimer::getMSTime()), _lastMapUpdate(WorldTimer::getMSTime()),
      _lastCellsUpdate(WorldTimer::getMSTime()), _inactivePlayersSkippedUpdates(0),
      _objUpdatesThreads(0), _unitRelocationThreads(0), _lastPlayerLeftTime(0),
      m_lastMvtSpellsUpdate(0), _bonesCleanupTimer(0), m_uiScriptedEventsTimer(1000)
{
    m_CreatureGuids.Set(sObjectMgr.GetFirstTemporaryCreatureLowGuid());
    m_GameObjectGuids.Set(sObjectMgr.GetFirstTemporaryGameObjectLowGuid());

    for (uint32 j = 0; j < MAX_NUMBER_OF_GRIDS; ++j)
    {
        for (uint32 idx = 0; idx < MAX_NUMBER_OF_GRIDS; ++idx)
        {
            //z code
            m_bLoadedGrids[idx][j] = false;
            setNGrid(nullptr, idx, j);
        }
    }

    //lets initialize visibility distance for map
    Map::InitVisibilityDistance();

    //add reference for TerrainData object
    m_TerrainData->AddRef();

    m_persistentState = sMapPersistentStateMgr.AddPersistentState(i_mapEntry, GetInstanceId(), 0, IsDungeon());
    m_persistentState->SetUsedByMapState(this);

    m_weatherSystem = new WeatherSystem(this);

    if (IsContinent())
    {
        m_motionThreads.reset(new ThreadPool(sWorld.getConfig(CONFIG_UINT32_CONTINENTS_MOTIONUPDATE_THREADS), "MotionUpdate"));
        m_objectThreads.reset(new ThreadPool(std::max((int)sWorld.getConfig(CONFIG_UINT32_MAP_OBJECTSUPDATE_THREADS) -1,0), "ObjectUpdate"));
        m_visibilityThreads.reset(new ThreadPool(std::max((int)sWorld.getConfig(CONFIG_UINT32_MAP_VISIBILITYUPDATE_THREADS) -1,0), "Visibility"));
        m_cellThreads.reset(new ThreadPool(std::max((int)sWorld.getConfig(CONFIG_UINT32_MTCELLS_THREADS) - 1, 0), "CellUpdate"));
        m_visibilityThreads->start<ThreadPool::MySQL<ThreadPool::MultiQueue>>();
        m_cellThreads->start();
        m_motionThreads->start();
        m_objectThreads->start<ThreadPool::MySQL<ThreadPool::MultiQueue>>();
    }
#ifdef ENABLE_ELUNA
    if (sElunaConfig->IsElunaEnabled() && sElunaConfig->ShouldMapLoadEluna(id))
    {
        std::lock_guard<std::mutex> guard(s_elunaMgrLock);
        m_elunaInfo = { ElunaInfoKey::MakeKey(GetId(), GetInstanceId()) };
        sElunaMgr->Create(this, m_elunaInfo);
        m_eluna = sElunaMgr->Get(m_elunaInfo);
    }

    if (Eluna* eluna = GetEluna())
        eluna->OnCreate(this);
#endif

    ++PerfStats::g_totalMaps;
}

// Nostalrius
// Active objects system
class ActiveObjectsGridLoader
{
public:
    ActiveObjectsGridLoader(Map* _map) : map(_map) {}
    bool operator()(GameObjectDataPair const& dataPair)
    {
        if (!(dataPair.second.spawn_flags & SPAWN_FLAG_ACTIVE) || dataPair.second.position.mapId != map->GetId())
            return false;
        // Instanciated continents case
        if (map->IsContinent() && map->GetInstanceId() && map->GetInstanceId() != dataPair.second.instanciatedContinentInstanceId)
            return false;
        Cell c(MaNGOS::ComputeCellPair(dataPair.second.position.x, dataPair.second.position.y));
        map->LoadGrid(c, true);
        return false;
    }
    bool operator()(CreatureDataPair const& dataPair)
    {
        if (!(dataPair.second.spawn_flags & SPAWN_FLAG_ACTIVE) || dataPair.second.position.mapId != map->GetId())
            return false;
        // Instanciated continents case
        if (map->IsContinent() && map->GetInstanceId() && map->GetInstanceId() != dataPair.second.instanciatedContinentInstanceId)
            return false;
        Cell c(MaNGOS::ComputeCellPair(dataPair.second.position.x, dataPair.second.position.y));
        map->LoadGrid(c, true);
        return false;
    }
    Map* map;
};


void Map::SpawnActiveObjects()
{
    if (MapPersistentState* state = GetPersistentState())
        state->InitPools();
    ActiveObjectsGridLoader loader(this);
    sObjectMgr.DoGOData(loader);
    sObjectMgr.DoCreatureData(loader);
}

void Map::InitVisibilityDistance()
{
    //init visibility for continents
    m_VisibleDistance = World::GetMaxVisibleDistanceOnContinents();
    m_GridActivationDistance = World::GetMaxVisibleDistanceOnContinents();
}

// Template specialization of utility methods
template<class T>
void Map::AddToGrid(T* obj, NGridType *grid, Cell const& cell)
{
    (*grid)(cell.CellX(), cell.CellY()).template AddGridObject<T>(obj);
}

template<>
void Map::AddToGrid(Player* obj, NGridType *grid, Cell const& cell)
{
    (*grid)(cell.CellX(), cell.CellY()).AddWorldObject(obj);
}

template<>
void Map::AddToGrid(Corpse *obj, NGridType *grid, Cell const& cell)
{
    // add to world object registry in grid
    if (obj->GetType() != CORPSE_BONES)
        (*grid)(cell.CellX(), cell.CellY()).AddWorldObject(obj);
    // add to grid object store
    else
        (*grid)(cell.CellX(), cell.CellY()).AddGridObject(obj);
}

template<>
void Map::AddToGrid(Creature* obj, NGridType *grid, Cell const& cell)
{
    // add to world object registry in grid
    if (obj->IsPet())
    {
        (*grid)(cell.CellX(), cell.CellY()).AddWorldObject<Creature>(obj);
        obj->SetCurrentCell(cell);
    }
    // add to grid object store
    else
    {
        (*grid)(cell.CellX(), cell.CellY()).AddGridObject<Creature>(obj);
        obj->SetCurrentCell(cell);
    }
}

template<class T>
void Map::RemoveFromGrid(T* obj, NGridType *grid, Cell const& cell)
{
    (*grid)(cell.CellX(), cell.CellY()).template RemoveGridObject<T>(obj);
}

template<>
void Map::RemoveFromGrid(Player* obj, NGridType *grid, Cell const& cell)
{
    (*grid)(cell.CellX(), cell.CellY()).RemoveWorldObject(obj);
}

template<>
void Map::RemoveFromGrid(Corpse *obj, NGridType *grid, Cell const& cell)
{
    // remove from world object registry in grid
    if (obj->GetType() != CORPSE_BONES)
        (*grid)(cell.CellX(), cell.CellY()).RemoveWorldObject(obj);
    // remove from grid object store
    else
        (*grid)(cell.CellX(), cell.CellY()).RemoveGridObject(obj);
}

template<>
void Map::RemoveFromGrid(Creature* obj, NGridType *grid, Cell const& cell)
{
    // remove from world object registry in grid
    if (obj->IsPet())
        (*grid)(cell.CellX(), cell.CellY()).RemoveWorldObject<Creature>(obj);
    // remove from grid object store
    else
        (*grid)(cell.CellX(), cell.CellY()).RemoveGridObject<Creature>(obj);
}

void Map::DeleteFromWorld(Player* player)
{
    sObjectAccessor.RemoveObject(player);
    delete player;
}

void
Map::EnsureGridCreated(const GridPair &p)
{
    if (!getNGrid(p.x_coord, p.y_coord))
    {
        setNGrid(new NGridType(p.x_coord * MAX_NUMBER_OF_GRIDS + p.y_coord, p.x_coord, p.y_coord, i_gridExpiry, sWorld.getConfig(CONFIG_BOOL_GRID_UNLOAD)),
                 p.x_coord, p.y_coord);

        // build a linkage between this map and NGridType
        buildNGridLinkage(getNGrid(p.x_coord, p.y_coord));

        getNGrid(p.x_coord, p.y_coord)->SetGridState(GRID_STATE_IDLE);

        //z coord
        int gx = (MAX_NUMBER_OF_GRIDS - 1) - p.x_coord;
        int gy = (MAX_NUMBER_OF_GRIDS - 1) - p.y_coord;
        ASSERT(gx < MAX_NUMBER_OF_GRIDS);
        ASSERT(gy < MAX_NUMBER_OF_GRIDS);

        if (!m_bLoadedGrids[gx][gy])
            LoadMapAndVMap(gx, gy);
    }
}

void
Map::EnsureGridLoadedAtEnter(const Cell &cell, Player *player)
{
    NGridType *grid;

    if (EnsureGridLoaded(cell))
    {
        grid = getNGrid(cell.GridX(), cell.GridY());

        if (player)
            DEBUG_FILTER_LOG(LOG_FILTER_PLAYER_MOVES, "Player %s enter cell[%u,%u] triggers of loading grid[%u,%u] on map %u", player->GetName(), cell.CellX(), cell.CellY(), cell.GridX(), cell.GridY(), i_id);
        else
            DEBUG_FILTER_LOG(LOG_FILTER_PLAYER_MOVES, "Active object nearby triggers of loading grid [%u,%u] on map %u", cell.GridX(), cell.GridY(), i_id);

        ResetGridExpiry(*getNGrid(cell.GridX(), cell.GridY()), 0.1f);
        grid->SetGridState(GRID_STATE_ACTIVE);
    }
    else
        grid = getNGrid(cell.GridX(), cell.GridY());

    if (player)
        AddToGrid(player, grid, cell);
}

bool Map::EnsureGridLoaded(const Cell &cell)
{
    EnsureGridCreated(GridPair(cell.GridX(), cell.GridY()));
    NGridType *grid = getNGrid(cell.GridX(), cell.GridY());

    if (grid == nullptr)
    {
        sLog.outInfo("[Map%u][CRASH] Grid [%u:%u] NOT loaded !!", i_id, cell.GridX(), cell.GridY());
        throw new std::string("Crash AT EnsureGridLoaded");
        ASSERT(false);
    }

    if (!grid->isGridObjectDataLoaded())
    {
        //it's important to set it loaded before loading!
        //otherwise there is a possibility of infinity chain (grid loading will be called many times for the same grid)
        //possible scenario:
        //active object A(loaded with loader.LoadN call and added to the  map)
        //summons some active object B, while B added to map grid loading called again and so on..
        ASSERT(!m_unloading && "Trying to load grid while unloading the whole map !");
        grid->setGridObjectDataLoaded(true);
        ObjectGridLoader loader(*grid, this, cell);
        loader.LoadN();

        // Add resurrectable corpses to world object list in grid
        sObjectAccessor.AddCorpsesToGrid(GridPair(cell.GridX(), cell.GridY()), (*grid)(cell.CellX(), cell.CellY()), this);
        //Balance();
        return true;
    }

    return false;
}

void Map::LoadGrid(const Cell& cell, bool no_unload)
{
    EnsureGridLoaded(cell);

    if (no_unload)
        getNGrid(cell.GridX(), cell.GridY())->setUnloadExplicitLock(true);
}

bool Map::Add(Player *player)
{
    player->GetMapRef().link(this, player);
    player->SetMap(this);

    // update player state for other player and visa-versa
    CellPair p = MaNGOS::ComputeCellPair(player->GetPositionX(), player->GetPositionY());
    Cell cell(p);
    EnsureGridLoadedAtEnter(cell, player);
    player->AddToWorld();
    player->UpdateSavedVelocityPositionToCurrentPos();
    player->LoadMapCellsAround(GetGridActivationDistance());

    // Order matters! Send the world first, and the player then
    // so that closed doors are closed when the player appears.
    // Send init first    => Can walk through doors at login
    // Send objects first => Can not take quests at relogin
    SendInitTransports(player);
    SendInitSelf(player);

    ScriptRegistry<AllMapScript>::ForEach([&](AllMapScript* script)
    {
        script->OnPlayerEnterAll(this, player);
    });

    // Clear m_visibleGUIDs in case 2 players entered a map at the same time,
    // one could stay invisible from the other until re-zoning.
    // Inspired from the TrinityCore way.
    if (player->IsBeingTeleportedFar())
        player->m_visibleGUIDs.clear();
    NGridType* grid = getNGrid(cell.GridX(), cell.GridY());
    player->GetViewPoint().Event_AddedToWorld(&(*grid)(cell.CellX(), cell.CellY()));
    player->SetIsNewObject(true);
    UpdateObjectVisibility(player, cell, p);
    player->SetIsNewObject(false);
#ifdef ENABLE_ELUNA
    if (Eluna* eluna = player->GetEluna())
        eluna->OnMapChanged(player);
    if (Eluna* eluna = GetEluna())
        eluna->OnPlayerEnter(this, player);
#endif

    if (i_data)
        i_data->OnPlayerEnter(player);

    // Remove any buffs defined in instance_aura_removal for the new map
    sAuraRemovalMgr.PlayerEnterMap(i_id, player);

    player->GetSession()->ClearIncomingPacketsByType(PACKET_PROCESS_MOVEMENT);
    player->m_broadcaster->SetInstanceId(GetInstanceId());
    return true;
}

namespace
{
void ClearHeadlessOwnerBit(uint32 guidLow); // K-7, below
}

void Map::ExistingPlayerLogin(Player* player)
{
    // K-7: a real client that takes over a headless character (reclaim) makes it a real player's again: its creatures
    // force their far cells as before.
    if (player->GetSession() && !player->GetSession()->IsHeadless())
        ClearHeadlessOwnerBit(player->GetGUIDLow());

    // Reset visibility list
    for (ObjectGuidSet::const_iterator it = player->m_visibleGUIDs.begin(); it != player->m_visibleGUIDs.end(); ++it)
        if (Player* other = GetPlayer(*it))
            other->m_broadcaster->RemoveListener(player);
    player->m_visibleGUIDs.clear();

    SendInitTransports(player);
    SendInitSelf(player);
    CellPair p = MaNGOS::ComputeCellPair(player->GetPositionX(), player->GetPositionY());
    Cell cell(p);
    EnsureGridLoaded(cell);
    NGridType* grid = getNGrid(cell.GridX(), cell.GridY());
    player->GetViewPoint().Event_AddedToWorld(&(*grid)(cell.CellX(), cell.CellY()));
    UpdateObjectVisibility(player, cell, p);

    // Refresh aura durations
    for (const auto& it : player->GetSpellAuraHolderMap())
        it.second->UpdateAuraDuration();
}

template<class T>
void
Map::Add(T *obj)
{
    MANGOS_ASSERT(obj);

    CellPair p = MaNGOS::ComputeCellPair(obj->GetPositionX(), obj->GetPositionY());
    if (p.x_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP || p.y_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP)
    {
        sLog.outError("Map::Add: Object (GUID: %u TypeId: %u) have invalid coordinates X:%f Y:%f grid cell [%u:%u]", obj->GetGUIDLow(), obj->GetTypeId(), obj->GetPositionX(), obj->GetPositionY(), p.x_coord, p.y_coord);
        return;
    }

    obj->SetMap(this);

    Cell cell(p);
    if (obj->isActiveObject() && !IsUnloading())
        EnsureGridLoadedAtEnter(cell);
    else
        EnsureGridCreated(GridPair(cell.GridX(), cell.GridY()));

    NGridType *grid = getNGrid(cell.GridX(), cell.GridY());
    MANGOS_ASSERT(grid != nullptr);

    AddToGrid(obj, grid, cell);
    obj->AddToWorld();

    if (obj->isActiveObject() && !IsUnloading())
        AddToActive(obj);

    DEBUG_LOG("%s enters grid[%u,%u]", obj->GetObjectGuid().GetString().c_str(), cell.GridX(), cell.GridY());

    obj->GetViewPoint().Event_AddedToWorld(&(*grid)(cell.CellX(), cell.CellY()));
    UpdateObjectVisibility(obj, cell, p);

    if (Creature* pCreature = obj->ToCreature())
        pCreature->CastSpawnSpell();
}

template<>
void Map::Add(Transport* obj)
{
    MANGOS_ASSERT(obj);
    MANGOS_ASSERT(_transports.find(obj) == _transports.end());

    CellPair p = MaNGOS::ComputeCellPair(obj->GetPositionX(), obj->GetPositionY());
    if (p.x_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP || p.y_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP)
    {
        sLog.outError("Map::Add: Transport (GUID: %u TypeId: %u) have invalid coordinates X:%f Y:%f grid cell [%u:%u]", obj->GetGUIDLow(), obj->GetTypeId(), obj->GetPositionX(), obj->GetPositionY(), p.x_coord, p.y_coord);
        return; // Should delete object
    }

    obj->SetMap(this);
    obj->AddToWorld();
    _transports.insert(obj);

    // Broadcast creation to players
    obj->SendCreateUpdateToMap();
}

void Map::MessageBroadcast(Player const* player, WorldPacket *msg, bool to_self)
{
    CellPair p = MaNGOS::ComputeCellPair(player->GetPositionX(), player->GetPositionY());

    if (p.x_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP || p.y_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP)
    {
        sLog.outError("Map::MessageBroadcast: Player (GUID: %u) have invalid coordinates X:%f Y:%f grid cell [%u:%u]", player->GetGUIDLow(), player->GetPositionX(), player->GetPositionY(), p.x_coord, p.y_coord);
        return;
    }

    Cell cell(p);
    cell.SetNoCreate();

    if (!loaded(GridPair(cell.data.Part.grid_x, cell.data.Part.grid_y)))
        return;

    MaNGOS::MessageDeliverer post_man(*player, msg, to_self);
    TypeContainerVisitor<MaNGOS::MessageDeliverer, WorldTypeMapContainer > message(post_man);
    cell.Visit(p, message, *this, *player, player->GetVisibilityDistance());
}

void Map::MessageBroadcast(WorldObject const* obj, WorldPacket *msg)
{
    CellPair p = MaNGOS::ComputeCellPair(obj->GetPositionX(), obj->GetPositionY());

    if (p.x_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP || p.y_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP)
    {
        sLog.outError("Map::MessageBroadcast: Object (GUID: %u TypeId: %u) have invalid coordinates X:%f Y:%f grid cell [%u:%u]", obj->GetGUIDLow(), obj->GetTypeId(), obj->GetPositionX(), obj->GetPositionY(), p.x_coord, p.y_coord);
        return;
    }

    Cell cell(p);
    cell.SetNoCreate();

    if (!loaded(GridPair(cell.data.Part.grid_x, cell.data.Part.grid_y)))
        return;

    //TODO: currently on continents when Visibility.Distance.InFlight > Visibility.Distance.Continents
    //we have alot of blinking mobs because monster move packet send is broken...
    MaNGOS::ObjectMessageDeliverer post_man(msg);
    TypeContainerVisitor<MaNGOS::ObjectMessageDeliverer, WorldTypeMapContainer > message(post_man);
    cell.Visit(p, message, *this, *obj, obj->GetVisibilityDistance());
}

void Map::MessageDistBroadcast(Player const* player, WorldPacket *msg, float dist, bool to_self, bool own_team_only)
{
    CellPair p = MaNGOS::ComputeCellPair(player->GetPositionX(), player->GetPositionY());

    if (p.x_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP || p.y_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP)
    {
        sLog.outError("Map::MessageBroadcast: Player (GUID: %u) have invalid coordinates X:%f Y:%f grid cell [%u:%u]", player->GetGUIDLow(), player->GetPositionX(), player->GetPositionY(), p.x_coord, p.y_coord);
        return;
    }

    Cell cell(p);
    cell.SetNoCreate();

    if (!loaded(GridPair(cell.data.Part.grid_x, cell.data.Part.grid_y)))
        return;

    MaNGOS::MessageDistDeliverer post_man(*player, msg, dist, to_self, own_team_only);
    TypeContainerVisitor<MaNGOS::MessageDistDeliverer , WorldTypeMapContainer > message(post_man);
    cell.Visit(p, message, *this, *player, dist);
}

void Map::MessageDistBroadcast(WorldObject const* obj, WorldPacket *msg, float dist)
{
    CellPair p = MaNGOS::ComputeCellPair(obj->GetPositionX(), obj->GetPositionY());

    if (p.x_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP || p.y_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP)
    {
        sLog.outError("Map::MessageBroadcast: Object (GUID: %u TypeId: %u) have invalid coordinates X:%f Y:%f grid cell [%u:%u]", obj->GetGUIDLow(), obj->GetTypeId(), obj->GetPositionX(), obj->GetPositionY(), p.x_coord, p.y_coord);
        return;
    }

    Cell cell(p);
    cell.SetNoCreate();

    if (!loaded(GridPair(cell.data.Part.grid_x, cell.data.Part.grid_y)))
        return;

    MaNGOS::ObjectMessageDistDeliverer post_man(*obj, msg, dist);
    TypeContainerVisitor<MaNGOS::ObjectMessageDistDeliverer, WorldTypeMapContainer > message(post_man);
    cell.Visit(p, message, *this, *obj, dist);
}

bool Map::loaded(const GridPair &p) const
{
    NGridType const* grid = getNGrid(p.x_coord, p.y_coord);
    return (grid && grid->isGridObjectDataLoaded());
}

void Map::UpdateSync(const uint32 diff)
{
    // Needs to be updated here.
    // Can lead to map <-> map teleports
    /*
    for (_transportsUpdateIter = _transports.begin(); _transportsUpdateIter != _transports.end();)
    {
        WorldObject* obj = *_transportsUpdateIter;
        ++_transportsUpdateIter;

        if (!obj->IsInWorld())
            continue;

        obj->Update(diff, diff);
    }
    */
}

// How far around an object the cells of a map are kept updated.
//
// A headless player (a session made without a client: a bot) on a
// continent can be given a shorter reach than the map's grid activation
// distance (MapUpdate.HeadlessGridActivationDistance, 0 = no difference).
// The map's distance follows the visibility distance, which is sized for what
// a person at a screen should see alive; nobody watches through a bot, and a
// real player keeps every cell within the full distance of themselves
// updated whatever the bots around do. With a thousand bots spread over the
// continents the full distance keeps most of the world's creatures updating
// every tick for nobody.
//
// Only the update reach changes: grids are loaded as before, and a creature
// outside the reach still exists, can be seen and targeted, and updates again
// as soon as any player or active object is within reach of its cell.
//
// Never while the player is in combat: a creature that is not updated keeps
// its hostile reference and cannot evade or leash, so the player would stay
// in combat for as long as the creature sits outside the reach. And never
// less than one cell: a creature can aggro from outside the reach (aggro
// comes from the player's relocation), and must be updated from the next
// tick on.
//
// The same goes for active objects that are not players
// (MapUpdate.ActiveObjectGridActivationDistance, 0 = no difference). A
// continent has several hundred of them, mostly the creatures of patrol
// formations, which are active so that the patrol keeps walking with nobody
// near. Each kept the full distance around itself updating, so together they
// kept most of a continent's creatures updating every tick whatever the bots'
// reach was. An active creature needs itself updated, and its formation
// mates are active themselves; what stands a hundred yards away from a patrol
// that no player is near does not need to move. A creature in combat or
// controlled by a player (a pet, a possessed creature, an eye) keeps the full
// distance, and so does every active object that is not a creature or a game
// object (a far sight target is a dynamic object).
// K-2 (planner, 2026-12-19; the module's AiPlayerbot.CellSleep, default 0): a pool bot asleep far from every real
// player keeps only its own cell updating (reach 0). The module sets and clears the flag from its pool pass on the
// world thread (SetPlayerCellSleep, declared there); Map::Remove clears it, so a bot that leaves a map or logs out
// starts awake. Nothing sets it while the switch is 0, and then the reach is as before. The flag is only a request:
// a headless player still gets the full reach in combat, under mind vision or mind control, exactly as above, so a
// creature that aggroes the sleeper (from the next cell) puts it in combat and the full reach is back next tick.
// One bit per character guid (guid lows past the limit are never asleep); atomic, read by the cell threads.
namespace
{
constexpr uint32 kCellSleepGuidLimit = 1u << 22;
std::atomic<uint64> g_cellSleepBits[kCellSleepGuidLimit / 64];

bool PlayerCellSleep(uint32 guidLow)
{
    return guidLow < kCellSleepGuidLimit &&
        (g_cellSleepBits[guidLow >> 6].load(std::memory_order_relaxed) & (uint64(1) << (guidLow & 63))) != 0;
}
} // namespace

// D3-b (Chat/WhisperTargetLimits.cpp): the sessions' whisper_targets loads, printed and cleared with map 0's lines.
extern std::atomic<uint64> g_whisperLoads;
extern std::atomic<uint64> g_whisperLoadUs;
extern std::atomic<uint64> g_whisperLoadMaxUs;
extern std::atomic<uint64> g_whisperHeadlessSkipped;
// Player.cpp: Player::SaveToDB's count and time, counted only while Diag.CoreProfile.IntervalSec is set.
extern std::atomic<uint64> g_playerSaves;
extern std::atomic<uint64> g_playerSaveUs;
extern std::atomic<uint64> g_playerSaveMaxUs;

// PathFinder.cpp: path steps and link ends without a floor height (mmap.KeepHeightOffFloor).
extern std::atomic<uint64> g_pathStepNoHeight;
extern std::atomic<uint64> g_pathLinkEndNoHeight;
extern bool PathKeepHeightOffFloor();

// Own-cell passes (a sleeper's reach 0), all maps; the COREPROF window prints and clears it.
std::atomic<uint64> g_cellSleepPasses{0};

void SetPlayerCellSleep(uint32 guidLow, bool asleep)
{
    if (guidLow >= kCellSleepGuidLimit)
        return;
    uint64 const bit = uint64(1) << (guidLow & 63);
    if (asleep)
        g_cellSleepBits[guidLow >> 6].fetch_or(bit, std::memory_order_relaxed);
    else
        g_cellSleepBits[guidLow >> 6].fetch_and(~bit, std::memory_order_relaxed);
}

// K-5 (planner 2026-12-19; mangosd.conf MapUpdate.HeadlessCombatReach, default 0 = off, read once): a headless player
// in combat keeps the full grid activation distance around itself updating (250 yd on the continents, about 16x16
// cells). At N yards, a bot in combat with no real player and no test anchor within the continents' visibility
// distance keeps N yards (at least one cell) instead. Mind vision and mind control keep the full reach, as below. The
// creatures it fights stand within aggro range, so their cells stay updated; a hostile outside every updated cell (a
// fleeing or far-pulled creature) stands still until someone comes near, and is logged when that lasts 120 s. The
// real players' spots are taken on the map's own thread before each continent cell pass (PrepareCombatReach); the
// module sets the test anchors (SetCellAnchorSpot). Each continent's state is touched only by its own thread.
namespace
{
float HeadlessCombatReach()
{
    static float const reach = []()
    {
        int const yards = std::max(0, sConfig.GetIntDefault("MapUpdate.HeadlessCombatReach", 0));
        sLog.outString("run switch MapUpdate.HeadlessCombatReach: %d yd%s", yards, yards ? "" : " (off)");
        return float(yards);
    }();
    return reach;
}

struct CombatReachState
{
    struct Hostile
    {
        uint32 firstMs = 0;
        uint32 generation = 0;
        bool logged = false;
    };
    std::vector<std::pair<float, float>> viewers; // real players and the test anchor, this pass
    std::vector<Player*> capped;                  // bots given the capped reach this pass (used before the next one)
    std::vector<Creature*> cappedCreatures;       // K-7: bots' creatures given the capped reach this pass
    uint64 cappedPasses = 0;                      // since the last minute line
    uint64 cappedCreaturePasses = 0;              // K-7
    uint64 keptPasses = 0;                        // in combat with a viewer near: the full reach
    std::unordered_map<uint64, Hostile> outside;  // creature guid: hostile to a capped bot, in no updated cell
    uint32 generation = 0;
    uint32 lastCheckMs = 0;
    uint32 lastLineMs = 0;
    bool started = false;
    uint64 loggedTotal = 0;                       // hostiles logged at 120 s, since start
};
CombatReachState g_combatReach[2];

// The module's test anchors, by index: TestAnchor is index 0, TestAnchorList fills up to 8. TestAnchorHop and
// TestAnchorListHop move a spot (world thread) while the map threads read it: each field is atomic. A pass that reads
// x from one spot and y from the other decides one reach for one pass. An index never set is off.
struct CellAnchor
{
    std::atomic<bool> on{false};
    std::atomic<uint32> map{0};
    std::atomic<float> x{0.0f};
    std::atomic<float> y{0.0f};

    bool OnMap(uint32 mapId) const
    {
        return on.load(std::memory_order_acquire) && map.load(std::memory_order_relaxed) == mapId;
    }
};
constexpr uint32 CELL_ANCHOR_MAX = 8;
CellAnchor g_cellAnchors[CELL_ANCHOR_MAX];

bool ViewerNear(CombatReachState const& st, WorldObject const* bot)
{
    float const range = World::GetMaxVisibleDistanceOnContinents();
    float const rangeSq = range * range;
    for (auto const& spot : st.viewers)
    {
        float const dx = bot->GetPositionX() - spot.first;
        float const dy = bot->GetPositionY() - spot.second;
        if (dx * dx + dy * dy <= rangeSq)
            return true;
    }
    return false;
}

// The map's own thread, before a cell pass marks anything (both paths: it also drops the last pass's capped list).
template<class PlayerRefs>
void PrepareCombatReach(Map const* map, PlayerRefs& players)
{
    if (map->GetId() >= 2 || HeadlessCombatReach() <= 0.0f)
        return;
    CombatReachState& st = g_combatReach[map->GetId()];
    st.viewers.clear();
    st.capped.clear();
    st.cappedCreatures.clear();
    for (auto itr = players.begin(); itr != players.end(); ++itr)
    {
        Player const* player = itr->getSource();
        WorldSession const* session = player ? player->GetSession() : nullptr;
        if (session && !session->IsHeadless())
            st.viewers.emplace_back(player->GetPositionX(), player->GetPositionY());
    }
    for (CellAnchor const& anchor : g_cellAnchors)
        if (anchor.OnMap(map->GetId()))
            st.viewers.emplace_back(anchor.x.load(std::memory_order_relaxed), anchor.y.load(std::memory_order_relaxed));
}

// The map's own thread, right after the async cell pass marked its cells (before any band runs): once a second, the
// creatures hostile to a capped bot that stand in no marked cell; once a minute, the line.
void CheckCombatReach(Map* map)
{
    if (map->GetId() >= 2 || HeadlessCombatReach() <= 0.0f)
        return;
    CombatReachState& st = g_combatReach[map->GetId()];
    uint32 const now = WorldTimer::getMSTime();
    if (!st.started)
    {
        st.started = true;
        st.lastCheckMs = now;
        st.lastLineMs = now;
    }
    if (WorldTimer::getMSTimeDiff(st.lastCheckMs, now) >= 1000)
    {
        st.lastCheckMs = now;
        uint32 const generation = ++st.generation;
        // K-7: a capped bot's creature too: a mob hit only by the pet has the pet on its threat list, not the owner.
        std::vector<Unit*> cappedUnits(st.capped.begin(), st.capped.end());
        cappedUnits.insert(cappedUnits.end(), st.cappedCreatures.begin(), st.cappedCreatures.end());
        for (Unit* bot : cappedUnits)
        {
            if (!bot->IsInWorld() || bot->FindMap() != map)
                continue;
            for (HostileReference* ref = bot->GetHostileRefManager().getFirst(); ref; ref = ref->next())
            {
                Unit* unit = ref->getSourceUnit();
                if (!unit || !unit->IsCreature() || !unit->IsInWorld() || unit->FindMap() != map)
                    continue;
                CellPair const cell = MaNGOS::ComputeCellPair(unit->GetPositionX(), unit->GetPositionY());
                if (map->isCellMarked(cell.y_coord * TOTAL_NUMBER_OF_CELLS_PER_MAP + cell.x_coord))
                    continue;
                CombatReachState::Hostile& hostile = st.outside[unit->GetObjectGuid().GetRawValue()];
                if (hostile.generation == 0)
                    hostile.firstMs = now;
                hostile.generation = generation;
                uint32 const outsideMs = WorldTimer::getMSTimeDiff(hostile.firstMs, now);
                if (!hostile.logged && outsideMs >= 120000)
                {
                    hostile.logged = true;
                    ++st.loggedTotal;
                    sLog.outString("K-5: %s in combat outside every updated cell for %u s (hostile to bot %s, %.0f yd away, map %u)",
                        unit->GetGuidStr().c_str(), outsideMs / 1000, bot->GetName(), bot->GetDistance(unit), map->GetId());
                }
            }
        }
        for (auto itr = st.outside.begin(); itr != st.outside.end();)
        {
            if (itr->second.generation != generation)
                itr = st.outside.erase(itr);
            else
                ++itr;
        }
    }
    if (WorldTimer::getMSTimeDiff(st.lastLineMs, now) >= 60000)
    {
        sLog.outString("K-5 combat reach map %u (%.0f s): cap %.0f yd | capped %llu bot passes, full %llu (a real player or the anchor within %.0f yd) | hostiles outside the updated cells now %u, logged at 120 s %llu since start | K-7 capped bot creature passes %llu",
            map->GetId(), WorldTimer::getMSTimeDiff(st.lastLineMs, now) / 1000.0, HeadlessCombatReach(),
            (unsigned long long)st.cappedPasses, (unsigned long long)st.keptPasses, World::GetMaxVisibleDistanceOnContinents(),
            uint32(st.outside.size()), (unsigned long long)st.loggedTotal, (unsigned long long)st.cappedCreaturePasses);
        st.cappedPasses = 0;
        st.cappedCreaturePasses = 0;
        st.keptPasses = 0;
        st.lastLineMs = now;
    }
}
} // namespace

// Module (BotManager.cpp, AiPlayerbot.TestAnchor and TestAnchorList): each test anchor counts as a real player for K-5
// and K-6. Set when the anchors are read, and again when one hops (world thread). The module declares it itself, so
// the core and the module must agree on the signature (a mismatch fails at link).
void SetCellAnchorSpot(uint32 index, uint32 mapId, float x, float y)
{
    if (index >= CELL_ANCHOR_MAX)
        return;
    CellAnchor& anchor = g_cellAnchors[index];
    anchor.map.store(mapId, std::memory_order_relaxed);
    anchor.x.store(x, std::memory_order_relaxed);
    anchor.y.store(y, std::memory_order_relaxed);
    anchor.on.store(true, std::memory_order_release);
}

// K-7 (planner 2026-12-19; mangosd.conf MapUpdate.PetFollowsOwnerReach, default 0 = off, re-read every 10 s): every
// pet loaded from the DB is an active object (Pet::LoadPetFromDB), and a creature a player owns or controls kept the
// full grid activation distance (250 yd on the continents) around itself: more than the headless bot it follows
// (100 yd awake, its own cell asleep). At 1, a creature whose owner or charmer is a headless player on the same
// continent takes that owner's reach state, measured from the creature's own position:
// - the owner asleep (K-2): the creature's own cell;
// - awake: the headless reach (MapUpdate.HeadlessGridActivationDistance);
// - the owner or the creature in combat: K-5's capped reach, or the full one while K-5 is off or a real player or
//   the test anchor stands within the visibility distance;
// - someone looking through the creature, or a real player looking through or controlling the owner: the full reach.
// K-6 the same: such a creature's cells keep the full rate only when it or its owner is in combat (or the exceptions),
// and out of combat it no longer forces an off-turn far cell. The owner is looked up on the map's own thread (cell
// marking); the band threads only read a bit per owner guid set there.
namespace
{
constexpr uint32 kHeadlessOwnerGuidLimit = 1u << 22;
std::atomic<uint64> g_headlessOwnerBits[kHeadlessOwnerGuidLimit / 64]; // guids seen as a headless owner (bots stay bots)
std::atomic<uint32> g_petOwnerReach{0};
std::atomic<uint32> g_petOwnerReachReadMs{0};
std::atomic<bool> g_petOwnerReachRead{false};
std::atomic<bool> g_petOwnerReachLogged{false};

bool PetFollowsOwnerReach()
{
    uint32 const now = WorldTimer::getMSTime();
    uint32 last = g_petOwnerReachReadMs.load(std::memory_order_relaxed);
    if ((!g_petOwnerReachRead.load(std::memory_order_acquire) || WorldTimer::getMSTimeDiff(last, now) >= 10000) &&
        g_petOwnerReachReadMs.compare_exchange_strong(last, now, std::memory_order_relaxed))
    {
        uint32 const value = sConfig.GetIntDefault("MapUpdate.PetFollowsOwnerReach", 0) > 0 ? 1 : 0;
        uint32 const old = g_petOwnerReach.exchange(value, std::memory_order_relaxed);
        if (!g_petOwnerReachLogged.exchange(true, std::memory_order_relaxed))
            sLog.outString("run switch MapUpdate.PetFollowsOwnerReach: %u (re-read every 10 s)", value);
        else if (old != value)
            sLog.outString("run switch MapUpdate.PetFollowsOwnerReach: %u -> %u", old, value);
        g_petOwnerReachRead.store(true, std::memory_order_release);
    }
    return g_petOwnerReach.load(std::memory_order_relaxed) != 0;
}

void ClearHeadlessOwnerBit(uint32 guidLow)
{
    if (guidLow < kHeadlessOwnerGuidLimit)
        g_headlessOwnerBits[guidLow >> 6].fetch_and(~(uint64(1) << (guidLow & 63)), std::memory_order_relaxed);
}

bool HeadlessOwnerBit(uint32 guidLow)
{
    return guidLow < kHeadlessOwnerGuidLimit &&
        (g_headlessOwnerBits[guidLow >> 6].load(std::memory_order_relaxed) & (uint64(1) << (guidLow & 63))) != 0;
}

// The creature's owner or charmer when that is a headless player on this map, else null (the map's own thread).
Player const* HeadlessOwnerOf(Map const* map, Creature const* creature)
{
    ObjectGuid const guid = creature->GetCharmerOrOwnerGuid();
    if (!guid.IsPlayer())
        return nullptr;
    Player const* owner = ObjectAccessor::FindPlayer(guid);
    if (!owner || !owner->IsInWorld() || owner->FindMap() != map)
        return nullptr;
    WorldSession const* session = owner->GetSession();
    uint32 const guidLow = guid.GetCounter();
    if (!session || !session->IsHeadless())
    {
        // A real player now (a fresh login after the bot logged out; reclaim clears it sooner): its creatures force
        // their far cells again.
        if (HeadlessOwnerBit(guidLow))
            ClearHeadlessOwnerBit(guidLow);
        return nullptr;
    }
    if (guidLow < kHeadlessOwnerGuidLimit && !HeadlessOwnerBit(guidLow))
        g_headlessOwnerBits[guidLow >> 6].fetch_or(uint64(1) << (guidLow & 63), std::memory_order_relaxed);
    return owner;
}

enum BotCreatureReach : uint8
{
    BCR_NONE,           // not a headless player's creature
    BCR_OWN_CELL,       // the owner asleep
    BCR_AWAKE,          // the headless reach
    BCR_COMBAT_CAPPED,  // the owner or the creature in combat, K-5's cap
    BCR_COMBAT_FULL,    // in combat, K-5 off or a viewer near
    BCR_KEPT_FULL,      // the exceptions: a viewer, a real player looking through or controlling the owner
    BCR_OFF,            // the switch is off: the full reach as before
    BCR_COUNT
};

// Filled by CellUpdateReach when asked (cell marking): the creature's headless owner, and which reach it took.
struct BotCreatureInfo
{
    Player const* owner = nullptr;
    BotCreatureReach kind = BCR_NONE;
};

float BotCreatureReachOf(Map const* map, Creature const* creature, Player const* owner, float reach, BotCreatureReach& kind)
{
    if (const_cast<Creature*>(creature)->GetViewPoint().hasViewers() ||
        owner->HasAuraType(SPELL_AURA_BIND_SIGHT) || owner->GetCharmerGuid().IsPlayer())
    {
        kind = BCR_KEPT_FULL;
        return reach;
    }
    if (owner->IsInCombat() || creature->IsInCombat())
    {
        float const combatReach = HeadlessCombatReach();
        if (combatReach > 0.0f && map->GetId() < 2)
        {
            float const capped = std::max(combatReach, static_cast<float>(SIZE_OF_GRID_CELL));
            CombatReachState& st = g_combatReach[map->GetId()];
            if (capped < reach && !ViewerNear(st, creature))
            {
                // CheckCombatReach walks its threat list too (map thread, this pass).
                st.cappedCreatures.push_back(const_cast<Creature*>(creature));
                ++st.cappedCreaturePasses;
                kind = BCR_COMBAT_CAPPED;
                return capped;
            }
        }
        kind = BCR_COMBAT_FULL;
        return reach;
    }
    if (PlayerCellSleep(owner->GetGUIDLow()))
    {
        kind = BCR_OWN_CELL;
        return 0.0f; // Cell::CalculateCellArea: the standing cell alone
    }
    kind = BCR_AWAKE;
    uint32 const configured = sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_HEADLESS_GRID_ACTIVATION_DISTANCE);
    if (!configured)
        return reach;
    return std::min(reach, std::max(static_cast<float>(configured), static_cast<float>(SIZE_OF_GRID_CELL)));
}
} // namespace

namespace
{
// The cell pass's live settings, re-read every 10 s by the continents' own threads at the start of a pass (".reload
// config" changes them). The reaches are used while the map's thread marks the cells, SharedBands by the map's thread
// once per pass, SkipEmptyCells by each band slot (both answers visit the same cells in the same order).
std::atomic<int32> g_activeReach{0};    // MapUpdate.ActiveObjectGridActivationDistance; 0 = the full reach
std::atomic<int32> g_activeGoReach{-1}; // MapUpdate.ActiveGameObjectGridActivationDistance; -1 = as g_activeReach
std::atomic<int32> g_sharedBands{0};    // MapUpdate.Continents.MTCells.SharedBands
std::atomic<int32> g_skipEmptyCells{0}; // MapUpdate.SkipEmptyCells

void ReadCellSwitch(char const* name, std::atomic<int32>& value, int32 def, bool first)
{
    // A key that is missing later on keeps its value: after a reload that could not read the file every key is missing.
    int32 const old = value.load(std::memory_order_relaxed);
    int32 const now = std::max(def < 0 ? def : 0, sConfig.GetIntDefault(name, first ? def : old));
    value.store(now, std::memory_order_relaxed);
    if (first)
        sLog.outString("run switch %s: %d (re-read every 10 s)", name, now);
    else if (old != now)
        sLog.outString("run switch %s: %d -> %d", name, old, now);
}

void RefreshCellSwitches(uint32 now)
{
    static std::mutex lock;
    static bool read = false; // T4: under the lock
    static uint32 readAt = 0; // T4: under the lock
    std::lock_guard<std::mutex> guard(lock); // once per cell pass of a continent
    if (read && WorldTimer::getMSTimeDiff(readAt, now) < 10000)
        return;
    bool const first = !read;
    read = true;
    readAt = now;
    ReadCellSwitch("MapUpdate.ActiveObjectGridActivationDistance", g_activeReach, 0, first);
    ReadCellSwitch("MapUpdate.ActiveGameObjectGridActivationDistance", g_activeGoReach, -1, first);
    ReadCellSwitch("MapUpdate.Continents.MTCells.SharedBands", g_sharedBands, 0, first);
    ReadCellSwitch("MapUpdate.SkipEmptyCells", g_skipEmptyCells, 0, first);
    if (first && !CellWalk::RowWordsReadable())
        sLog.outError("MapUpdate.SkipEmptyCells has no effect: this build keeps its cell marks in another bit order");
}
}

static float CellUpdateReach(Map const* map, WorldObject const* object, BotCreatureInfo* info = nullptr)
{
    float const reach = object->GetGridActivationDistance();
    if (!map->IsContinent())
        return reach;

    if (!object->IsPlayer())
    {
        // K-7: a headless player's creature takes its owner's reach state (see above). With info (cell marking: K-4's
        // sampled passes, K-6) the owner is looked up whatever the switch, for the counts.
        if (object->IsCreature() && static_cast<Creature const*>(object)->GetCharmerOrOwnerGuid().IsPlayer())
        {
            bool const on = PetFollowsOwnerReach();
            if (on || info)
            {
                Creature const* creature = static_cast<Creature const*>(object);
                if (Player const* owner = HeadlessOwnerOf(map, creature))
                {
                    if (info)
                    {
                        info->owner = owner;
                        info->kind = BCR_OFF;
                    }
                    if (on)
                    {
                        BotCreatureReach kind = BCR_NONE;
                        float const botReach = BotCreatureReachOf(map, creature, owner, reach, kind);
                        if (info)
                            info->kind = kind;
                        return botReach;
                    }
                }
            }
        }

        int32 configuredActive = g_activeReach.load(std::memory_order_relaxed);
        if (object->IsGameObject())
        {
            // It never moves and needs no more than its own surroundings: its own value, when one is set.
            int32 const own = g_activeGoReach.load(std::memory_order_relaxed);
            if (own >= 0)
                configuredActive = own;
        }
        if (!configuredActive)
            return reach;

        float const activeReach = std::max(static_cast<float>(configuredActive), static_cast<float>(SIZE_OF_GRID_CELL));
        if (activeReach >= reach)
            return reach;

        // Someone looks through it (mind vision on a creature puts it in the active list
        // through its view point, without the active flag): that player's whole view is
        // centred here and must stay alive. A creature or game object owns no camera, so
        // any viewer is a player.
        if (const_cast<WorldObject*>(object)->GetViewPoint().hasViewers())
            return reach;

        if (object->IsGameObject())
            return activeReach;

        if (!object->IsCreature())
            return reach;

        Creature const* creature = static_cast<Creature const*>(object);
        if (creature->IsInCombat() || creature->GetCharmerOrOwnerGuid().IsPlayer())
            return reach;

        return activeReach;
    }

    Player const* player = static_cast<Player const*>(object);
    if (PlayerCellSleep(player->GetGUIDLow()))
    {
        // K-2: the same exceptions as the headless reach below.
        WorldSession const* session = player->GetSession();
        if (session && session->IsHeadless() && !player->IsInCombat() &&
            !player->HasAuraType(SPELL_AURA_BIND_SIGHT) && !player->GetCharmerGuid().IsPlayer())
        {
            g_cellSleepPasses.fetch_add(1, std::memory_order_relaxed);
            return 0.0f; // Cell::CalculateCellArea: the standing cell alone
        }
    }

    // K-5: a bot in combat with no real player or test anchor in view keeps the capped reach (same exceptions).
    float const combatReach = HeadlessCombatReach();
    if (combatReach > 0.0f && map->GetId() < 2 && player->IsInCombat())
    {
        float const capped = std::max(combatReach, static_cast<float>(SIZE_OF_GRID_CELL));
        WorldSession const* session = player->GetSession();
        if (capped < reach && session && session->IsHeadless() &&
            !player->HasAuraType(SPELL_AURA_BIND_SIGHT) && !player->GetCharmerGuid().IsPlayer())
        {
            CombatReachState& st = g_combatReach[map->GetId()];
            if (ViewerNear(st, player))
                ++st.keptPasses;
            else
            {
                ++st.cappedPasses;
                st.capped.push_back(const_cast<Player*>(player));
                return capped;
            }
        }
    }

    uint32 const configured = sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_HEADLESS_GRID_ACTIVATION_DISTANCE);
    if (!configured)
        return reach;

    float const headlessReach = std::max(static_cast<float>(configured), static_cast<float>(SIZE_OF_GRID_CELL));
    if (headlessReach >= reach)
        return reach;

    // IsHeadless is fixed for the life of the session, so a real player who
    // loses the connection keeps the full reach, and nothing here is written
    // by another thread.
    WorldSession const* session = player->GetSession();
    if (!session || !session->IsHeadless() || player->IsInCombat())
        return reach;

    // A real player who looks through this bot (mind vision) or controls it (mind control)
    // sees the world centred on the bot. hasViewers() cannot be the test for a player: its
    // own camera is always attached to its own view point.
    if (player->HasAuraType(SPELL_AURA_BIND_SIGHT) || player->GetCharmerGuid().IsPlayer())
        return reach;

    return headlessReach;
}

inline void Map::UpdateCellsAroundObject(uint32 now, uint32 diff, WorldObject const* object)
{
    if (!object || !object->IsInWorld() || !object->IsPositionValid())
        return;

    MaNGOS::ObjectUpdater updater(diff, now);
    TypeContainerVisitor<MaNGOS::ObjectUpdater, GridTypeMapContainer  > grid_object_update(updater);
    TypeContainerVisitor<MaNGOS::ObjectUpdater, WorldTypeMapContainer > world_object_update(updater);

    //lets update mobs/objects in ALL visible cells around player!
    CellArea area = Cell::CalculateCellArea(object->GetPositionX(), object->GetPositionY(), CellUpdateReach(this, object));

    for (uint32 x = area.low_bound.x_coord; x <= area.high_bound.x_coord; ++x)
    {
        for (uint32 y = area.low_bound.y_coord; y <= area.high_bound.y_coord; ++y)
        {
            // marked cells are those that have been visited
            // don't visit the same cell twice
            uint32 cell_id = (y * TOTAL_NUMBER_OF_CELLS_PER_MAP) + x;
            if (!isCellMarked(cell_id))
            {
                markCell(cell_id);
                CellPair pair(x, y);
                Cell cell(pair);
                cell.SetNoCreate();
                Visit(cell, grid_object_update);
                Visit(cell, world_object_update);
            }
        }
    }
}

inline void Map::MarkCellsAroundObject(WorldObject const* object)
{
    if (!object || !object->IsInWorld() || !object->IsPositionValid())
        return;

    CellArea area = Cell::CalculateCellArea(object->GetPositionX(), object->GetPositionY(), CellUpdateReach(this, object));

    for (uint32 x = area.low_bound.x_coord; x <= area.high_bound.x_coord; ++x)
    {
        for (uint32 y = area.low_bound.y_coord; y <= area.high_bound.y_coord; ++y)
        {
            uint32 cell_id = (y * TOTAL_NUMBER_OF_CELLS_PER_MAP) + x;
            markCell(cell_id);
        }
    }
}

// K-8 diag (planner 2026-12-19, wow's split): creatures on the two continents that went into evade, per COREPROF
// window: [map][0] leash or target unreachable (Creature::Update), [map][1] victim died (Creature::OnLeaveCombat after
// a unit that had it on its threat list died within kTargetDiedMs: it won), [map][2] no target left with its targets
// alive (OnLeaveCombat otherwise: lost them). OnLeaveCombat counts only living creatures no player owns. Any thread;
// printed and cleared with the "COREPROF cell sources" line.
enum ContinentEvade : uint32 { EVADE_LEASH, EVADE_VICTIM_DIED, EVADE_NO_TARGET, EVADE_KINDS };
std::atomic<uint64> g_continentEvades[2][EVADE_KINDS];
constexpr uint32 kTargetDiedMs = 10000;
std::mutex g_targetDiedLock;
// creature guid -> when a unit on its threat list died, and that unit (VictimKey) (T4: locked)
struct TargetDied { uint32 ms; uint64 victim; };
std::unordered_map<uint64, TargetDied> g_targetDiedAt;
// K-8 diag (R147: one map-1 window read victimDied= 242026 against 20-50): per continent and window, the "victim died"
// evades by creature entry and by victim, so the top of each names a die/leave-combat loop. g_targetDiedLock.
std::unordered_map<uint32, uint64> g_diedByEntry[2];
std::unordered_map<uint64, uint64> g_diedByVictim[2];

// "creature <entry> xN, victim player <guid>|creature <entry> xN", or "-" when the window had none; clears both.
std::string TakeVictimDiedTop(uint32 mapId)
{
    std::lock_guard<std::mutex> guard(g_targetDiedLock);
    std::pair<uint32, uint64> entryTop{0, 0};
    for (auto const& e : g_diedByEntry[mapId])
        if (e.second > entryTop.second)
            entryTop = e;
    std::pair<uint64, uint64> victimTop{0, 0};
    for (auto const& v : g_diedByVictim[mapId])
        if (v.second > victimTop.second)
            victimTop = v;
    g_diedByEntry[mapId].clear();
    g_diedByVictim[mapId].clear();
    if (!entryTop.second)
        return "-";
    char out[128];
    snprintf(out, sizeof(out), "creature %u x%llu, victim %s %u x%llu", entryTop.first,
        (unsigned long long)entryTop.second, (victimTop.first >> 32) ? "player" : "creature",
        uint32(victimTop.first & 0xFFFFFFFF), (unsigned long long)victimTop.second);
    return out;
}

// Walks that wandering creatures started (RandomMovementGenerator, the motion threads), per COREPROF window; printed
// and cleared with the "COREPROF cells walk" line.
std::atomic<uint64> g_wanderWalks[2];

void NoteWanderWalk(uint32 mapId)
{
    if (mapId < 2)
        g_wanderWalks[mapId].fetch_add(1, std::memory_order_relaxed);
}

void NoteContinentEvade(uint32 mapId) // Creature::Update: leash or unreachable target
{
    if (mapId < 2)
        g_continentEvades[mapId][EVADE_LEASH].fetch_add(1, std::memory_order_relaxed);
}

// victimKey: (1 << 32) | guid low for a player, the entry for a creature.
void NoteContinentTargetDied(uint64 creatureGuid, uint64 victimKey) // Unit::SetDeathState(JUST_DIED), a continent unit
{
    uint32 const now = WorldTimer::getMSTime();
    std::lock_guard<std::mutex> guard(g_targetDiedLock);
    if (g_targetDiedAt.size() > 50000)
    {
        for (auto itr = g_targetDiedAt.begin(); itr != g_targetDiedAt.end();)
            itr = WorldTimer::getMSTimeDiff(itr->second.ms, now) > kTargetDiedMs ? g_targetDiedAt.erase(itr) : std::next(itr);
    }
    g_targetDiedAt[creatureGuid] = TargetDied{now, victimKey};
}

void NoteContinentLeaveCombat(uint32 mapId, uint64 creatureGuid, uint32 creatureEntry) // Creature::OnLeaveCombat
{
    if (mapId >= 2)
        return;
    bool died = false;
    {
        std::lock_guard<std::mutex> guard(g_targetDiedLock);
        auto const itr = g_targetDiedAt.find(creatureGuid);
        if (itr != g_targetDiedAt.end())
        {
            died = WorldTimer::getMSTimeDiff(itr->second.ms, WorldTimer::getMSTime()) <= kTargetDiedMs;
            if (died)
            {
                ++g_diedByEntry[mapId][creatureEntry];
                ++g_diedByVictim[mapId][itr->second.victim];
            }
            g_targetDiedAt.erase(itr);
        }
    }
    g_continentEvades[mapId][died ? EVADE_VICTIM_DIED : EVADE_NO_TARGET].fetch_add(1, std::memory_order_relaxed);
}

namespace
{
// Set while this thread runs a continent's cell band (the MTCells workers and the map's own thread alike).
thread_local bool t_inCellThreadPhase = false;

// K-4: on a sampled pass each cell band slot also counts the objects in the cells it visits (the ObjectUpdater updates
// creatures, game objects and dynamic objects; players and corpses are not updated by the cells).
thread_local bool t_countCellObjects = false;
thread_local uint64 t_cellObjects[3] = { 0, 0, 0 }; // creatures, game objects, dynamic objects

struct CellObjectCounter
{
    template<class T> void Visit(GridRefManager<T>&) {}
    void Visit(CreatureMapType& m) { t_cellObjects[0] += m.getSize(); }
    void Visit(GameObjectMapType& m) { t_cellObjects[1] += m.getSize(); }
    void Visit(DynamicObjectMapType& m) { t_cellObjects[2] += m.getSize(); }
};

// K-6 (planner 2026-12-19; mangosd.conf MapUpdate.FarCellUpdateEvery, default 1 = every pass, 1..8; each continent's
// map thread re-reads it every 10 s before its cell pass, so ".reload config" changes it for an A-B-A in one run): on the
// two continents, a marked cell that no full-rate source reaches this pass is updated on every Nth pass only, staggered
// by cell id (cell + pass) % N, so 1/N of them update each pass. Full rate: cells reached by a real player, the test
// anchor (its visibility distance), a headless player in combat, an active creature in combat, or a player-watched or
// player-controlled object (mind vision, mind control). A far cell off its turn still updates now when it holds a
// creature in combat or one a player owns or controls (a pet, a charm).
// The diff: each object's update_diff is already its own real time since its last update (UpdateHelper), so a skipped
// pass just adds to it. The pass diff (p_time: spline, motion, creature AI) is the cell's own time since its last update,
// at least the pass diff and at most kFarMaxAccumMs (the clamps are counted), when the cell was visited within its last
// N passes; else the pass diff as today (a cell marked again after standing unmarked, or K-6 just switched on).
// Pre-existing, unchanged in kind: ObjectUpdater copies a cell's creature list before updating it, so a creature that
// walks into a cell visited later in the same pass is updated twice (its update_diff then near 0, its p_time again).
// Facts (core f130caa76+): MoveSpline::_updateState steps segment by segment (any diff); the motion generators and
// Creature AI take p_time ("AI not react good at real update delays", Creature.cpp: hence the cap); Unit::Update,
// regen, attack, combat, reactive and event timers and every GameObject timer take update_diff, which already reaches
// seconds when the server runs slow (208 ms ticks at 2000 bots) and minutes when a cell is marked again; aura periodic
// ticks (SpellAuras.cpp:617-625) drop ticks only past two periods (a diff above 2 s for a 1 s aura: not reached at N 4
// and 200 ms passes); respawn and corpse decay compare absolute or real time (late by at most N passes); transports
// are not in cells (Map::Add(Transport*), TransportMgr); creatures in combat never wait (above).
constexpr uint32 kFarMaxAccumMs = 1000;

struct FarCellState
{
    std::bitset<TOTAL_NUMBER_OF_CELLS_PER_MAP * TOTAL_NUMBER_OF_CELLS_PER_MAP> full; // this pass: full-rate cells
    std::bitset<TOTAL_NUMBER_OF_CELLS_PER_MAP * TOTAL_NUMBER_OF_CELLS_PER_MAP> combat; // K-8: headless-combat cells
    // K-8 (wow's review): the creatures in combat classified as a bot's fight this pass, on the map thread before the
    // bands (FarRateOf, NoteBotFights); the bands only read it. botFightChecked holds every creature classified.
    std::unordered_set<Creature const*> botFights;
    std::unordered_set<Creature const*> botFightChecked;
    std::vector<uint32> lastMs;   // per cell: when its objects were last updated
    std::vector<uint32> lastPass; // per cell: the pass of that update (0 = never)
    uint32 pass = 0;              // counts every cell pass of the continent, on or off
    uint32 every = 1;             // this pass's N; 1 = off (the callback reads it)
    uint32 combatEvery = 1;       // K-8: this pass's M; 1 = off
    bool On() const { return every > 1 || combatEvery > 1; }
    // The switches, read by the map thread only (FarCellEvery).
    uint32 configured = 1;
    uint32 combatConfigured = 1;
    bool combatLogged = false;
    uint32 readAtMs = 0;
    bool logged = false;
    // This pass, added once per band slot.
    std::atomic<uint64> farCount{0};
    std::atomic<uint64> turn{0};
    std::atomic<uint64> forced{0};
    std::atomic<uint64> clamped{0};
    std::atomic<uint64> combatCount{0};  // K-8: cells on the M cadence
    std::atomic<uint64> combatTurn{0};   //   of them updated on their turn
    std::atomic<uint64> combatForced{0}; //   of them updated off their turn (a fight that is not headless-only)
    std::atomic<uint64> combatPaced{0};  // K-8: N cells off their turn updated on an M turn (a headless-only fight)
    // Map thread: since the minute line, and since the COREPROF window (K-4 line).
    uint64 minPasses = 0, minMarked = 0, minFar = 0, minTurn = 0, minForced = 0, minClamped = 0;
    uint64 minCombat = 0, minCombatTurn = 0, minCombatForced = 0, minCombatPaced = 0;
    uint64 winPasses = 0, winFar = 0, winTurn = 0, winForced = 0;
    uint64 winCombat = 0, winCombatTurn = 0, winCombatForced = 0, winCombatPaced = 0;
    uint32 lastLineMs = 0;
    bool started = false;
};
FarCellState g_farCells[2];

// The map's own thread, before its cell pass: MapUpdate.FarCellUpdateEvery, re-read every 10 s, so every band of a pass
// sees the same N. Logs "run switch MapUpdate.FarCellUpdateEvery (map M): old -> new" at the first read and on change.
uint32 FarCellEvery(FarCellState& st, uint32 mapId, uint32 now)
{
    if (st.readAtMs && WorldTimer::getMSTimeDiff(st.readAtMs, now) < 10000)
        return st.configured;
    st.readAtMs = now ? now : 1;
    uint32 const n = uint32(std::min(8, std::max(1, sConfig.GetIntDefault("MapUpdate.FarCellUpdateEvery", 1))));
    if (!st.logged || n != st.configured)
        sLog.outString("run switch MapUpdate.FarCellUpdateEvery (map %u): %u -> %u%s", mapId, st.configured, n, n > 1 ? "" : " (off)");
    st.logged = true;
    st.configured = n;
    // K-8: MapUpdate.FarCombatCellUpdateEvery (1..4), read with K-6's switch.
    uint32 const m = uint32(std::min(4, std::max(1, sConfig.GetIntDefault("MapUpdate.FarCombatCellUpdateEvery", 1))));
    if (!st.combatLogged || m != st.combatConfigured)
        sLog.outString("run switch MapUpdate.FarCombatCellUpdateEvery (map %u): %u -> %u%s", mapId, st.combatConfigured, m, m > 1 ? "" : " (off)");
    st.combatLogged = true;
    st.combatConfigured = m;
    return n;
}

// K-8: the unit is a headless player, or a headless player owns or charms it (a bot's pet, guardian, totem, charm).
bool HeadlessSide(Unit const* unit)
{
    Player const* const player = unit ? unit->GetCharmerOrOwnerPlayerOrPlayerItself() : nullptr;
    WorldSession const* const session = player ? player->GetSession() : nullptr;
    return session && session->IsHeadless();
}

// K-8: a creature in combat fights only headless players (and their creatures): its victim and every unit on its
// threat list are on the headless side. False when it has neither (a fight we cannot see keeps the full rate).
bool HeadlessOnlyFight(Creature const* creature)
{
    bool any = false;
    if (Unit const* victim = creature->GetVictim())
    {
        if (!HeadlessSide(victim))
            return false;
        any = true;
    }
    for (HostileReference const* ref : creature->GetThreatManager().getThreatList())
    {
        if (!HeadlessSide(ref->getTarget()))
            return false;
        any = true;
    }
    return any;
}

// K-8: a creature in combat whose fight is a bot's: a headless player's own creature, or one fighting only them.
bool HeadlessCombatCreature(Creature const* creature)
{
    return HeadlessSide(creature) || HeadlessOnlyFight(creature);
}

// A far cell off its turn that holds a creature in combat or one a player owns or controls updates now. K-8 (botFights
// set): a creature in combat classified as a bot's fight this pass no longer forces it (headlessFight notes it); one
// not classified (it entered combat after the marking, or no bot holds it) forces it, as before (fail closed).
struct FarCellBusyCheck
{
    bool busy = false;
    std::unordered_set<Creature const*> const* botFights = nullptr;
    bool headlessFight = false;
    template<class T> void Visit(GridRefManager<T>&) {}
    void Visit(CreatureMapType& m)
    {
        for (auto itr = m.begin(); !busy && itr != m.end(); ++itr)
        {
            Creature const* creature = itr->getSource();
            if (creature->IsInCombat())
            {
                if (botFights && botFights->count(creature))
                    headlessFight = true;
                else
                    busy = true;
                continue;
            }
            ObjectGuid const ownerGuid = creature->GetCharmerOrOwnerGuid();
            // K-7: a headless player's creature out of combat has its owner's rate (the owner's own cells).
            busy = ownerGuid.IsPlayer() &&
                !(g_petOwnerReach.load(std::memory_order_relaxed) && HeadlessOwnerBit(ownerGuid.GetCounter()));
        }
    }
};

struct CellThreadPhaseScope
{
    CellThreadPhaseScope() { t_inCellThreadPhase = true; }
    ~CellThreadPhaseScope() { t_inCellThreadPhase = false; }
};

// Cell parts (TEMPORARY, coordinator 2026-12-24; question: how much of `cells` is mobs, pets, game objects or overhead):
// what one band slot spent per kind of object. Each slot fills its own and the map's thread reads it after the wait.
// Nanoseconds, because a batch often takes less than 1 us and rounding each one down would lose time.
struct CellKindTimes
{
    enum Kind : uint8 { CREATURES, PETS, GAMEOBJECTS, DYNAMIC, SCAN, BUSY, KINDS }; // SCAN: grid walk, K-4 count; BUSY: far-cell check
    uint64 ns[KINDS] = {};
    uint64 count[SCAN] = {};
    uint64 slowestBandNs = 0; // the longest this slot spent in one band of one step; Add leaves it out

    uint64 Total() const
    {
        uint64 all = 0;
        for (uint64 part : ns)
            all += part;
        return all;
    }

    void Add(CellKindTimes const& other)
    {
        for (uint32 k = 0; k < KINDS; ++k)
            ns[k] += other.ns[k];
        for (uint32 k = 0; k < SCAN; ++k)
            count[k] += other.count[k];
    }
};

uint64 NsSince(std::chrono::steady_clock::time_point& last)
{
    auto const now = std::chrono::steady_clock::now();
    uint64 const ns = uint64(std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count());
    last = now;
    return ns;
}

// MaNGOS::ObjectUpdater with the time kept per kind; same objects, same order. The clock is read once per updated cell
// that holds something, once per non-empty list, and once more where a list changes between pets and other creatures.
struct TimedObjectUpdater
{
    explicit TimedObjectUpdater(uint32 now) : i_now(now) {}

    void NewCell(uint32 diff)
    {
        i_timeDiff = diff;
        m_inCell = false;
    }

    template<class T> void Visit(GridRefManager<T>&) {} // players, corpses, cameras: ObjectUpdater skips them too
    void Visit(CreatureMapType& m)
    {
        if (m.isEmpty())
            return;
        Begin();
        std::vector<Creature*> creaturesToUpdate;
        for (auto const& iter : m)
            creaturesToUpdate.push_back(iter.getSource());

        CellKindTimes::Kind kind = KindOf(creaturesToUpdate.front());
        for (Creature* creature : creaturesToUpdate)
        {
            CellKindTimes::Kind const next = KindOf(creature);
            if (next != kind)
            {
                times.ns[kind] += NsSince(last);
                kind = next;
            }
            ++times.count[kind];
            WorldObject::UpdateHelper helper(creature);
            helper.UpdateRealTime(i_now, i_timeDiff);
        }
        times.ns[kind] += NsSince(last);
    }
    void Visit(GameObjectMapType& m) { UpdateList(m, CellKindTimes::GAMEOBJECTS); }
    void Visit(DynamicObjectMapType& m) { UpdateList(m, CellKindTimes::DYNAMIC); }

    CellKindTimes times;
    std::chrono::steady_clock::time_point last; // the callback starts it, only when timed

private:
    static CellKindTimes::Kind KindOf(Creature const* creature)
    {
        return creature->IsPet() ? CellKindTimes::PETS : CellKindTimes::CREATURES;
    }

    // The time since the last batch was the walk to this cell; between two lists of one cell there is nothing to charge.
    void Begin()
    {
        if (m_inCell)
            return;
        m_inCell = true;
        times.ns[CellKindTimes::SCAN] += NsSince(last);
    }

    template<class T> void UpdateList(GridRefManager<T>& m, CellKindTimes::Kind kind)
    {
        if (m.isEmpty())
            return;
        Begin();
        times.count[kind] += m.getSize();
        MaNGOS::ObjectUpdater updater(i_timeDiff, i_now);
        updater.Visit(m);
        times.ns[kind] += NsSince(last);
    }

    uint32 i_timeDiff = 0;
    uint32 i_now;
    bool m_inCell = false;
};

// Where the band slot about to run puts its times; null = not timed. Consumed by the callback, as t_countCellObjects is.
thread_local CellKindTimes* t_cellKindOut = nullptr;

// The band slot about to run takes its bands from this counter, shared by the slots of one step; null = every slot has
// its fixed bands. Handed over and consumed as t_cellKindOut is.
thread_local std::atomic<uint32>* t_cellBandNext = nullptr;

bool DeferPoolsEnabled()
{
    static bool const enabled = sConfig.GetBoolDefault("MapUpdate.Continents.MTCells.DeferPools", false);
    return enabled;
}

std::atomic<uint64> s_deferredPoolOps{0};
}

bool Map::InCellThreadPhase()
{
    return t_inCellThreadPhase;
}

bool Map::DeferPoolOp(DeferredPoolOp op, uint16 poolId, ObjectGuid const& guid)
{
    if (!t_inCellThreadPhase || !DeferPoolsEnabled())
        return false;

    {
        std::lock_guard<std::mutex> lock(m_deferredPoolLock);
        m_deferredPools.push_back({ op, poolId, guid });
    }

    uint64 const n = ++s_deferredPoolOps;
    if ((n & (n - 1)) == 0)
        sLog.outString("POOLS: pool %u change from a cell thread (%s on map %u) run after the cell phase (%llu in all)",
            uint32(poolId), guid.GetString().c_str(), GetId(), (unsigned long long)n);
    return true;
}

void Map::RunDeferredPoolOps()
{
    std::vector<DeferredPool> ops;
    {
        std::lock_guard<std::mutex> lock(m_deferredPoolLock);
        ops.swap(m_deferredPools);
    }
    if (ops.empty())
        return;

    MapPersistentState* state = GetPersistentState();
    if (!state)
        return;

    for (DeferredPool const& d : ops)
    {
        uint32 const lowGuid = d.guid.GetCounter();
        switch (d.op)
        {
            case DeferredPoolOp::CreatureUpdate:
                sPoolMgr.UpdatePool<Creature>(*state, d.poolId, lowGuid);
                break;
            case DeferredPoolOp::GameObjectUpdate:
                sPoolMgr.UpdatePool<GameObject>(*state, d.poolId, lowGuid);
                break;
            case DeferredPoolOp::GameObjectDespawn:
                sPoolMgr.GetPoolGameObjects(d.poolId).DespawnObject(*state, lowGuid);
                break;
            case DeferredPoolOp::GameObjectDespawnThenUpdate:
                sPoolMgr.GetPoolGameObjects(d.poolId).DespawnObject(*state, lowGuid);
                if (GameObject* go = GetGameObject(d.guid))
                {
                    if (!go->IsDeleted())
                    {
                        sLog.outInfo("[Pool #%u] %s is not deleted but should be", uint32(d.poolId), go->GetGuidStr().c_str());
                        go->AddObjectToRemoveList();
                    }
                }
                sPoolMgr.UpdatePool<GameObject>(*state, d.poolId, lowGuid);
                break;
        }
    }
}

inline void Map::UpdateActiveCellsCallback(uint32 diff, uint32 now, uint32 threadId, uint32 totalThreads, uint32 step)
{
    CellThreadPhaseScope cellThreadPhase;
    MaNGOS::ObjectUpdater updater(diff, now);
    TypeContainerVisitor<MaNGOS::ObjectUpdater, GridTypeMapContainer  > grid_object_update(updater);
    TypeContainerVisitor<MaNGOS::ObjectUpdater, WorldTypeMapContainer > world_object_update(updater);
    CellObjectCounter counter;
    TypeContainerVisitor<CellObjectCounter, GridTypeMapContainer  > grid_object_count(counter);
    TypeContainerVisitor<CellObjectCounter, WorldTypeMapContainer > world_object_count(counter);
    // K-4: the flag is consumed here, so a pool thread never carries it into another map's cell update.
    bool const countObjects = t_countCellObjects;
    t_countCellObjects = false;
    CellKindTimes* const kindOut = t_cellKindOut;
    t_cellKindOut = nullptr;
    std::atomic<uint32>* const bandNext = t_cellBandNext;
    t_cellBandNext = nullptr;
    TimedObjectUpdater timedUpdater(now);
    if (kindOut)
        timedUpdater.last = std::chrono::steady_clock::now();
    auto bandStart = timedUpdater.last;
    TypeContainerVisitor<TimedObjectUpdater, GridTypeMapContainer  > timed_grid_update(timedUpdater);
    TypeContainerVisitor<TimedObjectUpdater, WorldTypeMapContainer > timed_world_update(timedUpdater);
    // K-6: read-only during the bands, except lastMs (each cell is visited by one slot per pass).
    FarCellState* const farState = GetId() < 2 && g_farCells[GetId()].On() ? &g_farCells[GetId()] : nullptr;
    uint64 farCells = 0, farTurn = 0, farForced = 0, farClamped = 0;
    uint64 combatCells = 0, combatTurn = 0, combatForced = 0, combatPaced = 0; // K-8

    // Nobody marks a cell while the bands run, so a row's marked cells can be listed first.
    bool const skipEmpty = g_skipEmptyCells.load(std::memory_order_relaxed) && CellWalk::RowWordsReadable();
    uint16 rowCells[TOTAL_NUMBER_OF_CELLS_PER_MAP];
    uint32 const safeDistCells = static_cast<uint32>(sWorld.getConfig(CONFIG_UINT32_MTCELLS_SAFEDISTANCE) / SIZE_OF_GRID_CELL + 1);
    CellWalk::BandRows rows(TOTAL_NUMBER_OF_CELLS_PER_MAP, safeDistCells, threadId, totalThreads, step, bandNext);
    while (rows.Next())
    {
        if (kindOut && rows.FirstOfBand())
            timedUpdater.times.slowestBandNs = std::max(timedUpdater.times.slowestBandNs, NsSince(bandStart));
        uint32 const y = rows.Row();
        uint32 const rowCount = skipEmpty ? CellWalk::MarkedInRow<TOTAL_NUMBER_OF_CELLS_PER_MAP>(marked_cells, y, rowCells) :
            CellWalk::MarkedInRowByCell<TOTAL_NUMBER_OF_CELLS_PER_MAP>(marked_cells, y, rowCells);
        for (uint32 i = 0; i < rowCount; ++i)
        {
            uint32 const x = rowCells[i];
            uint32 const cellId = (y * TOTAL_NUMBER_OF_CELLS_PER_MAP) + x;
            CellPair pair(x, y);
            Cell cell(pair);
            cell.SetNoCreate();
            uint32 cellDiff = diff;
            if (farState)
            {
                // K-8: a cell whose only full-rate sources were bots' fights is on the M cadence, other far cells on
                // K-6's N (1 = every pass while only K-8 is on); both staggered by (cell + pass).
                uint32 const n = farState->every;
                uint32 const m = farState->combatEvery;
                if (!farState->full.test(cellId))
                {
                    bool const combatCell = m > 1 && farState->combat.test(cellId);
                    uint32 const e = combatCell ? m : n;
                    ++(combatCell ? combatCells : farCells);
                    if ((cellId + farState->pass) % e == 0)
                        ++(combatCell ? combatTurn : farTurn);
                    else
                    {
                        if (kindOut)
                            timedUpdater.times.ns[CellKindTimes::SCAN] += NsSince(timedUpdater.last);
                        FarCellBusyCheck check;
                        check.botFights = m > 1 ? &farState->botFights : nullptr;
                        TypeContainerVisitor<FarCellBusyCheck, GridTypeMapContainer  > grid_check(check);
                        TypeContainerVisitor<FarCellBusyCheck, WorldTypeMapContainer > world_check(check);
                        Visit(cell, grid_check);
                        if (!check.busy)
                            Visit(cell, world_check);
                        if (kindOut)
                            timedUpdater.times.ns[CellKindTimes::BUSY] += NsSince(timedUpdater.last);
                        if (check.busy)
                            ++(combatCell ? combatForced : farForced);
                        else if (check.headlessFight && m < e && (cellId + farState->pass) % m == 0)
                            ++combatPaced; // an N cell with a bot's fight in it keeps at least the M rate
                        else
                            continue; // waits for its turn
                    }
                }
                uint32 const lastPass = farState->lastPass[cellId];
                if (lastPass && farState->pass - lastPass <= std::max(n, m))
                {
                    uint32 const elapsed = WorldTimer::getMSTimeDiff(farState->lastMs[cellId], now);
                    if (elapsed > kFarMaxAccumMs)
                        ++farClamped;
                    cellDiff = std::max(diff, std::min(elapsed, kFarMaxAccumMs));
                }
                farState->lastMs[cellId] = now;
                farState->lastPass[cellId] = farState->pass;
            }
            if (countObjects)
            {
                Visit(cell, grid_object_count);
                Visit(cell, world_object_count);
            }
            if (kindOut)
            {
                timedUpdater.NewCell(cellDiff);
                Visit(cell, timed_grid_update);
                Visit(cell, timed_world_update);
            }
            else if (cellDiff == diff)
            {
                Visit(cell, grid_object_update);
                Visit(cell, world_object_update);
            }
            else
            {
                MaNGOS::ObjectUpdater farUpdater(cellDiff, now);
                TypeContainerVisitor<MaNGOS::ObjectUpdater, GridTypeMapContainer  > far_grid_update(farUpdater);
                TypeContainerVisitor<MaNGOS::ObjectUpdater, WorldTypeMapContainer > far_world_update(farUpdater);
                Visit(cell, far_grid_update);
                Visit(cell, far_world_update);
            }
        }
    }
    if (farState)
    {
        farState->farCount.fetch_add(farCells, std::memory_order_relaxed);
        farState->turn.fetch_add(farTurn, std::memory_order_relaxed);
        farState->forced.fetch_add(farForced, std::memory_order_relaxed);
        farState->clamped.fetch_add(farClamped, std::memory_order_relaxed);
        farState->combatCount.fetch_add(combatCells, std::memory_order_relaxed);
        farState->combatTurn.fetch_add(combatTurn, std::memory_order_relaxed);
        farState->combatForced.fetch_add(combatForced, std::memory_order_relaxed);
        farState->combatPaced.fetch_add(combatPaced, std::memory_order_relaxed);
    }
    if (kindOut)
    {
        timedUpdater.times.slowestBandNs = std::max(timedUpdater.times.slowestBandNs, NsSince(bandStart));
        timedUpdater.times.ns[CellKindTimes::SCAN] += NsSince(timedUpdater.last);
        *kindOut = timedUpdater.times;
    }
}

// K-3 measure (planner 2026-12-19): how busy each MTCells band slot is, per step, on the two continents. Filled only
// while Diag.CoreProfile.IntervalSec is set; each continent's entry is touched only by that map's own update thread
// (the slots write their own vector element, read after the step's wait). The COREPROF window prints and clears it.
namespace
{
uint32 CoreProfileIntervalMs();

struct CellBandBusy
{
    uint64 maxUs = 0;   // per step: the busiest slot, summed
    uint64 sumUs = 0;   // per step: all slots, summed (mean = sumUs / slots)
    uint64 steps = 0;
    uint64 skipped = 0; // K-4: sampled steps, not timed; the times are scaled up by (steps + skipped) / steps
    uint32 slots = 0;   // the last step's slot count (threads + the map's own)
};
CellBandBusy g_cellBandBusy[2];

// Cell parts: where the `cells` section goes, on the two continents, while Diag.CoreProfile.IntervalSec is set. Wall
// times are the map's own thread; allSlots adds up every band slot (thread time, more than the wall when they overlap);
// busiest is the slot each step waited for. Every pass counts, K-4's sampled ones too (their counting is in SCAN).
// Touched only by the map's own thread; printed and cleared with the COREPROF window.
struct CellParts
{
    uint64 markNs = 0;    // wall: clearing and marking cells, the reach and far-cell preparation
    uint64 bandsNs = 0;   // wall: both steps, from handing out the work to the last slot's end
    uint64 afterNs = 0;   // wall: the far-cell counters, pool changes the bands put off
    uint64 motionNs = 0;  // wall: the motion phase
    uint64 synchNs = 0;   // wall: passes on the one-thread path (MTCells off), not split by kind
    uint64 passes = 0;
    uint64 synchPasses = 0;
    uint64 motionUnits = 0;
    uint64 slowestBandNs = 0; // per step the longest single band of any slot, summed: shared bands can't get a step below it
    CellKindTimes allSlots;
    CellKindTimes busiest;
};
CellParts g_cellParts[2];

// K-4 measure (planner 2026-12-19): on the two continents, while Diag.CoreProfile.IntervalSec is set, one cell pass in
// kCellSourceSampleEvery splits the marked cells by what marked them (a cell can be marked by several kinds: "any" =
// cells a kind marks, "alone" = cells only that kind marks, which is what removing that kind would save) and counts the
// objects in the marked cells (what the cell update costs scales with). The sampled passes are left out of the K-3
// band times (counting adds to them). Touched only by the map's own thread, except the object counts (atomic, added by
// each band slot); printed and cleared with the COREPROF window.
constexpr uint32 kCellSourceSampleEvery = 16;

enum CellSource : uint8
{
    CELL_SRC_PLAYER,          // a real player (a client)
    CELL_SRC_BOT_AWAKE,       // a headless player out of combat with a reach
    CELL_SRC_BOT_ASLEEP,      // a headless player asleep (K-2: its own cell)
    CELL_SRC_BOT_COMBAT,      // a headless player in combat
    CELL_SRC_GO,              // an active game object (doors, large objects)
    CELL_SRC_FORMATION,       // an active creature of a formation, out of combat
    CELL_SRC_CREATURE_COMBAT, // an active creature in combat that no player owns or controls (the full reach)
    // K-7: what was "other". A creature a player owns or controls is counted by its owner, in or out of combat.
    CELL_SRC_BOT_PET,         // a headless player's pet
    CELL_SRC_BOT_SUMMON,      // a headless player's other creature (guardian, totem, summon, charm)
    CELL_SRC_PLAYER_CREATURE, // a real player's creature (or one whose owner is not on this map)
    CELL_SRC_ACTIVE_SPAWN,    // any other active creature out of combat (active spawn flag, large AOI)
    CELL_SRC_DYNOBJ,          // a dynamic object (far sight)
    CELL_SRC_OTHER,           // anything else
    CELL_SRC_COUNT
};
static_assert(CELL_SRC_COUNT <= 16, "CellSourceProfile::mask holds 16 kinds");
char const* const kCellSourceNames[CELL_SRC_COUNT] =
    { "player", "bot awake", "bot asleep", "bot combat", "go", "formation", "creature combat",
      "bot pet", "bot summon", "player creature", "active spawn", "dynobj", "other" };

struct CellSourceProfile
{
    std::vector<uint16> mask;    // per cell: the kinds that marked it (bit per CellSource), zeroed after each tally
    std::vector<uint32> touched; // the cells with a nonzero mask
    uint32 passCounter = 0;
    uint64 passes = 0;
    uint64 marked = 0;
    uint64 sources[CELL_SRC_COUNT] = {};
    uint64 any[CELL_SRC_COUNT] = {};
    uint64 alone[CELL_SRC_COUNT] = {};
    std::atomic<uint64> objects[3] = {}; // creatures, game objects, dynamic objects
    uint64 botReach[BCR_COUNT] = {};     // K-7: headless players' creatures by the reach they took
    uint64 botPets = 0;                  // K-7: headless players' pets, and those > 40 yd from their owner
    uint64 botPetsFar = 0;

    void Tally()
    {
        for (uint32 cellId : touched)
        {
            uint16 const m = mask[cellId];
            for (uint32 c = 0; c < CELL_SRC_COUNT; ++c)
            {
                uint16 const bit = uint16(1u << c);
                if (m & bit)
                {
                    ++any[c];
                    if (m == bit)
                        ++alone[c];
                }
            }
            mask[cellId] = 0;
        }
        marked += touched.size();
        ++passes;
        touched.clear();
    }

    void Reset()
    {
        passes = 0;
        marked = 0;
        for (uint32 c = 0; c < CELL_SRC_COUNT; ++c)
            sources[c] = any[c] = alone[c] = 0;
        for (auto& n : botReach)
            n = 0;
        botPets = botPetsFar = 0;
        for (auto& n : objects)
            n.store(0, std::memory_order_relaxed);
    }
};
CellSourceProfile g_cellSource[2];

CellSource CellSourceOf(WorldObject const* object, float reach, BotCreatureInfo const& info)
{
    if (object->IsPlayer())
    {
        Player const* player = static_cast<Player const*>(object);
        WorldSession const* session = player->GetSession();
        if (!session || !session->IsHeadless())
            return CELL_SRC_PLAYER;
        if (player->IsInCombat())
            return CELL_SRC_BOT_COMBAT;
        return reach <= 0.0f ? CELL_SRC_BOT_ASLEEP : CELL_SRC_BOT_AWAKE;
    }
    if (object->IsGameObject())
        return CELL_SRC_GO;
    if (object->IsCreature())
    {
        Creature const* creature = static_cast<Creature const*>(object);
        if (info.owner)
            return creature->IsPet() ? CELL_SRC_BOT_PET : CELL_SRC_BOT_SUMMON;
        if (creature->GetCharmerOrOwnerGuid().IsPlayer())
            return CELL_SRC_PLAYER_CREATURE;
        if (creature->IsInCombat())
            return CELL_SRC_CREATURE_COMBAT;
        if (CreatureGroup* group = creature->GetCreatureGroup())
            if (group->IsFormation())
                return CELL_SRC_FORMATION;
        return CELL_SRC_ACTIVE_SPAWN;
    }
    if (object->GetTypeId() == TYPEID_DYNAMICOBJECT)
        return CELL_SRC_DYNOBJ;
    return CELL_SRC_OTHER;
}

// K-8 (map thread, before the bands): classify a creature in combat once per pass; a bot's fight goes in botFights.
bool ClassifyBotFight(FarCellState& st, Creature const* creature)
{
    if (st.botFights.count(creature))
        return true;
    if (!st.botFightChecked.insert(creature).second)
        return false;
    if (!HeadlessCombatCreature(creature))
        return false;
    st.botFights.insert(creature);
    return true;
}

// K-8: the creatures holding a bot (or a bot's creature) in combat on their threat lists, classified on the map
// thread so the band busy check never walks a threat list.
void NoteBotFights(FarCellState& st, WorldObject const* object)
{
    if (!object->IsPlayer() && !object->IsCreature())
        return;
    Unit* const unit = const_cast<Unit*>(static_cast<Unit const*>(object));
    if (!unit->IsInCombat() || !HeadlessSide(unit))
        return;
    for (HostileReference* ref = unit->GetHostileRefManager().getFirst(); ref; ref = ref->next())
        if (Unit* const source = ref->getSourceUnit())
            if (source->IsCreature() && source->IsInCombat())
                ClassifyBotFight(st, static_cast<Creature const*>(source));
}

// K-6: the rate a source's cells keep (see FarCellUpdateEvery and FarCellPolicy.h): full, far (N), or K-8's combat
// cadence (M). Without K-8 (st.combatEvery 1) a bot's fight is full rate, as before.
using FarCellPolicy::FarRate;
using FarCellPolicy::FAR_RATE_FAR;
using FarCellPolicy::FAR_RATE_COMBAT;
using FarCellPolicy::FAR_RATE_FULL;

FarRate FarRateOf(FarCellState& st, WorldObject const* object, CellSource source, BotCreatureInfo const& info)
{
    bool const k8 = st.combatEvery > 1;
    FarCellPolicy::Facts f;
    f.realPlayer = source == CELL_SRC_PLAYER;
    f.botCombat = source == CELL_SRC_BOT_COMBAT;
    f.creatureCombatSource = source == CELL_SRC_CREATURE_COMBAT;
    f.player = object->IsPlayer();
    if (f.player)
    {
        Player const* player = static_cast<Player const*>(object);
        f.playerLooksOrCharmed = player->HasAuraType(SPELL_AURA_BIND_SIGHT) || player->GetCharmerGuid().IsPlayer();
    }
    else
    {
        f.viewers = const_cast<WorldObject*>(object)->GetViewPoint().hasViewers();
        f.creature = object->IsCreature();
    }
    Creature const* const creature = f.creature ? static_cast<Creature const*>(object) : nullptr;
    if (creature)
    {
        f.inCombat = creature->IsInCombat();
        f.ownedByPlayer = creature->GetCharmerOrOwnerGuid().IsPlayer();
        if (f.inCombat && k8)
        {
            if (Player const* owner = creature->GetCharmerOrOwnerPlayerOrPlayerItself())
                f.ownerLooksOrCharmed = owner->HasAuraType(SPELL_AURA_BIND_SIGHT) || owner->GetCharmerGuid().IsPlayer();
            f.botFight = ClassifyBotFight(st, creature);
        }
        if (info.owner && info.kind != BCR_OFF)
        {
            f.botOwnerInfo = true;
            f.botOwnerLooksOrCharmed = info.owner->HasAuraType(SPELL_AURA_BIND_SIGHT) || info.owner->GetCharmerGuid().IsPlayer();
            f.botOwnerInCombat = info.owner->IsInCombat();
        }
    }
    return FarCellPolicy::Rate(f, k8);
}

// MarkCellsAroundObject plus, when given, the per-cell kind bits (K-4) and the full-rate cells (K-6); the same reach,
// computed once.
void MarkCellsBySource(Map* map, CellSourceProfile* prof, FarCellState* farState, WorldObject const* object)
{
    if (!object || !object->IsInWorld() || !object->IsPositionValid())
        return;

    BotCreatureInfo info;
    float const reach = CellUpdateReach(map, object, &info);
    CellSource const source = CellSourceOf(object, reach, info);
    if (prof)
    {
        ++prof->sources[source];
        if (info.owner)
        {
            ++prof->botReach[info.kind];
            if (source == CELL_SRC_BOT_PET)
            {
                ++prof->botPets;
                float const dx = object->GetPositionX() - info.owner->GetPositionX();
                float const dy = object->GetPositionY() - info.owner->GetPositionY();
                if (dx * dx + dy * dy > 40.0f * 40.0f)
                    ++prof->botPetsFar;
            }
        }
    }
    FarRate const rate = farState ? FarRateOf(*farState, object, source, info) : FAR_RATE_FAR;
    if (farState && farState->combatEvery > 1)
        NoteBotFights(*farState, object);
    uint16 const bit = uint16(1u << source);
    CellArea area = Cell::CalculateCellArea(object->GetPositionX(), object->GetPositionY(), reach);
    for (uint32 x = area.low_bound.x_coord; x <= area.high_bound.x_coord; ++x)
    {
        for (uint32 y = area.low_bound.y_coord; y <= area.high_bound.y_coord; ++y)
        {
            uint32 const cellId = (y * TOTAL_NUMBER_OF_CELLS_PER_MAP) + x;
            map->markCell(cellId);
            if (prof)
            {
                uint16& m = prof->mask[cellId];
                if (!m)
                    prof->touched.push_back(cellId);
                m |= bit;
            }
            if (rate == FAR_RATE_FULL)
                farState->full.set(cellId);
            else if (rate == FAR_RATE_COMBAT)
                farState->combat.set(cellId);
        }
    }
}

// K-6: the cells within the visibility distance of a test anchor keep the full rate (it marks nothing itself).
void MarkAnchorFull(Map const* map, FarCellState& farState)
{
    for (CellAnchor const& anchor : g_cellAnchors)
    {
        if (!anchor.OnMap(map->GetId()))
            continue;
        CellArea area = Cell::CalculateCellArea(anchor.x.load(std::memory_order_relaxed),
            anchor.y.load(std::memory_order_relaxed), World::GetMaxVisibleDistanceOnContinents());
        for (uint32 x = area.low_bound.x_coord; x <= area.high_bound.x_coord; ++x)
            for (uint32 y = area.low_bound.y_coord; y <= area.high_bound.y_coord; ++y)
                farState.full.set((y * TOTAL_NUMBER_OF_CELLS_PER_MAP) + x);
    }
}

// A band slot's object counts, after its callback (any thread).
void FlushCellObjects(CellSourceProfile* prof)
{
    if (!prof)
        return;
    for (uint32 k = 0; k < 3; ++k)
    {
        prof->objects[k].fetch_add(t_cellObjects[k], std::memory_order_relaxed);
        t_cellObjects[k] = 0;
    }
    t_countCellObjects = false;
}
} // namespace

inline void Map::UpdateActiveCellsAsynch(uint32 now, uint32 diff)
{
    bool const bandProf = GetId() < 2 && CoreProfileIntervalMs() != 0;
    std::chrono::steady_clock::time_point partLast;
    if (bandProf)
        partLast = std::chrono::steady_clock::now();
    resetMarkedCells();
    PrepareCombatReach(this, m_mapRefManager);

    // K-4: a sampled pass marks the same cells and records which kinds marked them.
    CellSourceProfile* const srcProf =
        bandProf && ++g_cellSource[GetId()].passCounter % kCellSourceSampleEvery == 0 ? &g_cellSource[GetId()] : nullptr;
    // K-6: this pass's N (one read, before any band), the full-rate cells and the stagger. The pass count runs while
    // K-6 is off too, so a cell's lastPass from before an off spell reads as stale when it is switched on again.
    FarCellState* farState = nullptr;
    if (GetId() < 2)
    {
        FarCellState& st = g_farCells[GetId()];
        st.every = FarCellEvery(st, GetId(), now);
        st.combatEvery = st.combatConfigured;
        ++st.pass;
        if (st.On())
        {
            farState = &st;
            st.full.reset();
            st.combat.reset();
            st.botFights.clear();
            st.botFightChecked.clear();
            if (st.lastMs.empty())
            {
                st.lastMs.assign(size_t(TOTAL_NUMBER_OF_CELLS_PER_MAP) * TOTAL_NUMBER_OF_CELLS_PER_MAP, 0);
                st.lastPass.assign(size_t(TOTAL_NUMBER_OF_CELLS_PER_MAP) * TOTAL_NUMBER_OF_CELLS_PER_MAP, 0);
            }
            MarkAnchorFull(this, st);
        }
    }
    if (!srcProf && !farState)
    {
        // Mark all cells that need update
        for (m_mapRefIter = m_mapRefManager.begin(); m_mapRefIter != m_mapRefManager.end(); ++m_mapRefIter)
            MarkCellsAroundObject(m_mapRefIter->getSource());

        for (m_activeNonPlayersIter = m_activeNonPlayers.begin(); m_activeNonPlayersIter != m_activeNonPlayers.end(); ++m_activeNonPlayersIter)
            MarkCellsAroundObject(*m_activeNonPlayersIter);
    }
    else
    {
        if (srcProf && srcProf->mask.empty())
            srcProf->mask.assign(size_t(TOTAL_NUMBER_OF_CELLS_PER_MAP) * TOTAL_NUMBER_OF_CELLS_PER_MAP, 0);

        for (m_mapRefIter = m_mapRefManager.begin(); m_mapRefIter != m_mapRefManager.end(); ++m_mapRefIter)
            MarkCellsBySource(this, srcProf, farState, m_mapRefIter->getSource());

        for (m_activeNonPlayersIter = m_activeNonPlayers.begin(); m_activeNonPlayersIter != m_activeNonPlayers.end(); ++m_activeNonPlayersIter)
            MarkCellsBySource(this, srcProf, farState, *m_activeNonPlayersIter);

        if (srcProf)
            srcProf->Tally();
    }
    CheckCombatReach(this);

    const int nthreads = m_cellThreads->size();
    std::vector<uint32> busyUs;
    std::vector<CellKindTimes> kindTimes;
    if (bandProf)
        g_cellParts[GetId()].markNs += NsSince(partLast);
    // Shared bands: a slot takes the step's next band when it is done with one. One answer for the whole pass: fixed and
    // shared slots in one step would visit cells twice.
    std::atomic<uint32> bandCounter{0};
    std::atomic<uint32>* const bandNext = g_sharedBands.load(std::memory_order_relaxed) ? &bandCounter : nullptr;
    for (int step = 0; step < 2; step++)
    {
        bandCounter.store(0, std::memory_order_relaxed); // no slot runs here; the pool's hand-over orders it
        if (!bandProf)
        {
            for (int i = 0; i < nthreads; ++i)
                m_cellThreads << [this, diff, now, i, nthreads, step, bandNext](){
                    t_cellBandNext = bandNext;
                    UpdateActiveCellsCallback(diff, now, i, nthreads+1, step);
                };
            std::future<void> job = m_cellThreads->processWorkload();
            t_cellBandNext = bandNext;
            UpdateActiveCellsCallback(diff, now, nthreads, nthreads+1, step);
            if (job.valid())
                job.wait();
            continue;
        }

        // K-3: the same work, each slot timed.
        busyUs.assign(nthreads + 1, 0);
        uint32* const busy = busyUs.data();
        kindTimes.assign(nthreads + 1, CellKindTimes());
        CellKindTimes* const kinds = kindTimes.data();
        for (int i = 0; i < nthreads; ++i)
            m_cellThreads << [this, diff, now, i, nthreads, step, busy, kinds, srcProf, bandNext](){
                auto const start = std::chrono::steady_clock::now();
                t_countCellObjects = srcProf != nullptr;
                t_cellKindOut = &kinds[i];
                t_cellBandNext = bandNext;
                UpdateActiveCellsCallback(diff, now, i, nthreads+1, step);
                busy[i] = uint32(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
                FlushCellObjects(srcProf);
            };
        std::future<void> job = m_cellThreads->processWorkload();
        auto const start = std::chrono::steady_clock::now();
        t_countCellObjects = srcProf != nullptr;
        t_cellKindOut = &kinds[nthreads];
        t_cellBandNext = bandNext;
        UpdateActiveCellsCallback(diff, now, nthreads, nthreads+1, step);
        busy[nthreads] = uint32(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
        FlushCellObjects(srcProf);
        if (job.valid())
            job.wait();

        CellParts& parts = g_cellParts[GetId()];
        CellKindTimes const* busiest = &kindTimes.front();
        uint64 slowestBandNs = 0;
        for (CellKindTimes const& slot : kindTimes)
        {
            slowestBandNs = std::max(slowestBandNs, slot.slowestBandNs);
            parts.allSlots.Add(slot);
            if (slot.Total() > busiest->Total())
                busiest = &slot;
        }
        parts.busiest.Add(*busiest);
        parts.slowestBandNs += slowestBandNs;
        parts.bandsNs += NsSince(partLast);

        if (srcProf)
        {
            ++g_cellBandBusy[GetId()].skipped; // K-4: counting adds to a sampled pass's slot times; K-3 leaves it out
            continue;
        }

        CellBandBusy& stats = g_cellBandBusy[GetId()];
        uint32 maxUs = 0;
        for (uint32 us : busyUs)
        {
            maxUs = std::max(maxUs, us);
            stats.sumUs += us;
        }
        stats.maxUs += maxUs;
        ++stats.steps;
        stats.slots = uint32(busyUs.size());
    }

    // K-6: this pass's far cells, into the minute line and the COREPROF window; the minute line (map thread).
    if (farState)
    {
        uint64 const farCells = farState->farCount.exchange(0, std::memory_order_relaxed);
        uint64 const turn = farState->turn.exchange(0, std::memory_order_relaxed);
        uint64 const forced = farState->forced.exchange(0, std::memory_order_relaxed);
        farState->minClamped += farState->clamped.exchange(0, std::memory_order_relaxed);
        uint64 const combatCells = farState->combatCount.exchange(0, std::memory_order_relaxed);
        uint64 const combatTurn = farState->combatTurn.exchange(0, std::memory_order_relaxed);
        uint64 const combatForced = farState->combatForced.exchange(0, std::memory_order_relaxed);
        uint64 const combatPaced = farState->combatPaced.exchange(0, std::memory_order_relaxed);
        farState->minCombat += combatCells;
        farState->minCombatTurn += combatTurn;
        farState->minCombatForced += combatForced;
        farState->minCombatPaced += combatPaced;
        farState->winCombat += combatCells;
        farState->winCombatTurn += combatTurn;
        farState->winCombatForced += combatForced;
        farState->winCombatPaced += combatPaced;
        ++farState->minPasses;
        farState->minMarked += marked_cells.count();
        farState->minFar += farCells;
        farState->minTurn += turn;
        farState->minForced += forced;
        ++farState->winPasses;
        farState->winFar += farCells;
        farState->winTurn += turn;
        farState->winForced += forced;
        if (!farState->started)
        {
            farState->started = true;
            farState->lastLineMs = now;
        }
        else if (WorldTimer::getMSTimeDiff(farState->lastLineMs, now) >= 60000)
        {
            double const p = double(farState->minPasses);
            sLog.outString("K-6 far cells map %u (%.0f s, every %u): per pass marked %.0f, far %.0f, far updated %.0f on their turn + %.0f forced (combat or player-controlled) | %llu passes, %llu cell updates clamped at %u ms | K-8 combat cells (every %u): per pass %.0f, updated %.0f on their turn + %.0f forced (a fight not only bots'), + %.0f far cells paced at M (a bot's fight)",
                GetId(), WorldTimer::getMSTimeDiff(farState->lastLineMs, now) / 1000.0, farState->every, farState->minMarked / p,
                farState->minFar / p, farState->minTurn / p, farState->minForced / p, (unsigned long long)farState->minPasses,
                (unsigned long long)farState->minClamped, kFarMaxAccumMs, farState->combatEvery, farState->minCombat / p,
                farState->minCombatTurn / p, farState->minCombatForced / p, farState->minCombatPaced / p);
            farState->minPasses = farState->minMarked = farState->minFar = farState->minTurn = farState->minForced = 0;
            farState->minClamped = 0;
            farState->minCombat = farState->minCombatTurn = farState->minCombatForced = farState->minCombatPaced = 0;
            farState->lastLineMs = now;
        }
    }

    // P8: the pool changes the cell threads queued, now that no band runs.
    RunDeferredPoolOps();
    if (bandProf)
    {
        g_cellParts[GetId()].afterNs += NsSince(partLast);
        ++g_cellParts[GetId()].passes;
    }
}

inline void Map::UpdateActiveCellsSynch(uint32 now, uint32 diff)
{
    resetMarkedCells();
    PrepareCombatReach(this, m_mapRefManager); // K-5: the reach rule; the hostile check runs on the async path only
    // the player iterator is stored in the map object
    // to make sure calls to Map::Remove don't invalidate it
    for (m_mapRefIter = m_mapRefManager.begin(); m_mapRefIter != m_mapRefManager.end(); ++m_mapRefIter)
    {
        Player* plr = m_mapRefIter->getSource();
        UpdateCellsAroundObject(now, diff, plr);
    }

    // non-player active objects
    for (m_activeNonPlayersIter = m_activeNonPlayers.begin(); m_activeNonPlayersIter != m_activeNonPlayers.end();)
    {
        // skip not in world
        WorldObject* obj = *m_activeNonPlayersIter;

        // step before processing, in this case if Map::Remove remove next object we correctly
        // step to next-next, and if we step to end() then newly added objects can wait next update.
        ++m_activeNonPlayersIter;
        UpdateCellsAroundObject(now, diff, obj);
    }
}

inline void Map::UpdateCells(uint32 map_diff)
{
    uint32 now = WorldTimer::getMSTime();
    uint32 diff = WorldTimer::getMSTimeDiff(_lastCellsUpdate, now);
    if (diff < sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_UPDATE_CELLS_DIFF))
        return;
    _lastCellsUpdate = now;
    if (IsContinent())
        RefreshCellSwitches(now);

    /// update active cells around players and active objects
    if (IsContinent() && m_cellThreads->status() == ThreadPool::Status::READY)
        UpdateActiveCellsAsynch(now, diff);
    else if (GetId() < 2 && CoreProfileIntervalMs() != 0)
    {
        auto partLast = std::chrono::steady_clock::now();
        UpdateActiveCellsSynch(now, diff);
        g_cellParts[GetId()].synchNs += NsSince(partLast);
        ++g_cellParts[GetId()].synchPasses;
    }
    else
        UpdateActiveCellsSynch(now, diff);

    bool const motionProf = GetId() < 2 && CoreProfileIntervalMs() != 0 && !unitsMvtUpdate.empty();
    std::chrono::steady_clock::time_point motionLast;
    if (motionProf)
    {
        motionLast = std::chrono::steady_clock::now();
        g_cellParts[GetId()].motionUnits += unitsMvtUpdate.size();
    }
    if (IsContinent() && m_motionThreads->status() == ThreadPool::Status::READY && !unitsMvtUpdate.empty())
    {
        for (auto it = unitsMvtUpdate.begin(); it != unitsMvtUpdate.end(); it++)
            m_motionThreads << [it,diff](){
                 if ((*it)->IsInWorld())
                    (*it)->GetMotionMaster()->UpdateMotionAsync(diff);
            };
        m_motionThreads->processWorkload().wait();
    }
    unitsMvtUpdate.clear();
    if (motionProf)
        g_cellParts[GetId()].motionNs += NsSince(motionLast);
}


void Map::ProcessSessionPackets(PacketProcessing type)
{
    switch (type)
    {
    case PACKET_PROCESS_MOVEMENT:
        MovementPerfTimer.Begin();
        break;
	case PACKET_PROCESS_SPELLS:
        SpellPerfTimer.Begin();
		break;
    }

    /// update worldsessions for existing players
    for (m_mapRefIter = m_mapRefManager.begin(); m_mapRefIter != m_mapRefManager.end(); ++m_mapRefIter)
    {
        Player* plr = m_mapRefIter->getSource();
        if (plr && plr->IsInWorld())
        {
            WorldSession* pSession = plr->GetSession();
            MapSessionFilter updater(pSession);
            updater.SetProcessType(type);
            pSession->ProcessPackets(updater);
        }
    }

	switch (type)
	{
	case PACKET_PROCESS_MOVEMENT:
		MovementPerfTimer.End();
		break;
	case PACKET_PROCESS_SPELLS:
		SpellPerfTimer.End();
		break;
	}
}

void Map::UpdateSessionsMovementAndSpellsIfNeeded()
{
    uint32 now = WorldTimer::getMSTime();
    uint32 diff = WorldTimer::getMSTimeDiff(m_lastMvtSpellsUpdate, now);

    if (diff < sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_UPDATE_PACKETS_DIFF))
        return;

    ProcessSessionPackets(PACKET_PROCESS_MOVEMENT);
    ProcessSessionPackets(PACKET_PROCESS_SPELLS);
    m_lastMvtSpellsUpdate = WorldTimer::getMSTime();
}

void Map::UpdatePlayers()
{
    uint32 now = WorldTimer::getMSTime();
    uint32 diff = WorldTimer::getMSTimeDiff(_lastPlayersUpdate, now);

    if (diff < sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_UPDATE_PLAYERS_DIFF))
        return;

    ++_inactivePlayersSkippedUpdates;
    bool updateInactivePlayers = _inactivePlayersSkippedUpdates > sWorld.getConfig(CONFIG_UINT32_INACTIVE_PLAYERS_SKIP_UPDATES);
    if (!IsContinent())
        updateInactivePlayers = true;
    for (m_mapRefIter = m_mapRefManager.begin(); m_mapRefIter != m_mapRefManager.end(); ++m_mapRefIter)
    {
        Player* plr = m_mapRefIter->getSource();
        if (!plr || !plr->IsInWorld())
            continue;
        if (!updateInactivePlayers && (!plr->IsInCombat() && !plr->GetSession()->HasRecentPacket(PACKET_PROCESS_SPELLS) && !plr->HasScheduledEvent()))
        {
            plr->AddSkippedUpdateTime(diff);
            continue;
        }
        WorldObject::UpdateHelper helper(plr);
        helper.UpdateRealTime(now, diff + plr->GetSkippedUpdateTime());
        plr->ResetSkippedUpdateTime();
    }
    if (updateInactivePlayers)
        _inactivePlayersSkippedUpdates = 0;
    _lastPlayersUpdate = now;
}

void Map::DoUpdate(uint32 maxDiff)
{
    uint32 const now = WorldTimer::getMSTime();
    uint32 diff = WorldTimer::getMSTimeDiff(_lastMapUpdate, now);
    if (diff > maxDiff)
        diff = maxDiff;
    _lastMapUpdate = now;
    if (HavePlayers())
        _lastPlayerLeftTime = now;
    Update(diff);

    // track slowest map for performance statistics
    uint32 diff2 = WorldTimer::getMSTimeDiffToNow(now);
    if (diff2 > PerfStats::g_slowestMapUpdateTime)
    {
        PerfStats::g_slowestMapId = GetId();
        PerfStats::g_slowestMapUpdateTime = diff2;
    }
}

// ---------------------------------------------------------------------------
// diag/core-tick-profile: TEMPORARY diagnostics, not for merging.
//
// With Diag.CoreProfile.IntervalSec > 0 in mangosd.conf each continent adds up
// how long every step of Map::Update took and writes one "COREPROF map" line
// to perf.log per interval: the average per update in ms. "wait" is the time
// a continent that finished early spends waiting for the other one (it keeps
// updating its players meanwhile), so "work" is the total without it.
// World::Update writes the matching "COREPROF world" line.
// Object.cpp (Visibility.HeadlessClientData): values blocks skipped for headless viewers and built for the others
// (WorldObjectChangeAccumulator), create and destroy blocks skipped (Player::UpdateVisibilityOf); all maps. Map 0's
// COREPROF window prints and clears them.
//
// Four more lines per interval split two sections and the player saves (all TEMPORARY, coordinator 2026-12-24):
// "COREPROF cells parts map": the wall part adds up to the map line's `cells`: mark + busiest slot (its creatures, pets,
//   game objects, dynamic objects and scan) + pool (starting the band threads and waiting beyond the busiest slot) +
//   after + motion + synch. The thread part is the sum over all band slots, so it is more than the wall. Players and bots
//   are not updated in `cells` at all (ObjectUpdater skips them): their time is `players` and `players2`. pets = hunter
//   and warlock pets and other Pet objects; totems and other summons count as creatures. With MTCells off everything is
//   `synch` and the kinds read 0. `pool` is what is left of the wait, so the sum alone can't show a badly timed kind:
//   for that, compare busiest slot with `bands max=` on the "COREPROF cells map" line, which is timed separately.
// "COREPROF cells walk map": the settings of the cell pass as they are when the line is written (leave out a window with a
//   "run switch" line in it; skipEmpty is 0 when it can't work here); per step the longest single band, summed like busiest
//   slot and mean slot, so the three compare. `scan` of the parts line in two: busy check = looking into a far cell for a
//   reason to update it now; walk = all the rest (finding the marked cells, visiting those with nothing to update, the
//   clock reads, the K-4 count). Walks wandering creatures started (a number, no time). Patrol members: see FarPatrols.
// "COREPROF reloc parts map": the wall part adds up to the map line's `reloc`: prepare + busiest slot + pool + clear. The
//   thread part splits the relocated units into players, pets and creatures, each with: own view (what the unit's
//   cameras see: players, mostly), viewers (telling the players around it) and active (the map's active objects, players
//   only). All 0 when nothing moved.
// "COREPROF player saves" (map 0's window, all maps): Player::SaveToDB on the calling thread: building the statements,
//   the pet's save and queueing them, not the database workers. "0 saves" = nobody was saved in that window.
// Cost: about 17 ns per clock read (measured 2026-12-24), once per updated cell that is not empty, once per non-empty
// object list, twice per far cell looked into, three times per relocated unit and twice per save. With the interval at 0 none of it is timed.
extern std::atomic<uint64> g_objupdValuesSkipped;
extern std::atomic<uint64> g_objupdValuesBuilt;
extern std::atomic<uint64> g_visCreateSkipped;
extern std::atomic<uint64> g_visDestroySkipped;
uint32 HeadlessClientDataMode();
namespace
{
    uint32 CoreProfileIntervalMs()
    {
        static uint32 const ms = uint32(std::max(0, sConfig.GetIntDefault("Diag.CoreProfile.IntervalSec", 0))) * 1000;
        return ms;
    }

    struct MapProfile
    {
        enum { SCRIPTS, SESS, PLAYERS, CELLS, OBJUPD, RELOC, PLAYERS2, CORPSES, WAIT, GRIDS, TAIL, SECTIONS };
        uint64 us[SECTIONS] = {};
        uint64 totalUs = 0;
        uint32 maxUs = 0;
        uint32 updates = 0;
        uint32 extraPlayerUpdates = 0;
        uint64 players = 0;
        uint64 marked = 0; // K-2: cells marked by the latest cell pass, summed per update
        std::chrono::steady_clock::time_point windowStart = std::chrono::steady_clock::now();
    };

    // One per continent; a continent is updated by one thread at a time.
    MapProfile g_mapProfile[2];

    // Reloc parts: what one visibility slot spent, per kind of relocated unit and step. Each slot fills its own; the
    // map's thread reads them after the wait.
    struct RelocSlot
    {
        enum Unit : uint8 { PLAYERS, PETS, CREATURES, UNITS };
        enum Step : uint8 { OWN_VIEW, VIEWERS, ACTIVE, STEPS };
        uint64 ns[UNITS][STEPS] = {};
        uint64 count[UNITS] = {};
        uint64 ownRun = 0;     // players whose own view ran
        uint64 ownSkipped = 0; // players whose own view waits (Visibility.HeadlessOwnViewDistance)
        uint8 unit = PLAYERS;
        uint8 step = OWN_VIEW;
        std::chrono::steady_clock::time_point last;

        // The time since the last mark belongs to the running step; `next` runs from here.
        void Mark(Step next)
        {
            ns[unit][step] += NsSince(last);
            step = next;
        }

        uint64 Total() const
        {
            uint64 all = 0;
            for (auto const& steps : ns)
                for (uint64 part : steps)
                    all += part;
            return all;
        }

        void Add(RelocSlot const& other)
        {
            ownRun += other.ownRun;
            ownSkipped += other.ownSkipped;
            for (uint32 u = 0; u < UNITS; ++u)
            {
                count[u] += other.count[u];
                for (uint32 s = 0; s < STEPS; ++s)
                    ns[u][s] += other.ns[u][s];
            }
        }
    };

    // Set only while this thread works through relocated units with the profile on (Map::UpdateObjectVisibility has
    // many other callers).
    thread_local RelocSlot* t_relocSlot = nullptr;

    struct RelocParts
    {
        uint64 prepareNs = 0; // wall: listing the units, handing out the work
        uint64 busiestNs = 0; // wall: the slot that worked longest
        uint64 poolNs = 0;    // wall: waiting for the other slots beyond that
        uint64 clearNs = 0;   // wall: emptying the list
        uint32 slots = 0;     // the most slots a pass used
        RelocSlot all;        // thread time, every slot
    };
    RelocParts g_relocParts[2];

    // The other maps (dungeon, raid and battleground copies): the whole of
    // Map::Update, one "COREPROF inst" line per copy and interval. Copies are
    // updated on several threads, so the table has a lock (taken once per
    // update of such a map, and only while the profile is on).
    struct InstProfile
    {
        uint64 totalUs = 0;
        uint32 maxUs = 0;
        uint32 updates = 0;
        uint64 players = 0;
        std::chrono::steady_clock::time_point windowStart = std::chrono::steady_clock::now();
    };
    std::mutex g_instProfileLock;
    std::unordered_map<uint64, InstProfile> g_instProfile;

    struct InstProfileScope
    {
        InstProfileScope(bool on, uint32 mapId, uint32 instanceId, uint32 players)
            : m_on(on), m_mapId(mapId), m_instanceId(instanceId), m_players(players),
              m_start(std::chrono::steady_clock::now()) {}
        ~InstProfileScope()
        {
            if (!m_on)
                return;
            auto const now = std::chrono::steady_clock::now();
            uint32 const us = uint32(std::chrono::duration_cast<std::chrono::microseconds>(now - m_start).count());
            InstProfile done;
            bool report = false;
            {
                std::lock_guard<std::mutex> guard(g_instProfileLock);
                uint64 const key = (uint64(m_mapId) << 32) | m_instanceId;
                InstProfile& prof = g_instProfile[key];
                prof.totalUs += us;
                prof.maxUs = std::max(prof.maxUs, us);
                prof.players += m_players;
                ++prof.updates;
                if (uint32(std::chrono::duration_cast<std::chrono::milliseconds>(now - prof.windowStart).count()) >= CoreProfileIntervalMs())
                {
                    done = prof;
                    report = true;
                    // Erased, not reset. A copy that unloads before its window ends keeps its entry until restart (bounded, diag only).
                    g_instProfile.erase(key);
                }
            }
            if (report)
                sLog.out(LOG_PERFORMANCE, "COREPROF inst map %u instance %u: %u updates in %.1f s, %u players | avg %.3f ms, max %.1f ms, total %.1f ms",
                    m_mapId, m_instanceId, done.updates,
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - done.windowStart).count() / 1000.0,
                    uint32(done.players / done.updates), done.totalUs / (double(done.updates) * 1000.0),
                    done.maxUs / 1000.0, done.totalUs / 1000.0);
        }
        bool m_on;
        uint32 m_mapId;
        uint32 m_instanceId;
        uint32 m_players;
        std::chrono::steady_clock::time_point m_start;
    };
}

// Players that a client still has listed although they are beyond view distance, over every client on one map.
struct FarListed
{
    uint32 count = 0;
    uint32 gone = 0;       // listed, but no such player is on this map any more
    float maxDist = -1.0f; // the farthest listed player, in or out of view distance; -1: no client, or none lists a player
};

// Runs on the map's thread, once per profile window, when no other thread works on the map. A client in flight sees
// farther and passengers of one transport always see each other, so both are left out.
static FarListed CountFarListed(Map& map)
{
    FarListed result;
    Map::PlayerList const& players = map.GetPlayers();
    for (auto itr = players.begin(); itr != players.end(); ++itr)
    {
        Player* const player = itr->getSource();
        if (!player || !player->IsInWorld() || !player->GetSession() || player->GetSession()->IsHeadless() || player->IsTaxiFlying())
            continue;

        WorldObject const* const body = player->GetCamera().GetBody();
        std::vector<ObjectGuid> listed;
        {
            std::shared_lock<std::shared_mutex> lock(player->m_visibleGUIDs_lock);
            for (ObjectGuid const& guid : player->m_visibleGUIDs)
                if (guid.IsPlayer())
                    listed.push_back(guid);
        }
        for (ObjectGuid const& guid : listed)
        {
            Player const* const other = map.GetPlayer(guid);
            if (!other)
            {
                ++result.gone;
                continue;
            }
            if (other == player || (other->GetTransport() && other->GetTransport() == player->GetTransport()))
                continue;

            float const dist = body->GetDistance2d(other, SizeFactor::None);
            result.maxDist = std::max(result.maxDist, dist);
            if (dist > std::max(other->GetVisibilityDistance(), other->GetVisibilityModifier()))
                ++result.count;
        }
    }
    return result;
}

// At the moment of the line: the creatures that follow an active leader of their patrol formation, and how many of them
// are more than two cells from it. A member that no longer updates while its leader walks on shows here, but so does one
// that respawned alone and is catching up: compare with the setting off, a number above 0 alone proves nothing.
struct FarPatrols
{
    static constexpr float FAR_YARDS = 67.0f;
    uint32 members = 0;
    uint32 farMembers = 0;
    float maxDist = 0.0f;
};

// The "cells parts", "cells walk" and "reloc parts" lines of one continent's window, then clears them. usPerMs = updates x 1000, as in
// the map line, so every ms here is per map update too.
static void PrintCellAndRelocParts(Map& map, double usPerMs, double cellsMs, double relocMs, FarPatrols const& patrols)
{
    uint32 const mapId = map.GetId();
    double const n = usPerMs * 1000.0; // ns
    CellParts& c = g_cellParts[mapId];
    uint64 const busiest = c.busiest.Total();
    uint64 const pool = c.bandsNs > busiest ? c.bandsNs - busiest : 0;
    double const passes = c.passes ? double(c.passes) : 1.0;
    typedef CellKindTimes K;
    sLog.out(LOG_PERFORMANCE, "COREPROF cells parts map %u: %llu passes (+ %llu synch) | wall ms per update: mark %.2f, busiest slot %.2f (creatures %.2f, pets %.2f, game objects %.2f, dynamic %.2f, scan %.2f), pool %.2f, after %.2f, motion %.2f, synch %.2f = %.2f of cells %.2f | thread ms per update, all slots summed: creatures %.2f, pets %.2f, game objects %.2f, dynamic %.2f, scan %.2f = %.2f | updated per pass: creatures %.0f, pets %.0f, game objects %.0f, dynamic %.0f, motion %.0f; players 0 (they are in players and players2)",
        mapId, (unsigned long long)c.passes, (unsigned long long)c.synchPasses, c.markNs / n, busiest / n,
        c.busiest.ns[K::CREATURES] / n, c.busiest.ns[K::PETS] / n, c.busiest.ns[K::GAMEOBJECTS] / n,
        c.busiest.ns[K::DYNAMIC] / n, (c.busiest.ns[K::SCAN] + c.busiest.ns[K::BUSY]) / n, pool / n, c.afterNs / n, c.motionNs / n, c.synchNs / n,
        (c.markNs + busiest + pool + c.afterNs + c.motionNs + c.synchNs) / n, cellsMs,
        c.allSlots.ns[K::CREATURES] / n, c.allSlots.ns[K::PETS] / n, c.allSlots.ns[K::GAMEOBJECTS] / n,
        c.allSlots.ns[K::DYNAMIC] / n, (c.allSlots.ns[K::SCAN] + c.allSlots.ns[K::BUSY]) / n, c.allSlots.Total() / n,
        c.allSlots.count[K::CREATURES] / passes, c.allSlots.count[K::PETS] / passes,
        c.allSlots.count[K::GAMEOBJECTS] / passes, c.allSlots.count[K::DYNAMIC] / passes, double(c.motionUnits) / std::max<uint64>(c.passes + c.synchPasses, 1));
    double const slots = g_cellBandBusy[mapId].slots ? double(g_cellBandBusy[mapId].slots) : 1.0;
    sLog.out(LOG_PERFORMANCE, "COREPROF cells walk map %u: sharedBands= %d skipEmpty= %d activeReach= %d gameObjectReach= %d | wall ms per update: slowest single band %.2f, busiest slot %.2f, mean slot %.2f | scan of the busiest slot: walk %.2f, busy check %.2f | scan of all slots summed: walk %.2f, busy check %.2f | wander walks started per pass %.1f | patrol members now %u, over %.0f yd from their leader %u, farthest %.0f yd",
        mapId, g_sharedBands.load(std::memory_order_relaxed), CellWalk::RowWordsReadable() ? g_skipEmptyCells.load(std::memory_order_relaxed) : 0,
        g_activeReach.load(std::memory_order_relaxed), g_activeGoReach.load(std::memory_order_relaxed),
        c.slowestBandNs / n, busiest / n, c.allSlots.Total() / slots / n, c.busiest.ns[K::SCAN] / n, c.busiest.ns[K::BUSY] / n,
        c.allSlots.ns[K::SCAN] / n, c.allSlots.ns[K::BUSY] / n,
        double(g_wanderWalks[mapId].exchange(0, std::memory_order_relaxed)) / std::max<uint64>(c.passes + c.synchPasses, 1),
        patrols.members, FarPatrols::FAR_YARDS, patrols.farMembers, patrols.maxDist);
    c = CellParts();

    RelocParts& r = g_relocParts[mapId];
    typedef RelocSlot R;
    double const updates = usPerMs / 1000.0;
    FarListed const farListed = CountFarListed(map);
    auto const ms = [&r, n](uint32 unit, uint32 step) { return r.all.ns[unit][step] / n; };
    sLog.out(LOG_PERFORMANCE, "COREPROF reloc parts map %u: up to %u slots | wall ms per update: prepare %.2f, busiest slot %.2f, pool %.2f, clear %.2f = %.2f of reloc %.2f | thread ms per update, all slots summed: players %.2f (own view %.2f, viewers %.2f, active %.2f), pets %.2f (own view %.2f, viewers %.2f), creatures %.2f (own view %.2f, viewers %.2f) = %.2f | units per update: players %.1f, pets %.1f, creatures %.1f | own view run %llu, skipped %llu | far listed %u, max %.0f yd, gone %u",
        mapId, r.slots, r.prepareNs / n, r.busiestNs / n, r.poolNs / n, r.clearNs / n,
        (r.prepareNs + r.busiestNs + r.poolNs + r.clearNs) / n, relocMs,
        ms(R::PLAYERS, R::OWN_VIEW) + ms(R::PLAYERS, R::VIEWERS) + ms(R::PLAYERS, R::ACTIVE),
        ms(R::PLAYERS, R::OWN_VIEW), ms(R::PLAYERS, R::VIEWERS), ms(R::PLAYERS, R::ACTIVE),
        ms(R::PETS, R::OWN_VIEW) + ms(R::PETS, R::VIEWERS) + ms(R::PETS, R::ACTIVE),
        ms(R::PETS, R::OWN_VIEW), ms(R::PETS, R::VIEWERS) + ms(R::PETS, R::ACTIVE),
        ms(R::CREATURES, R::OWN_VIEW) + ms(R::CREATURES, R::VIEWERS) + ms(R::CREATURES, R::ACTIVE),
        ms(R::CREATURES, R::OWN_VIEW), ms(R::CREATURES, R::VIEWERS) + ms(R::CREATURES, R::ACTIVE),
        r.all.Total() / n, r.all.count[R::PLAYERS] / updates, r.all.count[R::PETS] / updates, r.all.count[R::CREATURES] / updates,
        (unsigned long long)r.all.ownRun, (unsigned long long)r.all.ownSkipped, farListed.count, farListed.maxDist, farListed.gone);
    r = RelocParts();
}

void Map::Update(uint32 t_diff)
{
    bool const diagProf = GetId() < 2 && IsContinent() && CoreProfileIntervalMs() != 0;
    InstProfileScope const diagInstProf(!IsContinent() && CoreProfileIntervalMs() != 0, GetId(), GetInstanceId(),
        m_mapRefManager.getSize());
    auto const diagProfStart = std::chrono::steady_clock::now();
    auto diagProfLast = diagProfStart;
    auto diagProfMark = [&](int section)
    {
        if (!diagProf)
            return;
        auto const now = std::chrono::steady_clock::now();
        g_mapProfile[GetId()].us[section] += uint64(std::chrono::duration_cast<std::chrono::microseconds>(now - diagProfLast).count());
        diagProfLast = now;
    };

    XScopeStatTimer ScopeStatTimer{ UpdateTimer };
    ScriptRegistry<AllMapScript>::ForEach([&](AllMapScript* script)
    {
        script->OnMapUpdate(this, t_diff);
    });

    diagProfMark(MapProfile::SCRIPTS);
    uint32 updateMapTime = WorldTimer::getMSTime();
    _dynamicTree.update(t_diff);

    UpdateSessionsMovementAndSpellsIfNeeded();
    /// update worldsessions for existing players
    for (m_mapRefIter = m_mapRefManager.begin(); m_mapRefIter != m_mapRefManager.end(); ++m_mapRefIter)
    {
        Player* plr = m_mapRefIter->getSource();
        if (plr && plr->IsInWorld())
        {
            WorldSession * pSession = plr->GetSession();
            MapSessionFilter updater(pSession);

            pSession->Update(updater);
        }
    }
    uint32 sessionsUpdateTime = WorldTimer::getMSTimeDiffToNow(updateMapTime);
    diagProfMark(MapProfile::SESS);

    /// update players at tick
    std::chrono::high_resolution_clock::time_point start = std::chrono::high_resolution_clock::now();
    UpdateSessionsMovementAndSpellsIfNeeded();
    UpdatePlayers();
    uint32 playersUpdateTime = WorldTimer::getMSTimeDiffToNow(updateMapTime) - sessionsUpdateTime;
    diagProfMark(MapProfile::PLAYERS);

    UpdateCells(t_diff);
    uint32 activeCellsUpdateTime = WorldTimer::getMSTimeDiffToNow(updateMapTime) - playersUpdateTime - sessionsUpdateTime;
    diagProfMark(MapProfile::CELLS);

    // Send world objects and item update field changes
    SendObjectUpdates();
    uint32 objectsUpdateTime = WorldTimer::getMSTimeDiffToNow(updateMapTime) - activeCellsUpdateTime - playersUpdateTime - sessionsUpdateTime;
    diagProfMark(MapProfile::OBJUPD);

    UpdateVisibilityForRelocations();
    uint32 visibilityUpdateTime = WorldTimer::getMSTimeDiffToNow(updateMapTime) - objectsUpdateTime - activeCellsUpdateTime - playersUpdateTime - sessionsUpdateTime;
    diagProfMark(MapProfile::RELOC);

    UpdateSessionsMovementAndSpellsIfNeeded();
    UpdatePlayers();
    uint32 playersUpdateTime2 = WorldTimer::getMSTimeDiffToNow(updateMapTime) - objectsUpdateTime - activeCellsUpdateTime - playersUpdateTime - sessionsUpdateTime - visibilityUpdateTime;

    diagProfMark(MapProfile::PLAYERS2);
    RemoveCorpses();
    RemoveOldBones(t_diff);
    diagProfMark(MapProfile::CORPSES);

    updateMapTime = WorldTimer::getMSTimeDiffToNow(updateMapTime);

    uint32 additionnalWaitTime = 0;
    uint32 additionnalUpdateCounts = 0;
    if (!Instanceable())
    {
        additionnalWaitTime = WorldTimer::getMSTime();
        sMapMgr.MarkContinentUpdateFinished();
        while (!sMapMgr.waitContinentUpdateFinishedUntil(start + std::chrono::milliseconds(sWorld.getConfig(CONFIG_UINT32_INTERVAL_MAPUPDATE))))
        {
            start = std::chrono::high_resolution_clock::now();
            UpdateSessionsMovementAndSpellsIfNeeded();
            UpdatePlayers();
            ++additionnalUpdateCounts;
        }
        additionnalWaitTime = WorldTimer::getMSTimeDiffToNow(additionnalWaitTime);
    }
    diagProfMark(MapProfile::WAIT);
    // Don't unload grids if it's battleground, since we may have manually added GOs,creatures, those doesn't load from DB at grid re-load !
    // This isn't really bother us, since as soon as we have instanced BG-s, the whole map unloads as the BG gets ended
    if (!IsBattleGround())
    {
        for (GridRefManager<NGridType>::iterator i = GridRefManager<NGridType>::begin(); i != GridRefManager<NGridType>::end();)
        {
            NGridType *grid = i->getSource();
            GridInfo *info = i->getSource()->getGridInfoRef();
            ++i;                                                // The update might delete the map and we need the next map before the iterator gets invalid
            MANGOS_ASSERT(grid->GetGridState() >= 0 && grid->GetGridState() < MAX_GRID_STATE);
            sMapMgr.UpdateGridState(grid->GetGridState(), *this, *grid, *info, grid->getX(), grid->getY(), t_diff);
        }
    }

    diagProfMark(MapProfile::GRIDS);
    ///- Process necessary scripts
    if (m_uiScriptedEventsTimer <= t_diff)
    {
        UpdateScriptedEvents();
        m_uiScriptedEventsTimer = 1000u;
    }
    else
        m_uiScriptedEventsTimer -= t_diff;

    ScriptsProcess();

#ifdef ENABLE_ELUNA
    if (Eluna* eluna = GetEluna())
    {
        eluna->UpdateEluna(t_diff);
        eluna->OnMapUpdate(this, t_diff);
    }
#endif
    if (i_data)
        i_data->Update(t_diff);

    m_weatherSystem->UpdateWeathers(t_diff);

    bool packetBroadcastSlow = sWorld.GetBroadcaster()->IsMapSlow(GetInstanceId());
    if (sWorld.getConfig(CONFIG_UINT32_PERFLOG_SLOW_MAP_UPDATE) && updateMapTime > sWorld.getConfig(CONFIG_UINT32_PERFLOG_SLOW_MAP_UPDATE))
        sLog.out(LOG_PERFORMANCE, "Update single map %3u inst %2u: %3ums "
            "[sess %3ums|players %3ums|cells %3ums|sendObjUpdates %3ums"
            "|relocations %3ums|players2 %3ums|wait%2u %3ums] %s",
            GetId(), GetInstanceId(), updateMapTime,
                 sessionsUpdateTime, playersUpdateTime, activeCellsUpdateTime, objectsUpdateTime,
                 visibilityUpdateTime, playersUpdateTime2, additionnalUpdateCounts, additionnalWaitTime,
                packetBroadcastSlow ? "SLOWBCAST" : "");
    // Continent only
    if (IsContinent())
    {
        if (sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_TICK_LOWER_GRID_ACTIVATION_DISTANCE) && updateMapTime > sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_TICK_LOWER_GRID_ACTIVATION_DISTANCE))
        {
            --m_GridActivationDistance;
            if (m_GridActivationDistance < sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_MIN_GRID_ACTIVATION_DISTANCE))
                m_GridActivationDistance = sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_MIN_GRID_ACTIVATION_DISTANCE);
        }
        else if (sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_TICK_INCREASE_GRID_ACTIVATION_DISTANCE) && updateMapTime < sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_TICK_INCREASE_GRID_ACTIVATION_DISTANCE))
        {
            ++m_GridActivationDistance;
            if (m_GridActivationDistance > World::GetMaxVisibleDistanceOnContinents())
                m_GridActivationDistance = World::GetMaxVisibleDistanceOnContinents();
        }
        if (packetBroadcastSlow ||
            (sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_TICK_LOWER_VISIBILITY_DISTANCE) &&
            updateMapTime > sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_TICK_LOWER_VISIBILITY_DISTANCE)))
        {
            --m_VisibleDistance;
            if (m_VisibleDistance < sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_MIN_VISIBILITY_DISTANCE))
                m_VisibleDistance = sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_MIN_VISIBILITY_DISTANCE);
        }
        else if (sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_TICK_INCREASE_VISIBILITY_DISTANCE) && updateMapTime < sWorld.getConfig(CONFIG_UINT32_MAPUPDATE_TICK_INCREASE_VISIBILITY_DISTANCE))
        {
            ++m_VisibleDistance;
            if (m_VisibleDistance > World::GetMaxVisibleDistanceOnContinents())
                m_VisibleDistance = World::GetMaxVisibleDistanceOnContinents();
        }
    }
    if (diagProf)
    {
        diagProfMark(MapProfile::TAIL);
        MapProfile& prof = g_mapProfile[GetId()];
        uint32 const us = uint32(std::chrono::duration_cast<std::chrono::microseconds>(diagProfLast - diagProfStart).count());
        prof.totalUs += us;
        prof.maxUs = std::max(prof.maxUs, us);
        prof.extraPlayerUpdates += additionnalUpdateCounts;
        prof.players += m_mapRefManager.getSize();
        prof.marked += marked_cells.count();
        ++prof.updates;
        uint32 const windowMs = uint32(std::chrono::duration_cast<std::chrono::milliseconds>(diagProfLast - prof.windowStart).count());
        if (windowMs >= CoreProfileIntervalMs())
        {
            double const n = double(prof.updates) * 1000.0;
            sLog.out(LOG_PERFORMANCE, "COREPROF map %u: %u updates in %.1f s, %u players | avg %.2f ms, work %.2f ms, max %.1f ms | scripts %.2f | sess %.2f | players %.2f | cells %.2f | objupd %.2f | reloc %.2f | players2 %.2f | corpses %.2f | wait %.2f (%u extra player updates) | grids %.2f | tail %.2f | marked %.0f",
                GetId(), prof.updates, windowMs / 1000.0, uint32(prof.players / prof.updates),
                prof.totalUs / n, (prof.totalUs - prof.us[MapProfile::WAIT]) / n, prof.maxUs / 1000.0,
                prof.us[MapProfile::SCRIPTS] / n, prof.us[MapProfile::SESS] / n, prof.us[MapProfile::PLAYERS] / n,
                prof.us[MapProfile::CELLS] / n, prof.us[MapProfile::OBJUPD] / n, prof.us[MapProfile::RELOC] / n,
                prof.us[MapProfile::PLAYERS2] / n, prof.us[MapProfile::CORPSES] / n, prof.us[MapProfile::WAIT] / n,
                prof.extraPlayerUpdates, prof.us[MapProfile::GRIDS] / n, prof.us[MapProfile::TAIL] / n,
                double(prof.marked) / prof.updates);
            // K-3: MTCells band slots, per update (two steps): the busiest slot's ms, the mean slot's ms, and their ratio.
            CellBandBusy& band = g_cellBandBusy[GetId()];
            if (band.steps && band.slots)
            {
                double const scale = double(band.steps + band.skipped) / band.steps; // K-4: per update as before
                double const meanUs = double(band.sumUs) / band.slots * scale;
                sLog.out(LOG_PERFORMANCE, "COREPROF cells map %u: bands max= %.2f ms mean= %.2f ms per update (max/mean %.2f) n= %u slots x 2 steps, %llu steps, safe= %u cells",
                    GetId(), band.maxUs * scale / n, meanUs / n, meanUs > 0.0 ? double(band.maxUs) * scale / meanUs : 0.0, band.slots,
                    (unsigned long long)band.steps, sWorld.getConfig(CONFIG_UINT32_MTCELLS_SAFEDISTANCE) / uint32(SIZE_OF_GRID_CELL) + 1);
            }
            FarPatrols patrols;
            for (WorldObject* obj : m_activeNonPlayers)
            {
                // By leader, through its group's list: a member that joined from a script need not be active itself.
                Creature const* const leader = obj->IsCreature() && obj->IsInWorld() ? static_cast<Creature const*>(obj) : nullptr;
                CreatureGroup const* const group = leader ? leader->GetCreatureGroup() : nullptr;
                if (!group || group->GetLeaderGuid() != leader->GetObjectGuid() || !leader->IsAlive() || leader->IsInCombat())
                    continue;
                for (auto const& entry : group->GetMembers())
                {
                    Creature* const member = entry.first != leader->GetObjectGuid() ? GetCreature(entry.first) : nullptr;
                    if (!member || !member->IsAlive() || member->IsInCombat() ||
                        member->GetMotionMaster()->GetCurrentMovementGeneratorType() != PATROL_MOTION_TYPE)
                        continue;
                    float const dist = member->GetDistance2d(leader, SizeFactor::None);
                    ++patrols.members;
                    patrols.farMembers += dist > FarPatrols::FAR_YARDS ? 1 : 0;
                    patrols.maxDist = std::max(patrols.maxDist, dist);
                }
            }
            PrintCellAndRelocParts(*this, n, prof.us[MapProfile::CELLS] / n, prof.us[MapProfile::RELOC] / n, patrols);
            band = CellBandBusy();
            // K-4: per sampled pass, each kind: objects of that kind | cells it marks / cells only it marks.
            CellSourceProfile& src = g_cellSource[GetId()];
            if (src.passes)
            {
                double const p = double(src.passes);
                std::string kinds;
                char part[96];
                for (uint32 c = 0; c < CELL_SRC_COUNT; ++c)
                {
                    snprintf(part, sizeof(part), " | %s %.0f: %.0f/%.0f", kCellSourceNames[c], src.sources[c] / p, src.any[c] / p, src.alone[c] / p);
                    kinds += part;
                }
                // K-6: per pass over the whole window (every pass, not only the sampled ones); 0 while it is off.
                FarCellState& farWin = g_farCells[GetId()];
                double const fp = farWin.winPasses ? double(farWin.winPasses) : 1.0;
                // K-7: per sampled pass, the headless players' creatures by the reach they took.
                char bots[320];
                snprintf(bots, sizeof(bots), " | bot creatures (switch %u): own cell %.0f, awake %.0f, combat capped %.0f, combat full %.0f, kept full %.0f, as before %.0f | bot pets %.0f, > 40 yd from owner %.0f",
                    g_petOwnerReach.load(std::memory_order_relaxed), src.botReach[BCR_OWN_CELL] / p, src.botReach[BCR_AWAKE] / p,
                    src.botReach[BCR_COMBAT_CAPPED] / p, src.botReach[BCR_COMBAT_FULL] / p, src.botReach[BCR_KEPT_FULL] / p,
                    src.botReach[BCR_OFF] / p, src.botPets / p, src.botPetsFar / p);
                // K-8: per pass over the window, as K-6; the evades are the window's count (not per pass).
                uint64 const evLeash = g_continentEvades[GetId()][EVADE_LEASH].exchange(0, std::memory_order_relaxed);
                uint64 const evDied = g_continentEvades[GetId()][EVADE_VICTIM_DIED].exchange(0, std::memory_order_relaxed);
                uint64 const evLost = g_continentEvades[GetId()][EVADE_NO_TARGET].exchange(0, std::memory_order_relaxed);
                std::string const diedTop = TakeVictimDiedTop(GetId());
                char k8[448];
                snprintf(k8, sizeof(k8), " | farCombatCells= %.0f farCombatUpdatedThisPass= %.0f (turn %.0f, forced %.0f, paced %.0f; every %u) evades= %llu (leash %llu, noTarget %llu) victimDied= %llu (top %s)",
                    farWin.winCombat / fp, (farWin.winCombatTurn + farWin.winCombatForced + farWin.winCombatPaced) / fp,
                    farWin.winCombatTurn / fp, farWin.winCombatForced / fp, farWin.winCombatPaced / fp, farWin.combatEvery,
                    (unsigned long long)(evLeash + evLost), (unsigned long long)evLeash, (unsigned long long)evLost,
                    (unsigned long long)evDied, diedTop.c_str());
                sLog.out(LOG_PERFORMANCE, "COREPROF cell sources map %u (%llu sampled passes; per pass, kind objects: cells marked/marked by it alone): marked %.0f%s | objects in updated cells: creatures %.0f, game objects %.0f, dynamic %.0f | farCells= %.0f updatedThisPass= %.0f (turn %.0f, forced %.0f; every %u)%s%s",
                    GetId(), (unsigned long long)src.passes, src.marked / p, kinds.c_str(),
                    src.objects[0].load(std::memory_order_relaxed) / p, src.objects[1].load(std::memory_order_relaxed) / p,
                    src.objects[2].load(std::memory_order_relaxed) / p, farWin.winFar / fp,
                    (farWin.winTurn + farWin.winForced) / fp, farWin.winTurn / fp, farWin.winForced / fp, farWin.every, bots, k8);
            }
            src.Reset();
            {
                FarCellState& farWin = g_farCells[GetId()];
                farWin.winPasses = farWin.winFar = farWin.winTurn = farWin.winForced = 0;
                farWin.winCombat = farWin.winCombatTurn = farWin.winCombatForced = farWin.winCombatPaced = 0;
            }
            if (GetId() == 0)
            {
                uint64 const skipped = g_objupdValuesSkipped.exchange(0, std::memory_order_relaxed);
                uint64 const built = g_objupdValuesBuilt.exchange(0, std::memory_order_relaxed);
                uint64 const createSkipped = g_visCreateSkipped.exchange(0, std::memory_order_relaxed);
                uint64 const destroySkipped = g_visDestroySkipped.exchange(0, std::memory_order_relaxed);
                sLog.out(LOG_PERFORMANCE, "COREPROF client data for headless viewers (mode %u, all maps, %.1f s): values blocks %llu skipped, %llu built | create %llu skipped | destroy %llu skipped",
                    HeadlessClientDataMode(), windowMs / 1000.0, (unsigned long long)skipped, (unsigned long long)built,
                    (unsigned long long)createSkipped, (unsigned long long)destroySkipped);
                sLog.out(LOG_PERFORMANCE, "COREPROF cell sleep (all maps, %.1f s): %llu own-cell passes",
                    windowMs / 1000.0, (unsigned long long)g_cellSleepPasses.exchange(0, std::memory_order_relaxed));
                sLog.out(LOG_PERFORMANCE, "COREPROF path heights (all maps, %.1f s, keep %u): no floor height at %llu steps, %llu link ends",
                    windowMs / 1000.0, PathKeepHeightOffFloor() ? 1 : 0,
                    (unsigned long long)g_pathStepNoHeight.exchange(0, std::memory_order_relaxed),
                    (unsigned long long)g_pathLinkEndNoHeight.exchange(0, std::memory_order_relaxed));
                uint64 const wLoads = g_whisperLoads.exchange(0, std::memory_order_relaxed);
                uint64 const wUs = g_whisperLoadUs.exchange(0, std::memory_order_relaxed);
                sLog.out(LOG_PERFORMANCE, "COREPROF whisper targets (%.1f s): loads %llu, sum %llu us, max %llu us | headless skipped %llu",
                    windowMs / 1000.0, (unsigned long long)wLoads, (unsigned long long)wUs,
                    (unsigned long long)g_whisperLoadMaxUs.exchange(0, std::memory_order_relaxed),
                    (unsigned long long)g_whisperHeadlessSkipped.exchange(0, std::memory_order_relaxed));
                uint64 const saves = g_playerSaves.exchange(0, std::memory_order_relaxed);
                uint64 const saveUs = g_playerSaveUs.exchange(0, std::memory_order_relaxed);
                sLog.out(LOG_PERFORMANCE, "COREPROF player saves (all maps, %.1f s): %llu saves, sum %.1f ms on the calling threads, mean %.0f us, max %llu us (preparing and queueing, not the database workers)",
                    windowMs / 1000.0, (unsigned long long)saves, saveUs / 1000.0, saves ? double(saveUs) / saves : 0.0,
                    (unsigned long long)g_playerSaveMaxUs.exchange(0, std::memory_order_relaxed));
            }
            prof = MapProfile();
        }
    }

    m_updateFinished = true;
}

void Map::UpdateScriptedEvents()
{
    for (auto itr = m_mScriptedEvents.begin(); itr != m_mScriptedEvents.end();)
    {
        if (itr->second.UpdateEvent())
            m_mScriptedEvents.erase(itr++);
        else
            ++itr;
    }
}

ScriptedEvent* Map::StartScriptedEvent(uint32 id, WorldObject* source, WorldObject* target, uint32 timelimit, uint32 failureCondition, uint32 failureScript, uint32 successCondition, uint32 successScript)
{
    if (m_mScriptedEvents.find(id) != m_mScriptedEvents.end())
        return nullptr;
    
    auto itr = m_mScriptedEvents.emplace(std::piecewise_construct, std::forward_as_tuple(id), std::forward_as_tuple(id, source ? source->GetObjectGuid() : ObjectGuid(), target ? target->GetObjectGuid() : ObjectGuid(), *this, time_t(sWorld.GetGameTime() + timelimit), failureCondition, failureScript, successCondition, successScript));

    return &itr.first->second;
}

bool ScriptedEvent::UpdateEvent()
{
    if (m_bEnded)
        return true;

    if (m_tExpireTime < sWorld.GetGameTime())
    {
        EndEvent(false);
        return true;
    }

    WorldObject* pSource = GetSourceObject();
    WorldObject* pTarget = GetTargetObject();

    if (m_uiFailureCondition && sObjectMgr.IsConditionSatisfied(m_uiFailureCondition, pTarget, &m_Map, pSource, CONDITION_FROM_MAP_EVENT))
    {
        EndEvent(false);
        return true;
    }
    else if (m_uiSuccessCondition && sObjectMgr.IsConditionSatisfied(m_uiSuccessCondition, pTarget, &m_Map, pSource, CONDITION_FROM_MAP_EVENT))
    {
        EndEvent(true);
        return true;
    }

    for (const auto& target : m_vTargets)
    {
        WorldObject* pObject = m_Map.GetWorldObject(target.target);

        if (!pObject || !pObject->IsInWorld())
            continue;

        if (target.uiFailureCondition && sObjectMgr.IsConditionSatisfied(target.uiFailureCondition, pObject, &m_Map, pSource, CONDITION_FROM_MAP_EVENT))
        {
            EndEvent(false);
            return true;
        }
        else if (target.uiSuccessCondition && sObjectMgr.IsConditionSatisfied(target.uiSuccessCondition, pObject, &m_Map, pSource, CONDITION_FROM_MAP_EVENT))
        {
            EndEvent(true);
            return true;
        }
    }

    return false;
}

void ScriptedEvent::EndEvent(bool bSuccess)
{
    m_bEnded = true;

    if (bSuccess && m_uiSuccessScript)
        m_Map.ScriptsStart(sGenericScripts, m_uiSuccessScript, m_Source, m_Target);
    else if (!bSuccess && m_uiFailureScript)
        m_Map.ScriptsStart(sGenericScripts, m_uiFailureScript, m_Source, m_Target);

    for (const auto& target : m_vTargets)
    {
        WorldObject* pObject = m_Map.GetWorldObject(target.target);

        if (!pObject || !pObject->IsInWorld())
            continue;

        if (bSuccess && target.uiSuccessScript)
            m_Map.ScriptsStart(sGenericScripts, target.uiSuccessScript, target.target, m_Target);
        else if (!bSuccess && target.uiFailureScript)
            m_Map.ScriptsStart(sGenericScripts, target.uiFailureScript, target.target, m_Target);
    }
}

WorldObject* ScriptedEvent::GetSourceObject() const
{
    return m_Map.GetWorldObjectOrPlayer(m_Source);

}
WorldObject* ScriptedEvent::GetTargetObject() const
{
    return m_Map.GetWorldObjectOrPlayer(m_Target);

}

void ScriptedEvent::SendEventToMainTargets(uint32 uiData)
{
    if (Creature* pCreatureSource = ToCreature(GetSourceObject()))
        if (pCreatureSource->AI())
            pCreatureSource->AI()->OnScriptEventHappened(m_uiEventId, uiData, nullptr);

    if (Creature* pCreatureTarget = ToCreature(GetTargetObject()))
        if (pCreatureTarget->AI())
            pCreatureTarget->AI()->OnScriptEventHappened(m_uiEventId, uiData, nullptr);
}

void ScriptedEvent::SendEventToAdditionalTargets(uint32 uiData)
{
    for (const auto& target : m_vTargets)
    {
        if (Creature* pCreature = ToCreature(m_Map.GetWorldObject(target.target)))
            if (pCreature->AI())
                pCreature->AI()->OnScriptEventHappened(m_uiEventId, uiData, nullptr);
    }

}
void ScriptedEvent::SendEventToAllTargets(uint32 uiData)
{
    SendEventToMainTargets(uiData);

    SendEventToAdditionalTargets(uiData);
}

void Map::Remove(Player *player, bool remove)
{
    SetPlayerCellSleep(player->GetGUIDLow(), false); // K-2: a bot that leaves the map starts awake

#ifdef ENABLE_ELUNA
    if (Eluna* eluna = GetEluna())
        eluna->OnPlayerLeave(this, player);
#endif
    ScriptRegistry<AllMapScript>::ForEach([&](AllMapScript* script)
    {
        script->OnPlayerLeaveAll(this, player);
    });

    if (i_data)
        i_data->OnPlayerLeave(player, remove);

    m_mCreatureSummonCount.erase(player->GetGUID());
    m_mCreatureSummonLimit.erase(player->GetGUID());

    if (remove)
        player->CleanupsBeforeDelete();
    else
        player->RemoveFromWorld();

    // this may be called during Map::Update
    // after decrement+unlink, ++m_mapRefIter will continue correctly
    // when the first element of the list is being removed
    // nocheck_prev will return the padding element of the RefManager
    // instead of nullptr in the case of prev
    if (m_mapRefIter == player->GetMapRef())
        m_mapRefIter = m_mapRefIter->nocheck_prev();
    player->GetMapRef().unlink();
    CellPair p = MaNGOS::ComputeCellPair(player->GetPositionX(), player->GetPositionY());
    if (p.x_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP || p.y_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP)
    {
        // invalid coordinates
        player->ResetMap();

        if (remove)
            DeleteFromWorld(player);

        return;
    }

    Cell cell(p);

    if (!getNGrid(cell.data.Part.grid_x, cell.data.Part.grid_y))
    {
        sLog.outError("Map::Remove() i_grids was nullptr x:%d, y:%d", cell.data.Part.grid_x, cell.data.Part.grid_y);
        return;
    }

    DEBUG_FILTER_LOG(LOG_FILTER_PLAYER_MOVES, "Remove player %s from grid[%u,%u]", player->GetName(), cell.GridX(), cell.GridY());
    NGridType *grid = getNGrid(cell.GridX(), cell.GridY());
    MANGOS_ASSERT(grid != nullptr);

    RemoveFromGrid(player, grid, cell);

    if (!sWorld.IsStopped())
    {
        if (!remove)
            SendRemoveTransports(player);
        UpdateObjectVisibility(player, cell, p);
        // The line above reaches only the clients in cells within view distance.
        player->GetCamera().RecheckClientsAfterWait(*this);
    }

    player->ClearUpdateMask(true);
    RemoveRelocatedUnit(player);
    RemoveUnitFromMovementUpdate(player);
    player->m_needUpdateVisibility = false;

    for (ObjectGuidSet::const_iterator it = player->m_visibleGUIDs.begin(); it != player->m_visibleGUIDs.end(); ++it)
        if (Player* other = GetPlayer(*it))
            other->m_broadcaster->RemoveListener(player);

    player->ResetMap();
    if (remove)
        DeleteFromWorld(player);
}

template<class T>
void Map::Remove(T *obj, bool remove)
{
    CellPair p = MaNGOS::ComputeCellPair(obj->GetPositionX(), obj->GetPositionY());
    if (p.x_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP || p.y_coord >= TOTAL_NUMBER_OF_CELLS_PER_MAP)
    {
        sLog.outError("Map::Remove: Object (GUID: %u TypeId:%u) have invalid coordinates X:%f Y:%f grid cell [%u:%u]", obj->GetGUIDLow(), obj->GetTypeId(), obj->GetPositionX(), obj->GetPositionY(), p.x_coord, p.y_coord);
        return;
    }

    Cell cell(p);
    if (!loaded(GridPair(cell.data.Part.grid_x, cell.data.Part.grid_y)))
        return;

    if (obj->FindMap() == nullptr)
    {
        BASIC_LOG("[Crash]: Removing object which is already removed: %p", obj);
        return;
    }
    
    DEBUG_LOG("Remove object (GUID: %u TypeId:%u) from grid[%u,%u]", obj->GetGUIDLow(), obj->GetTypeId(), cell.data.Part.grid_x, cell.data.Part.grid_y);
    NGridType *grid = getNGrid(cell.GridX(), cell.GridY());
    MANGOS_ASSERT(grid != nullptr);

    m_mCreatureSummonCount.erase(obj->GetGUID());
    m_mCreatureSummonLimit.erase(obj->GetGUID());

    if (obj->isActiveObject())
        RemoveFromActive(obj);

    if (remove)
        obj->CleanupsBeforeDelete();
    else
        obj->RemoveFromWorld();

    if (!sWorld.IsStopped())
        UpdateObjectVisibility(obj, cell, p); // i think will be better to call this function while object still in grid, this changes nothing but logically is better(as for me)
    RemoveFromGrid(obj, grid, cell);

    if (remove)
        // if option set then object already saved at this moment
        if (!sWorld.getConfig(CONFIG_BOOL_SAVE_RESPAWN_TIME_IMMEDIATELY))
            obj->SaveRespawnTime(); // requires map not being reset

    obj->ResetMap();

    if (remove) // Note: In case resurrectable corpse and pet its removed from global lists in own destructor
        delete obj;
}

template<>
void Map::Remove(Transport* obj, bool remove)
{
    MANGOS_ASSERT(!remove && "transports should not be deleted by the map");
    MANGOS_ASSERT(_transports.find(obj) != _transports.end());

    if (obj->FindMap() != this)
        obj->SetMap(this);

    if (obj->isActiveObject())
        RemoveFromActive(obj);

    if (remove)
        obj->CleanupsBeforeDelete();
    else
        obj->RemoveFromWorld();

    obj->SendOutOfRangeUpdateToMap();
    _transports.erase(obj);

    obj->ResetMap();
    obj->RemoveMapReference(this);

    if (remove)
    {
        // if option set then object already saved at this moment
        if (!sWorld.getConfig(CONFIG_BOOL_SAVE_RESPAWN_TIME_IMMEDIATELY))
            obj->SaveRespawnTime();

        // transports are deleted only in TransportMgr::Unload
        //delete obj;
    }
}

void
Map::PlayerRelocation(Player *player, float x, float y, float z, float orientation)
{
    MANGOS_ASSERT(player);

    CellPair old_val = MaNGOS::ComputeCellPair(player->GetPositionX(), player->GetPositionY());
    CellPair new_val = MaNGOS::ComputeCellPair(x, y);

    Cell old_cell(old_val);
    Cell new_cell(new_val);
    bool same_cell = (new_cell == old_cell);

    player->Relocate(x, y, z, orientation);

    if (old_cell.DiffGrid(new_cell) || old_cell.DiffCell(new_cell))
    {
        DEBUG_FILTER_LOG(LOG_FILTER_PLAYER_MOVES, "Player %s relocation grid[%u,%u]cell[%u,%u]->grid[%u,%u]cell[%u,%u]", player->GetName(), old_cell.GridX(), old_cell.GridY(), old_cell.CellX(), old_cell.CellY(), new_cell.GridX(), new_cell.GridY(), new_cell.CellX(), new_cell.CellY());

        NGridType* oldGrid = getNGrid(old_cell.GridX(), old_cell.GridY());
        RemoveFromGrid(player, oldGrid, old_cell);
        if (!old_cell.DiffGrid(new_cell))
            AddToGrid(player, oldGrid, new_cell);
        else
            EnsureGridLoadedAtEnter(new_cell, player);

        NGridType* newGrid = getNGrid(new_cell.GridX(), new_cell.GridY());
        player->GetViewPoint().Event_GridChanged(&(*newGrid)(new_cell.CellX(), new_cell.CellY()));
    }

    player->OnRelocated();


    // Ornate Spyglass case, the player's camera is at range in front of him
    // When the player turns, keep it in front of the player
    if (!player->m_movementInfo.HasMovementFlag(MOVEFLAG_MASK_MOVING_OR_TURN))
        if (player->GetLongSight())
        {
            player->UpdateLongSight();
            player->GetCamera().UpdateVisibilityForOwner();
        }

    NGridType* newGrid = getNGrid(new_cell.GridX(), new_cell.GridY());
    if (!same_cell && newGrid->GetGridState() != GRID_STATE_ACTIVE)
    {
        ResetGridExpiry(*newGrid, 0.1f);
        newGrid->SetGridState(GRID_STATE_ACTIVE);
    }
}


void Map::DoPlayerGridRelocation(Player *player, float x, float y, float z, float orientation)
{
    MANGOS_ASSERT(player);

    CellPair old_val = MaNGOS::ComputeCellPair(player->GetPositionX(), player->GetPositionY());
    CellPair new_val = MaNGOS::ComputeCellPair(x, y);

    Cell old_cell(old_val);
    Cell new_cell(new_val);
    bool same_cell = (new_cell == old_cell);

    if (old_cell.DiffGrid(new_cell) || old_cell.DiffCell(new_cell))
    {
        DEBUG_FILTER_LOG(LOG_FILTER_PLAYER_MOVES, "Player %s relocation grid[%u,%u]cell[%u,%u]->grid[%u,%u]cell[%u,%u]", player->GetName(), old_cell.GridX(), old_cell.GridY(), old_cell.CellX(), old_cell.CellY(), new_cell.GridX(), new_cell.GridY(), new_cell.CellX(), new_cell.CellY());

        NGridType* oldGrid = getNGrid(old_cell.GridX(), old_cell.GridY());
        RemoveFromGrid(player, oldGrid, old_cell);
        if (!old_cell.DiffGrid(new_cell))
            AddToGrid(player, oldGrid, new_cell);
        else
            EnsureGridLoadedAtEnter(new_cell, player);

        NGridType* newGrid = getNGrid(new_cell.GridX(), new_cell.GridY());
        player->GetViewPoint().Event_GridChanged(&(*newGrid)(new_cell.CellX(), new_cell.CellY()));
    }

    NGridType* newGrid = getNGrid(new_cell.GridX(), new_cell.GridY());
    if (!same_cell && newGrid->GetGridState() != GRID_STATE_ACTIVE)
    {
        ResetGridExpiry(*newGrid, 0.1f);
        newGrid->SetGridState(GRID_STATE_ACTIVE);
    }
}

void Map::CreatureRelocation(Creature *creature, float x, float y, float z, float ang)
{
    MANGOS_ASSERT(CheckGridIntegrity(creature, false));

    Cell new_cell(MaNGOS::ComputeCellPair(x, y));

    // do move or do move to respawn or remove creature if previous all fail
    if (CreatureCellRelocation(creature, new_cell))
    {
        // update pos
        creature->Relocate(x, y, z, ang);
        creature->OnRelocated();
    }
    // if creature can't be move in new cell/grid (not loaded) move it to repawn cell/grid
    // creature coordinates will be updated and notifiers send
    else if (!CreatureRespawnRelocation(creature))
    {
        // ... or unload (if respawn grid also not loaded)
        DEBUG_FILTER_LOG(LOG_FILTER_CREATURE_MOVES, "Creature (GUID: %u Entry: %u ) can't be move to unloaded respawn grid.", creature->GetGUIDLow(), creature->GetEntry());
    }

    MANGOS_ASSERT(CheckGridIntegrity(creature, true));
}

bool Map::CreatureCellRelocation(Creature* c, Cell const& new_cell)
{
    Cell const& old_cell = c->GetCurrentCell();
    if (old_cell.DiffGrid(new_cell))
    {
        if ((!c->isActiveObject() || IsUnloading()) && !loaded(new_cell.gridPair()))
        {
            DEBUG_FILTER_LOG(LOG_FILTER_CREATURE_MOVES, "Creature (GUID: %u Entry: %u) attempt move from grid[%u,%u]cell[%u,%u] to unloaded grid[%u,%u]cell[%u,%u].", c->GetGUIDLow(), c->GetEntry(), old_cell.GridX(), old_cell.GridY(), old_cell.CellX(), old_cell.CellY(), new_cell.GridX(), new_cell.GridY(), new_cell.CellX(), new_cell.CellY());
            return false;
        }
        EnsureGridLoadedAtEnter(new_cell);
    }

    if (old_cell != new_cell)
    {
        DEBUG_FILTER_LOG(LOG_FILTER_CREATURE_MOVES, "Creature (GUID: %u Entry: %u) moved in grid[%u,%u] from cell[%u,%u] to cell[%u,%u].", c->GetGUIDLow(), c->GetEntry(), old_cell.GridX(), old_cell.GridY(), old_cell.CellX(), old_cell.CellY(), new_cell.CellX(), new_cell.CellY());
        NGridType* oldGrid = getNGrid(old_cell.GridX(), old_cell.GridY());
        NGridType* newGrid = getNGrid(new_cell.GridX(), new_cell.GridY());
        RemoveFromGrid(c, oldGrid, old_cell);
        AddToGrid(c, newGrid, new_cell);
        c->GetViewPoint().Event_GridChanged(&(*newGrid)(new_cell.CellX(), new_cell.CellY()));
    }
    return true;
}

bool Map::CreatureRespawnRelocation(Creature *c, bool forGridUnload)
{
    float resp_x, resp_y, resp_z, resp_o;
    c->GetRespawnCoord(resp_x, resp_y, resp_z, &resp_o);

    CellPair resp_val = MaNGOS::ComputeCellPair(resp_x, resp_y);
    Cell resp_cell(resp_val);

    // in some AI EnterEvadeMode() calls a relocation
    if (forGridUnload)
        c->AI()->EnterEvadeMode();
    c->GetMotionMaster()->Clear();

    DEBUG_FILTER_LOG(LOG_FILTER_CREATURE_MOVES, "Creature (GUID: %u Entry: %u) will moved from grid[%u,%u]cell[%u,%u] to respawn grid[%u,%u]cell[%u,%u].", c->GetGUIDLow(), c->GetEntry(), c->GetCurrentCell().GridX(), c->GetCurrentCell().GridY(), c->GetCurrentCell().CellX(), c->GetCurrentCell().CellY(), resp_cell.GridX(), resp_cell.GridY(), resp_cell.CellX(), resp_cell.CellY());

    // teleport it to respawn point (like normal respawn if player see)
    if (CreatureCellRelocation(c, resp_cell))
    {
        c->Relocate(resp_x, resp_y, resp_z, resp_o);
        c->GetMotionMaster()->Initialize();                 // prevent possible problems with default move generators
        c->OnRelocated();
        return true;
    }
    else
        return false;
}

bool Map::UnloadGrid(const uint32 &x, const uint32 &y, bool pForce)
{
    NGridType *grid = getNGrid(x, y);
    MANGOS_ASSERT(grid != nullptr);

    {
        if (!pForce && ActiveObjectsNearGrid(x, y))
            return false;

        DEBUG_LOG("Unloading grid[%u,%u] for map %u", x, y, i_id);
        ObjectGridUnloader unloader(*grid);

        // Finish remove and delete all creatures with delayed remove before moving to respawn grids
        // Must know real mob position before move
        RemoveAllObjectsInRemoveList();

        // move creatures to respawn grids if this is diff.grid or to remove list
        unloader.MoveToRespawnN();

        // Finish remove and delete all creatures with delayed remove before unload
        RemoveAllObjectsInRemoveList();

        unloader.UnloadN();

        // Unloading a grid can also add creatures to the list of objects to be
        // removed, for example guardian pets. Remove these now to avoid they
        // wouldn't actually be removed because the grid is already unloaded.
        RemoveAllObjectsInRemoveList();

        delete getNGrid(x, y);
        setNGrid(nullptr, x, y);
    }

    int gx = (MAX_NUMBER_OF_GRIDS - 1) - x;
    int gy = (MAX_NUMBER_OF_GRIDS - 1) - y;

    // unload GridMap - it is reference-countable so will be deleted safely when lockCount < 1
    // also simply set Map's pointer to corresponding GridMap object to nullptr
    if (m_bLoadedGrids[gx][gy])
    {
        m_bLoadedGrids[gx][gy] = false;
        m_TerrainData->Unload(gx, gy);
    }

    DEBUG_LOG("Unloading grid[%u,%u] for map %u finished", x, y, i_id);
    return true;
}

void Map::UnloadAll(bool pForce)
{
    volatile uint32 mapid_debug = GetId();

    m_unloading = true;
    RemoveCorpses(true);

    for (GridRefManager<NGridType>::iterator i = GridRefManager<NGridType>::begin(); i != GridRefManager<NGridType>::end();)
    {
        NGridType &grid(*i->getSource());
        ++i;
        UnloadGrid(grid.getX(), grid.getY(), pForce);       // deletes the grid and removes it from the GridRefManager
    }
    for (TransportsContainer::iterator itr = _transports.begin(); itr != _transports.end();)
    {
        Transport* transport = *itr;
        ++itr;

        Remove<Transport>(transport, false);
    }

    // Bones list should be empty at this point.
    if (!_bones.empty()) {
        sLog.outError("Non empty bones list, probably leaking. Please report.");
        _bones.clear();
    }
}

bool Map::CheckGridIntegrity(Creature* c, bool moved)
{
    Cell const& cur_cell = c->GetCurrentCell();

    CellPair xy_val = MaNGOS::ComputeCellPair(c->GetPositionX(), c->GetPositionY());
    Cell xy_cell(xy_val);
    if (xy_cell != cur_cell)
    {
        sLog.outError("Creature (GUIDLow: %u) X: %f Y: %f (%s) in grid[%u,%u]cell[%u,%u] instead grid[%u,%u]cell[%u,%u]",
                      c->GetGUIDLow(),
                      c->GetPositionX(), c->GetPositionY(), (moved ? "final" : "original"),
                      cur_cell.GridX(), cur_cell.GridY(), cur_cell.CellX(), cur_cell.CellY(),
                      xy_cell.GridX(),  xy_cell.GridY(),  xy_cell.CellX(),  xy_cell.CellY());
        return true;                                        // not crash at error, just output error in debug mode
    }

    return true;
}

const char* Map::GetMapName() const
{
    return i_mapEntry ? i_mapEntry->name : "UNNAMEDMAP\x0";
}

time_t Map::GetTime() const
{
    time_t currentTime = sWorld.GetGameTime();
    if (i_mapEntry)
        currentTime += i_mapEntry->timeOffset;
    return currentTime;
}

void Map::UpdateObjectVisibility(WorldObject* obj, Cell cell, CellPair cellpair, bool activeObjects)
{
    // Update visibility of objects in cells within draw distance
    cell.SetNoCreate();
    MaNGOS::VisibleChangesNotifier notifier(*obj);
    TypeContainerVisitor<MaNGOS::VisibleChangesNotifier, WorldTypeMapContainer > player_notifier(notifier);
    RelocSlot* const relocSlot = t_relocSlot;
    if (relocSlot)
        relocSlot->Mark(RelocSlot::VIEWERS);
    cell.Visit(cellpair, player_notifier, *this, *obj, obj->GetVisibilityDistance());
    if (relocSlot)
        relocSlot->Mark(RelocSlot::ACTIVE);

    // Update visibility of active objects within the map.
    // Important performance note: if continents are not instantiated
    // the list of active objects can be large (~360 total in the world)
    if (!activeObjects)
        return;
    if (Player *player = obj->ToPlayer())
        UpdateActiveObjectVisibility(player);
}

void Map::UpdateActiveObjectVisibility(Player *player)
{
    // Params for compressed data set - will only be compressed if packet size > 100 (multiple units)
    ObjectGuidSet guids;
    UpdateData data;
    std::set<WorldObject*> visibleNow;

    UpdateActiveObjectVisibility(player, guids, data, visibleNow);

    if (data.HasData())
        data.Send(player->GetSession());
}

// Not compressed
void Map::UpdateActiveObjectVisibility(Player* player, ObjectGuidSet& visibleGuids)
{
    for (const auto obj : m_activeNonPlayers)
    {
        if (obj->IsInWorld())
        {
            player->UpdateVisibilityOf(player->GetCamera().GetBody(), obj);
            visibleGuids.erase(obj->GetObjectGuid());
        }
    }
}

// Support for compressed data packet
void Map::UpdateActiveObjectVisibility(Player *player, ObjectGuidSet &visibleGuids, UpdateData &data, std::set<WorldObject*> &visibleNow)
{
    for (const auto obj : m_activeNonPlayers)
    {
        if (obj->IsInWorld())
        {
            // TODO: Why is this templated? Why not just base class WorldObject for the target...?
            player->UpdateVisibilityOf(player->GetCamera().GetBody(), obj, data, visibleNow);
            visibleGuids.erase(obj->GetObjectGuid());
        }
    }
}

void Map::SendInitSelf(Player * player)
{
    DETAIL_LOG("Creating player data for himself %u", player->GetGUIDLow());

    UpdateData data;

    bool hasTransport = false;

    // attach to player data current transport data
    if (Transport* transport = player->GetTransport())
    {
        hasTransport = true;
        transport->BuildCreateUpdateBlockForPlayer(&data, player);
    }

    // build data for self presence in world at own client (one time for map)
    player->BuildCreateUpdateBlockForPlayer(&data, player);

    // build other passengers at transport also (they always visible and marked as visible and will not send at visibility update at add to map
    if (Transport* transport = player->GetTransport())
        for (const auto itr : transport->GetPassengers())
            if (player != itr && player->IsInVisibleList(itr))
            {
                hasTransport = true;
                itr->BuildCreateUpdateBlockForPlayer(&data, player);
            }

    data.Send(player->GetSession(), hasTransport);
}

void Map::SendInitTransports(Player * player)
{
    // Hack to send out transports
    UpdateData transData;
    bool hasTransport = false;
    for (const auto itr : _transports)
    {
        if (itr != player->GetTransport())
        {
            hasTransport = true;
            itr->BuildCreateUpdateBlockForPlayer(&transData, player);
        }
    }
    transData.Send(player->GetSession(), hasTransport);
}

void Map::SendRemoveTransports(Player * player)
{
    // Hack to send out transports
    UpdateData transData;
    bool hasTransport = false;
    for (const auto itr : _transports)
    {
        if (itr != player->GetTransport())
        {
            hasTransport = true;
            itr->BuildOutOfRangeUpdateBlock(&transData);
        }
    }
    transData.Send(player->GetSession(), hasTransport);
}

inline void Map::setNGrid(NGridType *grid, uint32 x, uint32 y)
{
    if (x >= MAX_NUMBER_OF_GRIDS || y >= MAX_NUMBER_OF_GRIDS)
    {
        sLog.outError("map::setNGrid() Invalid grid coordinates found: %d, %d!", x, y);
        MANGOS_ASSERT(false);
    }
    i_grids[x][y] = grid;
}

void Map::AddObjectToRemoveList(WorldObject *obj)
{
    MANGOS_ASSERT(obj->GetMapId() == GetId() && obj->GetInstanceId() == GetInstanceId());

#ifdef ENABLE_ELUNA
    if (Eluna* eluna = GetEluna())
    {
        if (Creature* creature = obj->ToCreature())
            eluna->OnRemove(creature);
        else if (GameObject* gameObject = obj->ToGameObject())
            eluna->OnRemove(gameObject);
    }
#endif
    obj->CleanupsBeforeDelete();                            // remove or simplify at least cross referenced links
    std::unique_lock<std::mutex> lock(i_objectsToRemove_lock);
    i_objectsToRemove.insert(obj);
}

void Map::RemoveAllObjectsInRemoveList()
{
    if (i_objectsToRemove.empty())
        return;

    std::unique_lock<std::mutex> lock(i_objectsToRemove_lock);
    while (!i_objectsToRemove.empty())
    {
        WorldObject* obj = *i_objectsToRemove.begin();
        i_objectsToRemove.erase(i_objectsToRemove.begin());

        if (!obj)
            continue;

        switch (obj->GetTypeId())
        {
            case TYPEID_CORPSE:
            {
                if (obj->FindMap() != this)
                    sLog.outError("Try delete corpse/bones %u that not in map", obj->GetGUIDLow());
                else
                    Remove((Corpse*)obj, true);
                break;
            }
            case TYPEID_DYNAMICOBJECT:
                Remove((DynamicObject*)obj, true);
                break;
            case TYPEID_GAMEOBJECT:
            {
                GameObject* go = obj->ToGameObject();
                if (Transport* transport = go->ToTransport())
                    Remove(transport, false);
                else
                    Remove(go, false);
                break;
            }
            case TYPEID_UNIT:
                Remove((Creature*)obj, true);
                break;
            default:
                sLog.outError("Non-grid object (TypeId: %u) in grid object removing list, ignored.", obj->GetTypeId());
                break;
        }
    }
}

uint32 Map::GetPlayersCountExceptGMs() const
{
    uint32 count = 0;
    for (const auto& itr : m_mapRefManager)
        if (!itr.getSource()->IsGameMaster())
            ++count;
    return count;
}

void Map::SendToPlayers(WorldPacket const* data, Team team) const
{
    for (const auto& itr : m_mapRefManager)
    {
        if (team == TEAM_NONE || itr.getSource()->GetTeam() == team)
            itr.getSource()->GetSession()->SendPacket(data);
    }
}

bool Map::SendToPlayersInZone(WorldPacket const* data, uint32 zoneId) const
{
    bool foundPlayer = false;
    for (const auto& itr : m_mapRefManager)
    {
        if (itr.getSource()->GetZoneId() == zoneId)
        {
            itr.getSource()->GetSession()->SendPacket(data);
            foundPlayer = true;
        }
    }
    return foundPlayer;
}

void Map::SendToAllGMsNotInGroup(WorldPacket const* data, Group* pGroup) const
{
    for (const auto& itr : m_mapRefManager)
    {
        if (itr.getSource()->IsGameMaster() && itr.getSource()->GetGroup() != pGroup)
            itr.getSource()->GetSession()->SendPacket(data);
    }
}

void Map::SendDefenseMessage(int32 textId, uint32 zoneId) const
{
    for (const auto& itr : m_mapRefManager)
    {
        Player* pPlayer = itr.getSource();
        char const* text = textId > 0 ? sObjectMgr.GetBroadcastText(textId, pPlayer->GetSession()->GetSessionDbLocaleIndex(), pPlayer->GetGender()) : sObjectMgr.GetMangosString(textId, pPlayer->GetSession()->GetSessionDbLocaleIndex());

        WorldPacket data(SMSG_DEFENSE_MESSAGE);
        data << uint32(zoneId);
        data << uint32(strlen(text) + 1);
        data << text;

        pPlayer->GetSession()->SendPacket(&data);
    }
}

bool Map::ActiveObjectsNearGrid(uint32 x, uint32 y) const
{
    MANGOS_ASSERT(x < MAX_NUMBER_OF_GRIDS);
    MANGOS_ASSERT(y < MAX_NUMBER_OF_GRIDS);

    CellPair cell_min(x * MAX_NUMBER_OF_CELLS, y * MAX_NUMBER_OF_CELLS);
    CellPair cell_max(cell_min.x_coord + MAX_NUMBER_OF_CELLS, cell_min.y_coord + MAX_NUMBER_OF_CELLS);

    //we must find visible range in cells so we unload only non-visible cells...
    float viewDist = GetVisibilityDistance();
    int cell_range = (int)ceilf(viewDist / SIZE_OF_GRID_CELL) + 1;

    cell_min << cell_range;
    cell_min -= cell_range;
    cell_max >> cell_range;
    cell_max += cell_range;

    for (const auto& iter : m_mapRefManager)
    {
        Player* plr = iter.getSource();

        CellPair p = MaNGOS::ComputeCellPair(plr->GetPositionX(), plr->GetPositionY());
        if ((cell_min.x_coord <= p.x_coord && p.x_coord <= cell_max.x_coord) &&
                (cell_min.y_coord <= p.y_coord && p.y_coord <= cell_max.y_coord))
            return true;
    }

    for (const auto obj : m_activeNonPlayers)
    {
        CellPair p = MaNGOS::ComputeCellPair(obj->GetPositionX(), obj->GetPositionY());
        if ((cell_min.x_coord <= p.x_coord && p.x_coord <= cell_max.x_coord) &&
                (cell_min.y_coord <= p.y_coord && p.y_coord <= cell_max.y_coord))
            return true;
    }

    return false;
}

void Map::AddToActive(WorldObject* obj)
{
    m_activeNonPlayers.insert(obj);

    // also not allow unloading spawn grid to prevent creating creature clone at load
    if (obj->GetTypeId() == TYPEID_UNIT)
    {
        Creature* c = (Creature*)obj;

        if (!c->IsPet() && c->HasStaticDBSpawnData())
        {
            float x, y, z;
            c->GetRespawnCoord(x, y, z);
            GridPair p = MaNGOS::ComputeGridPair(x, y);
            if (getNGrid(p.x_coord, p.y_coord))
                getNGrid(p.x_coord, p.y_coord)->incUnloadActiveLock();
            else
            {
                GridPair p2 = MaNGOS::ComputeGridPair(c->GetPositionX(), c->GetPositionY());
                sLog.outError("Active creature (GUID: %u Entry: %u) added to grid[%u,%u] but spawn grid[%u,%u] not loaded.",
                              c->GetGUIDLow(), c->GetEntry(), p.x_coord, p.y_coord, p2.x_coord, p2.y_coord);
            }
        }
    }
}

void Map::RemoveFromActive(WorldObject* obj)
{
    // Map::Update for active object in proccess. Only erase and dec grid active lock if the
    // obj is actually active
    ActiveNonPlayers::iterator itr = m_activeNonPlayers.find(obj);
    if (itr != m_activeNonPlayers.end())
    {
        if (m_activeNonPlayersIter != m_activeNonPlayers.end() && itr == m_activeNonPlayersIter)
            ++m_activeNonPlayersIter;

        m_activeNonPlayers.erase(itr);


        // also allow unloading spawn grid
        if (obj->GetTypeId() == TYPEID_UNIT)
        {
            Creature* c = (Creature*)obj;

            if (!c->IsPet() && c->HasStaticDBSpawnData())
            {
                float x, y, z;
                c->GetRespawnCoord(x, y, z);
                GridPair p = MaNGOS::ComputeGridPair(x, y);
                if (getNGrid(p.x_coord, p.y_coord))
                    getNGrid(p.x_coord, p.y_coord)->decUnloadActiveLock();
                else
                {
                    GridPair p2 = MaNGOS::ComputeGridPair(c->GetPositionX(), c->GetPositionY());
                    sLog.outError("Active creature (GUID: %u Entry: %u) removed from grid[%u,%u] but spawn grid[%u,%u] not loaded.",
                        c->GetGUIDLow(), c->GetEntry(), p.x_coord, p.y_coord, p2.x_coord, p2.y_coord);
                }
            }
        }
    }
}

void Map::CreateInstanceData(bool load)
{
    if (i_data)
        return;

#ifdef ENABLE_ELUNA
    // A Lua instance script takes the place of a C++ one.
    if (Eluna* eluna = GetEluna())
        i_data = eluna->GetInstanceData(this);

    if (!i_mapEntry->scriptId && !i_data)
        return;

    i_script_id = i_mapEntry->scriptId;

    if (!i_data)
        i_data = sScriptMgr.CreateInstanceData(this);
    if (!i_data)
        return;
#else
    if (!i_mapEntry->scriptId)
        return;

    i_script_id = i_mapEntry->scriptId;

    i_data = sScriptMgr.CreateInstanceData(this);
    if (!i_data)
        return;
#endif

    if (load)
    {
        // TODO: make a global storage for this
        QueryResult* result;

        if (Instanceable())
            result = CharacterDatabase.PQuery("SELECT data FROM instance WHERE id = '%u'", i_InstanceId);
        else
            result = CharacterDatabase.PQuery("SELECT data FROM world WHERE map = '%u'", GetId());

        if (result)
        {
            Field* fields = result->Fetch();
            const char* data = fields[0].GetString();
            if (data)
            {
                DEBUG_LOG("Loading instance data for `%s` (Map: %u Instance: %u)", sScriptMgr.GetScriptName(i_script_id), GetId(), i_InstanceId);
                i_data->Load(data);
            }
            else
                i_data->Create();

            delete result;
        }
        else
        {
            // for non-instanceable map always add data to table if not found, later code expected that for map in `word` exist always after load
            if (!Instanceable())
                CharacterDatabase.PExecute("INSERT INTO world VALUES ('%u', '')", GetId());
            i_data->Create();
        }
    }
    else
    {
        DEBUG_LOG("New instance data, \"%s\" ,initialized!", sScriptMgr.GetScriptName(i_script_id));
        i_data->Initialize();
        i_data->Create();
    }
}

void Map::SetWeather(uint32 zoneId, WeatherType type, float grade, bool permanently)
{
    Weather* wth = m_weatherSystem->FindOrCreateWeather(zoneId);
    wth->SetWeather(WeatherType(type), grade, this, permanently);
}

void Map::TeleportAllPlayersTo(TeleportLocation loc)
{
    while (HavePlayers())
    {
        if (Player* plr = m_mapRefManager.getFirst()->getSource())
        {
            // Teleport to specified location and removes the player from this map (if the map exists).
            // Todo : we can add some specific location if needed (ex: map exit location for dungeon)
            switch (loc)
            {
                case TELEPORT_LOCATION_HOMEBIND:
                {
                    ASSERT(plr->GetHomeBindMap() != GetId());
                    plr->TeleportToHomebind();
                    break;
                }
                case TELEPORT_LOCATION_BG_ENTRY_POINT:
                {
                    plr->TeleportToBGEntryPoint();
                    break;
                }
                default:
                    break;
            }
            // just in case, remove the player from the list explicitly here as well to prevent a possible infinite loop
            // note that this remove is not needed if the code works well in other places
            plr->GetMapRef().unlink();
        }
    }
}

template void Map::Add(Corpse *);
template void Map::Add(Creature *);
template void Map::Add(GameObject *);
template void Map::Add(DynamicObject *);

template void Map::Remove(Corpse *, bool);
template void Map::Remove(Creature *, bool);
template void Map::Remove(GameObject *, bool);
template void Map::Remove(DynamicObject *, bool);

/* ******* World Maps ******* */

WorldPersistentState* WorldMap::GetPersistanceState() const
{
    return dynamic_cast<WorldPersistentState*>(Map::GetPersistentState());
}

/* ******* Dungeon Instance Maps ******* */

DungeonMap::DungeonMap(uint32 id, time_t expiry, uint32 InstanceId)
    : Map(id, expiry, InstanceId),
      m_resetAfterUnload(false), m_unloadWhenEmpty(false)
{
    MANGOS_ASSERT(i_mapEntry->IsDungeon());
    
    //lets initialize visibility distance for dungeons
    DungeonMap::InitVisibilityDistance();

    // the timer is started by default, and stopped when the first player joins
    // this make sure it gets unloaded if for some reason no player joins
    m_unloadTimer = std::max(sWorld.getConfig(CONFIG_UINT32_INSTANCE_UNLOAD_DELAY), (uint32)MIN_UNLOAD_DELAY);
}

DungeonMap::~DungeonMap()
{
}

void DungeonMap::InitVisibilityDistance()
{
    //init visibility distance for instances
    m_VisibleDistance = World::GetMaxVisibleDistanceInInstances();
    m_GridActivationDistance = World::GetMaxVisibleDistanceInInstances();
}

/*
    Do map specific checks to see if the player can enter
*/
bool DungeonMap::CanEnter(Player *player)
{
    if (player->GetMapRef().getTarget() == this)
    {
        sLog.outError("InstanceMap::CanEnter - player %s(%u) already in map %d,%d!", player->GetName(), player->GetGUIDLow(), GetId(), GetInstanceId());
        MANGOS_ASSERT(false);
        return false;
    }

    // cannot enter if the instance is full (player cap), GMs don't count
    uint32 maxPlayers = GetMaxPlayers();
    if (!player->IsGameMaster() && GetPlayersCountExceptGMs() >= maxPlayers)
    {
        DETAIL_LOG("MAP: Instance '%u' of map '%s' cannot have more than '%u' players. Player '%s' rejected", GetInstanceId(), GetMapName(), maxPlayers, player->GetName());
        player->SendTransferAborted(TRANSFER_ABORT_MAX_PLAYERS);
        return false;
    }

    if (m_resetAfterUnload)
    {
        sLog.outInfo("[DungeonReset] %s attempted to enter map %u, instance %u during reset", player->GetName(), i_InstanceId);
        player->SendTransferAborted(TRANSFER_ABORT_NOT_FOUND);
        return false;
    }

    // World of Warcraft Client Patch 1.11.0 (2006-06-20)
    // - Instituted an anti-exploit measure on certain encounters (almost 
    //   entirely raid bosses).These encounters will prevent people from
    //   zoning into the instance while that encounter is engaged.If you
    //   attempt to zone into the instance while that encounter is engaged,
    //   you will be resurrected at the outside entrance.We will be making
    //   adjustments to the entrances to Molten Core and Blackwing Lair to
    //   accommodate this change.Combat resurrections, soulstones,
    //   reincarnate, etc.will still work fine.This is primarily to combat
    //   graveyard rushing in instances.
    Group *pGroup = player->GetGroup();
    if (IsRaid() && GetInstanceData() && GetInstanceData()->IsEncounterInProgress() && 
        pGroup && pGroup->InCombatToInstance(GetInstanceId()) && player->IsAlive() && !player->IsGameMaster())
    {
        player->SendTransferAborted(TRANSFER_ABORT_ZONE_IN_COMBAT);
        return false;
    }

    return Map::CanEnter(player);
}

/*
    Do map specific checks and add the player to the map if successful.
*/
bool DungeonMap::Add(Player *player)
{
    // TODO: Not sure about checking player level: already done in HandleAreaTriggerOpcode
    // GMs still can teleport player in instance.
    // Is it needed?

    if (!CanEnter(player))
        return false;

    BindPlayerOrGroupOnEnter(player);

    // for normal instances cancel the reset schedule when the
    // first player enters (no players yet)
    SetResetSchedule(false);
    player->AddInstanceEnterTime(GetInstanceId(), time(nullptr));

    DETAIL_LOG("MAP: Player '%s' is entering instance '%u' of map '%s'", player->GetName(), GetInstanceId(), GetMapName());
    // initialize unload state
    m_unloadTimer = 0;
    m_resetAfterUnload = false;
    m_unloadWhenEmpty = false;

    // this will acquire the same mutex so it cannot be in the previous block
    Map::Add(player);

    if (IsRaid())
        ChatHandler(player).SendSysMessage("There is a grace period of 10 minutes allowing you to trade raid loot to others in case its wrongly assigned.");

    return true;
}

void DungeonMap::BindPlayerOrGroupOnEnter(Player* player)
{
    // check for existing instance binds
    InstancePlayerBind* playerBind = player->GetBoundInstance(GetId());
    if (playerBind && playerBind->perm)
    {
        // cannot enter other instances if bound permanently
        if (playerBind->state != GetPersistanceState())
        {
            sLog.outError("InstanceMap::Add: player %s(%d) is permanently bound to instance %d,%d,%d,%d,%d but he is being put in instance %d,%d,%d,%d,%d",
                player->GetName(), player->GetGUIDLow(), playerBind->state->GetMapId(),
                playerBind->state->GetInstanceId(),
                playerBind->state->GetPlayerCount(), playerBind->state->GetGroupCount(),
                playerBind->state->CanReset(),
                GetPersistanceState()->GetMapId(), GetPersistanceState()->GetInstanceId(),
                GetPersistanceState()->GetPlayerCount(),
                GetPersistanceState()->GetGroupCount(), GetPersistanceState()->CanReset());
            MANGOS_ASSERT(false);
        }
    }
    else
    {
        Group* pGroup = player->GetGroup();
        if (pGroup)
        {
            // solo saves should be reset when entering a group
            InstanceGroupBind* groupBind = pGroup->GetBoundInstance(GetId());
            if (playerBind)
            {
                sLog.outError("InstanceMap::Add: %s is being put in instance %d,%d,%d,%d,%d but he is in group (Id: %d) and is bound to instance %d,%d,%d,%d,%d!",
                    player->GetObjectGuid().GetString().c_str(), playerBind->state->GetMapId(), playerBind->state->GetInstanceId(),
                    playerBind->state->GetPlayerCount(), playerBind->state->GetGroupCount(),
                    playerBind->state->CanReset(), pGroup->GetId(),
                    playerBind->state->GetMapId(), playerBind->state->GetInstanceId(),
                    playerBind->state->GetPlayerCount(), playerBind->state->GetGroupCount(), playerBind->state->CanReset());

                if (groupBind)
                    sLog.outError("InstanceMap::Add: the group (Id: %d) is bound to instance %d,%d,%d,%d,%d",
                        pGroup->GetId(),
                        groupBind->state->GetMapId(), groupBind->state->GetInstanceId(),
                        groupBind->state->GetPlayerCount(), groupBind->state->GetGroupCount(), groupBind->state->CanReset());

                // no reason crash if we can fix state
                player->UnbindInstance(GetId());
            }

            // bind to the group or keep using the group save
            if (!groupBind)
                pGroup->BindToInstance(GetPersistanceState(), false);
            else
            {
                // cannot jump to a different instance without resetting it
                if (groupBind->state != GetPersistentState())
                {
                    sLog.outError("InstanceMap::Add: %s is being put in instance %d,%d but he is in group (Id: %d) which is bound to instance %d,%d!",
                        player->GetObjectGuid().GetString().c_str(), GetPersistentState()->GetMapId(),
                        GetPersistentState()->GetInstanceId(),
                        pGroup->GetId(), groupBind->state->GetMapId(),
                        groupBind->state->GetInstanceId());

                    sLog.outError("MapSave players: %d, group count: %d",
                        GetPersistanceState()->GetPlayerCount(), GetPersistanceState()->GetGroupCount());

                    if (groupBind->state)
                        sLog.outError("GroupBind save players: %d, group count: %d", groupBind->state->GetPlayerCount(), groupBind->state->GetGroupCount());
                    else
                        sLog.outError("GroupBind save nullptr");
                    MANGOS_ASSERT(false);
                }
                // if the group/leader is permanently bound to the instance
                // players also become permanently bound when they enter
                if (groupBind->perm)
                {
                    WorldPacket data(SMSG_INSTANCE_SAVE_CREATED, 4);
                    data << uint32(0);
                    player->GetSession()->SendPacket(&data);
                    player->BindToInstance(GetPersistanceState(), true);
                }
            }
        }
        else
        {
            // set up a solo bind or continue using it
            if (!playerBind)
                player->BindToInstance(GetPersistanceState(), false);
            else
                // cannot jump to a different instance without resetting it
                MANGOS_ASSERT(playerBind->state == GetPersistentState());
        }
    }
}

void DungeonMap::Update(uint32 t_diff)
{
    Map::Update(t_diff);
}

void DungeonMap::Remove(Player *player, bool remove)
{
    DETAIL_LOG("MAP: Removing player '%s' from instance '%u' of map '%s' before relocating to other map", player->GetName(), GetInstanceId(), GetMapName());

    //if last player set unload timer
    if (!m_unloadTimer && m_mapRefManager.getSize() == 1)
        m_unloadTimer = m_unloadWhenEmpty ? MIN_UNLOAD_DELAY : std::max(sWorld.getConfig(CONFIG_UINT32_INSTANCE_UNLOAD_DELAY), (uint32)MIN_UNLOAD_DELAY);

    Map::Remove(player, remove);

    // for normal instances schedule the reset after all players have left
    SetResetSchedule(true);
}

/*
    Returns true if there are no players in the instance
*/
bool DungeonMap::Reset(InstanceResetMethod method)
{
    // note: since the map may not be loaded when the instance needs to be reset
    // the instance must be deleted from the DB by InstanceSaveManager

    if (HavePlayers())
    {
        if (method == INSTANCE_RESET_ALL)
        {
            // notify the players to leave the instance so it can be reset
            for (const auto& itr : m_mapRefManager)
                itr.getSource()->SendResetFailedNotify();
        }
        else
        {
            if (method == INSTANCE_RESET_GLOBAL || IsRaid())
            {
                // set the homebind timer for players inside (1 minute)
                for (const auto& itr : m_mapRefManager)
                    itr.getSource()->m_InstanceValid = false;
            }

            // the unload timer is not started
            // instead the map will unload immediately after the players have left
            m_unloadWhenEmpty = true;
            m_resetAfterUnload = true;
        }
    }
    else
    {
        // unloaded at next update
        m_unloadTimer = MIN_UNLOAD_DELAY;
        m_resetAfterUnload = true;
    }

    return m_mapRefManager.isEmpty();
}

void DungeonMap::PermBindAllPlayers(Player *player)
{
    Group *group = player->GetGroup();
    // group members outside the instance group don't get bound
    for (const auto& itr : m_mapRefManager)
    {
        Player* plr = itr.getSource();

        if (m_resetAfterUnload)
        {
            sLog.outError("Attempt to permanently save player %u to raid (map %u, instance %u) scheduled for reset on unload and already deleted from DB!", plr->GetGUIDLow(), GetId(), GetInstanceId());
            plr->TeleportToHomebind();
            continue;
        }

        // players inside an instance cannot be bound to other instances
        // some players may already be permanently bound, in this case nothing happens
        InstancePlayerBind *bind = plr->GetBoundInstance(GetId());
        if (!bind || !bind->perm)
        {
            plr->BindToInstance(GetPersistanceState(), true);
            WorldPacket data(SMSG_INSTANCE_SAVE_CREATED, 4);
            data << uint32(0);
            plr->GetSession()->SendPacket(&data);
        }

        // if the leader is not in the instance the group will not get a perm bind
        if (group && group->GetLeaderGuid() == plr->GetObjectGuid())
            group->BindToInstance(GetPersistanceState(), true);
    }
}

void DungeonMap::UnloadAll(bool pForce)
{
    TeleportAllPlayersTo(TELEPORT_LOCATION_HOMEBIND);

    if (m_resetAfterUnload)
        GetPersistanceState()->DeleteRespawnTimesAndData();

    Map::UnloadAll(pForce);
}

void DungeonMap::SendResetWarnings(uint32 timeLeft) const
{
    for (const auto& itr : m_mapRefManager)
        itr.getSource()->SendInstanceResetWarning(GetId(), timeLeft);
}

void DungeonMap::SetResetSchedule(bool on)
{
    // only for normal instances
    // the reset time is only scheduled when there are no players inside
    // it is assumed that the reset time will rarely (if ever) change while the reset is scheduled
    ASSERT(GetPersistanceState()->GetInstanceId() == GetInstanceId());
    ASSERT(GetPersistanceState()->GetMapId() == GetId());
    if (!HavePlayers() && !IsRaid())
        sMapPersistentStateMgr.GetScheduler().ScheduleReset(on, GetPersistanceState()->GetResetTime(), DungeonResetEvent(RESET_EVENT_NORMAL_DUNGEON, GetId(), GetInstanceId()));
}

uint32 DungeonMap::GetMaxPlayers() const
{
    return i_mapEntry->maxPlayers;
}

DungeonPersistentState* DungeonMap::GetPersistanceState() const
{
    return dynamic_cast<DungeonPersistentState*>(Map::GetPersistentState());
}


/* ******* Battleground Instance Maps ******* */

BattleGroundMap::BattleGroundMap(uint32 id, time_t expiry, uint32 InstanceId)
    : Map(id, expiry, InstanceId), m_bg(nullptr)
{
    //lets initialize visibility distance for BG
    BattleGroundMap::InitVisibilityDistance();
}

BattleGroundMap::~BattleGroundMap()
{
    UnloadAll(true);
}

void BattleGroundMap::Update(uint32 diff)
{
    if (!GetBG())
        return;
    Map::Update(diff);

    GetBG()->Update(diff);
}

BattleGroundPersistentState* BattleGroundMap::GetPersistanceState() const
{
    return dynamic_cast<BattleGroundPersistentState*>(Map::GetPersistentState());
}


void BattleGroundMap::InitVisibilityDistance()
{
    //init visibility distance for BG
    m_VisibleDistance = World::GetMaxVisibleDistanceInBG();
    m_GridActivationDistance = World::GetMaxVisibleDistanceInBG();
}

bool BattleGroundMap::CanEnter(Player * player)
{
    if (player->GetMapRef().getTarget() == this)
    {
        sLog.outError("BGMap::CanEnter - player %u already in map!", player->GetGUIDLow());
        MANGOS_ASSERT(false);
        return false;
    }

    if (player->GetBattleGroundId() != GetInstanceId())
        return false;

    // player number limit is checked in bgmgr, no need to do it here

    return Map::CanEnter(player);
}

bool BattleGroundMap::Add(Player * player)
{
    if (!CanEnter(player))
        return false;

    // reset instance validity, battleground maps do not homebind
    player->m_InstanceValid = true;

    return Map::Add(player);
}

void BattleGroundMap::Remove(Player *player, bool remove)
{
    DETAIL_LOG("MAP: Removing player '%s' from bg '%u' of map '%s' before relocating to other map", player->GetName(), GetInstanceId(), GetMapName());
    Map::Remove(player, remove);
}

void BattleGroundMap::SetUnload()
{
    m_unloadTimer = MIN_UNLOAD_DELAY;
}

void BattleGroundMap::UnloadAll(bool pForce)
{
    TeleportAllPlayersTo(TELEPORT_LOCATION_BG_ENTRY_POINT);

    Map::UnloadAll(pForce);
}

/// Put scripts in the execution queue
void Map::ScriptsStart(ScriptMapMap const& scripts, uint32 id, ObjectGuid sourceGuid, ObjectGuid targetGuid)
{
    ///- Find the script map
    ScriptMapMap::const_iterator s = scripts.find(id);
    if (s == scripts.end())
        return;

    ///- Schedule script execution for all scripts in the script map
    ScriptMap const* s2 = &(s->second);
    bool immedScript = false;

    std::unique_lock<MapMutexType> lock(m_scriptSchedule_lock);
    for (ScriptMap::const_iterator iter = s2->begin(); iter != s2->end(); ++iter)
    {
        ScriptAction sa;
        sa.sourceGuid = sourceGuid;
        sa.targetGuid = targetGuid;

        sa.script = &iter->second;
        m_scriptSchedule.insert(ScriptScheduleMap::value_type(time_t(sWorld.GetGameTime() + iter->first), sa));
        if (iter->first == 0)
            immedScript = true;

        sScriptMgr.IncreaseScheduledScriptsCount();
    }
}

void Map::ScriptCommandStart(ScriptInfo const& script, uint32 delay, ObjectGuid sourceGuid, ObjectGuid targetGuid)
{
    // NOTE: script record _must_ exist until command executed

    ScriptAction sa;
    sa.sourceGuid = sourceGuid;
    sa.targetGuid = targetGuid;

    sa.script = &script;
    std::unique_lock<std::mutex> lock(m_scriptSchedule_lock);
    m_scriptSchedule.insert(ScriptScheduleMap::value_type(time_t(sWorld.GetGameTime() + delay), sa));
    sScriptMgr.IncreaseScheduledScriptsCount();
}

bool Map::ScriptCommandStartDirect(const ScriptInfo& script, WorldObject* source, WorldObject* target)
{
    if ((script.command != SCRIPT_COMMAND_DISABLED) && 
        FindScriptFinalTargets(source, target, script) && 
        (!script.condition || sObjectMgr.IsConditionSatisfied(script.condition, target, this, source, CONDITION_FROM_DBSCRIPTS)))
        return (this->*(m_ScriptCommands[script.command]))(script, source, target);

    return (script.raw.data[4] & SF_GENERAL_ABORT_ON_FAILURE) != 0;
}

bool Map::FindScriptInitialTargets(WorldObject*& source, WorldObject*& target, const ScriptAction& step)
{
    source = GetWorldObjectOrPlayer(step.sourceGuid);

    if (source && !source->IsInWorld())
        source = nullptr;

    target = GetWorldObjectOrPlayer(step.targetGuid);

    if (target && !target->IsInWorld())
        target = nullptr;

    if ((step.script->raw.data[4] & SF_GENERAL_SKIP_MISSING_TARGETS) &&
        (!source && !step.sourceGuid.IsEmpty() || !target && !step.targetGuid.IsEmpty()))
        return false;

    return true;
}

bool Map::FindScriptFinalTargets(WorldObject*& source, WorldObject*& target, const ScriptInfo& script)
{
    // Used when searching for nearby object as target.
    WorldObject* original_source = source;

    // we swap target and source if data_flags & 0x1
    if (script.raw.data[4] & SF_GENERAL_SWAP_INITIAL_TARGETS)
        std::swap(source, target);

    // If we have a buddy lets find it.
    if (script.target_type)
    {
        if (!(target = GetTargetByType(source, target, this, script.target_type, script.target_param1, script.target_param2)))
        {
            if (!(script.raw.data[4] & SF_GENERAL_SKIP_MISSING_TARGETS))
                sLog.outError("FindScriptTargets: Failed to find target for script with id %u (target_param1: %u), (target_param2: %u), (target_type: %u).", script.id, script.target_param1, script.target_param2, script.target_type);
            return false;
        }
    }

    // we swap target and source again if data_flags & 0x2
    // this way we have all possible combinations with 3 targets
    if (script.raw.data[4] & SF_GENERAL_SWAP_FINAL_TARGETS)
        std::swap(source, target);

    // we replace the target with the source if data_flags & 0x4
    if (script.raw.data[4] & SF_GENERAL_TARGET_SELF)
        target = source;

    return true;
}

void Map::TerminateScript(const ScriptAction& step)
{
    for (auto rmItr = m_scriptSchedule.begin(); rmItr != m_scriptSchedule.end();)
    {
        if (rmItr->second.IsSameScript(step.script->id, step.sourceGuid, step.targetGuid))
        {
            m_scriptSchedule.erase(rmItr++);
            sScriptMgr.DecreaseScheduledScriptCount();
        }
        else
            ++rmItr;
    }
}

/// Process queued scripts
void Map::ScriptsProcess()
{
    std::unique_lock<std::mutex> lock(m_scriptSchedule_lock);

    if (m_scriptSchedule.empty())
        return;

    ///- Process overdue queued scripts
    ScriptScheduleMap::iterator iter = m_scriptSchedule.begin();
    // ok as multimap is a *sorted* associative container
    while (!m_scriptSchedule.empty() && (iter->first <= sWorld.GetGameTime()))
    {
        ScriptAction const step = iter->second;
        lock.unlock();

        WorldObject* source = nullptr;
        WorldObject* target = nullptr;

        bool scriptResultOk = (step.script->command != SCRIPT_COMMAND_DISABLED) &&
                              FindScriptInitialTargets(source, target, step) &&
                              FindScriptFinalTargets(source, target, *step.script) &&
                              (!step.script->condition || sObjectMgr.IsConditionSatisfied(step.script->condition, target, this, source, CONDITION_FROM_DBSCRIPTS));

        if (scriptResultOk)
            scriptResultOk = (this->*(m_ScriptCommands[step.script->command]))(*step.script, source, target);

        lock.lock();

        // Command returns true if we should abort script.
        if (scriptResultOk)
            TerminateScript(step);
        else
        {
            iter = m_scriptSchedule.begin();

            if (iter->second.script == step.script)
                m_scriptSchedule.erase(iter);

            sScriptMgr.DecreaseScheduledScriptCount();
        }
        iter = m_scriptSchedule.begin();
    }
}

/**
 * Function return player that in world at CURRENT map
 *
 * Note: This is function preferred if you sure that need player only placed at specific map
 *       This is not true for some spell cast targeting and most packet handlers
 *
 * @param guid must be player guid (HIGHGUID_PLAYER)
 */
Player* Map::GetPlayer(ObjectGuid guid)
{
    Player* plr = ObjectAccessor::FindPlayer(guid);         // return only in world players
    return plr && plr->GetMap() == this ? plr : nullptr;
}

/**
 * Function return corpse that at CURRENT map
 *
 * Note: corpse can be NOT IN WORLD, so can't be used corpse->GetMap() without pre-check corpse->isInWorld()
 *
 * @param guid must be corpse guid (HIGHGUID_CORPSE)
 */
Corpse* Map::GetCorpse(ObjectGuid guid)
{
    Corpse * ret = ObjectAccessor::GetCorpseInMap(guid, GetId());
    return ret && ret->GetInstanceId() == GetInstanceId() ? ret : nullptr;
}

/**
 * Function return non-player unit object that in world at CURRENT map, so creature, or pet
 *
 * @param guid must be non-player unit guid (HIGHGUID_PET HIGHGUID_UNIT)
 */
Creature* Map::GetAnyTypeCreature(ObjectGuid guid)
{
    switch (guid.GetHigh())
    {
        case HIGHGUID_UNIT:
            return GetCreature(guid);
        case HIGHGUID_PET:
            return GetPet(guid);
        default:
            break;
    }

    return nullptr;
}

Transport* Map::GetTransport(ObjectGuid guid)
{
    if (guid.IsMOTransport())
    {
        for (auto const& pTransport : _transports)
            if (pTransport->GetObjectGuid() == guid)
                return pTransport;
    }

    GameObject* go = GetGameObject(guid);
    return go ? go->ToTransport() : nullptr;
}

/**
 * Function return unit in world at CURRENT map
 *
 * Note: in case player guid not always expected need player at current map only.
 *       For example in spell casting can be expected any in world player targeting in some cases
 *
 * @param guid must be unit guid (HIGHGUID_PLAYER HIGHGUID_PET HIGHGUID_UNIT)
 */
Unit* Map::GetUnit(ObjectGuid guid)
{
    if (guid.IsPlayer())
        return GetPlayer(guid);

    return GetAnyTypeCreature(guid);
}

/**
 * Function returns world object in world at CURRENT map, so any except transports
 */
WorldObject* Map::GetWorldObject(ObjectGuid guid)
{
    switch (guid.GetHigh())
    {
        case HIGHGUID_PLAYER:
            return GetPlayer(guid);
        case HIGHGUID_GAMEOBJECT:
            return GetGameObject(guid);
        case HIGHGUID_UNIT:
            return GetCreature(guid);
        case HIGHGUID_PET:
            return GetPet(guid);
        case HIGHGUID_DYNAMICOBJECT:
            return GetDynamicObject(guid);
        case HIGHGUID_CORPSE:
        {
            // corpse special case, it can be not in world
            Corpse* corpse = GetCorpse(guid);
            return corpse && corpse->IsInWorld() ? corpse : nullptr;
        }
        case HIGHGUID_MO_TRANSPORT:
        case HIGHGUID_TRANSPORT:
        default:
            break;
    }

    return nullptr;
}

/**
 * Function returns world object in world at CURRENT map, or player anywhere
 */
WorldObject* Map::GetWorldObjectOrPlayer(ObjectGuid guid)
{
    if (guid)
    {
        switch (guid.GetHigh())
        {
            case HIGHGUID_UNIT:
                return GetCreature(guid);
            case HIGHGUID_PET:
                return GetPet(guid);
            case HIGHGUID_PLAYER:
                return HashMapHolder<Player>::Find(guid);
            case HIGHGUID_GAMEOBJECT:
                return GetGameObject(guid);
            case HIGHGUID_CORPSE:
                return HashMapHolder<Corpse>::Find(guid);
        }
    }

    return nullptr;
}

void Map::AddUpdateObject(Object *obj)
{
    if (_processingSendObjUpdates)
        return;
    std::unique_lock<std::mutex> lock(i_objectsToClientUpdate_lock);
    i_objectsToClientUpdate.insert(obj);
}

void Map::RemoveUpdateObject(Object *obj)
{
    ASSERT(!_processingSendObjUpdates);
    std::unique_lock<std::mutex> lock(i_objectsToClientUpdate_lock);
    i_objectsToClientUpdate.erase( obj );
}

void Map::AddRelocatedUnit(Unit *obj)
{
    if (_processingUnitsRelocation)
        return;
    std::lock_guard<std::mutex> lock(i_unitsRelocated_lock);
    i_unitsRelocated.insert(obj);
}

void Map::RemoveRelocatedUnit(Unit *obj)
{
    ASSERT(!_processingUnitsRelocation);
    std::lock_guard<std::mutex> lock(i_unitsRelocated_lock);
    i_unitsRelocated.erase(obj);
}

void Map::AddUnitToMovementUpdate(Unit *unit)
{
    std::unique_lock<std::mutex> lock(unitsMvtUpdate_lock);
    unitsMvtUpdate.insert(unit);
}

void Map::RemoveUnitFromMovementUpdate(Unit *unit)
{
    std::unique_lock<std::mutex> lock(unitsMvtUpdate_lock);
    unitsMvtUpdate.erase(unit);
}

//#define MAP_SENDOBJECTUPDATES_PROFILE

void Map::SendObjectUpdates()
{
    // VERY HEAVY LOAD in case of a lot of players at the same place
    // ~2ms / object if 500 players in the visible area around
    uint32 now = WorldTimer::getMSTime();
    uint32 objectsCount = i_objectsToClientUpdate.size();
    if (!objectsCount)
        return;
    _processingSendObjUpdates = true;

    // Compute maximum number of threads
    uint32 threads = 1;
    if (IsContinent())
        threads = m_objectThreads->size() +1;
    if (!_objUpdatesThreads)
        _objUpdatesThreads = 1;
    if (threads < _objUpdatesThreads)
        _objUpdatesThreads = threads;
    if (threads > objectsCount)
        threads = objectsCount;
    uint32 step = objectsCount / threads;

    ASSERT(step > 0);
    ASSERT(threads >= 1);

    std::vector<decltype(i_objectsToClientUpdate)::iterator> t;
    t.reserve(i_objectsToClientUpdate.size()); //t will not contain end!
    for (auto it = i_objectsToClientUpdate.begin(); it != i_objectsToClientUpdate.end(); it++)
        t.push_back(it);
    std::atomic<int> ait(0);
    uint32 timeout = sWorld.getConfig(CONFIG_UINT32_MAP_OBJECTSUPDATE_TIMEOUT);
    auto f = [&t, &ait, beginTime=now, timeout](){
        UpdateDataMapType update_players; // Player -> UpdateData
        int it = ait++;
        while (it < t.size())
        {
            (*t[it])->BuildUpdateData(update_players);
            if (WorldTimer::getMSTimeDiffToNow(beginTime) > timeout)
                break;
            it = ait++;
        }

        for (UpdateDataMapType::iterator iter = update_players.begin(); iter != update_players.end(); ++iter)
            iter->second.Send(iter->first->GetSession());
    };
    std::future<void> job;
    if (m_objectThreads)
         job = m_objectThreads->processWorkload();
    f();
    if (job.valid())
        job.wait();
    if (ait >= i_objectsToClientUpdate.size()) //ait is increased before checks, so max value is `objectsCount + threads`
        i_objectsToClientUpdate.clear();
    else
        i_objectsToClientUpdate.erase(t.front(), t[ait]);

    // If we timeout, use more threads !
    if (!i_objectsToClientUpdate.empty())
        ++_objUpdatesThreads;
    else
        --_objUpdatesThreads;

    _processingSendObjUpdates = false;
#ifdef MAP_SENDOBJECTUPDATES_PROFILE
    uint32 diff = WorldTimer::getMSTimeDiffToNow(now);
    if (diff > 50)
        sLog.outString("SendObjectUpdates in %04u ms [%u threads. %3u/%3u]", diff, threads, objectsCount - i_objectsToClientUpdate.size(), objectsCount);
#endif
}

//#define MAP_UPDATEVISIBILITY_PROFILE

void Map::UpdateVisibilityForRelocations()
{
    // VERY HEAVY LOAD in case of a lot of players at the same place
    uint32 now = WorldTimer::getMSTime();
    uint32 objectsCount = i_unitsRelocated.size();
    if (!objectsCount)
        return;
    bool const relocProf = GetId() < 2 && CoreProfileIntervalMs() != 0;
    std::chrono::steady_clock::time_point partLast;
    if (relocProf)
        partLast = std::chrono::steady_clock::now();
    _processingUnitsRelocation = true;

    // Compute number of threads to spawn
    uint32 threads = 1;
    if (IsContinent())
        threads = m_visibilityThreads->size() + 1;
    if (!_unitRelocationThreads)
        _unitRelocationThreads = 1;
    if (threads < _unitRelocationThreads)
        _unitRelocationThreads = threads;
    if (threads > objectsCount)
        threads = objectsCount;
    uint32 step = objectsCount / threads;

    ASSERT(step > 0);

    std::vector<decltype(i_unitsRelocated)::iterator> t;
    t.reserve(i_unitsRelocated.size());
    for (auto it = i_unitsRelocated.begin(); it != i_unitsRelocated.end(); it++)
        t.emplace_back(it);
    std::atomic<int> ait(0);
    uint32 timeout = sWorld.getConfig(CONFIG_UINT32_MAP_VISIBILITYUPDATE_TIMEOUT);
    std::vector<RelocSlot> relocSlots(relocProf ? threads : 0);
    std::atomic<uint32> nextSlot(0);
    auto f = [&t, &ait, &relocSlots, &nextSlot, beginTime=now, timeout](){
        RelocSlot* const slot = relocSlots.empty() ? nullptr : &relocSlots[nextSlot++];
        if (slot)
            slot->last = std::chrono::steady_clock::now();
        t_relocSlot = slot;
        int it = ait++;
        while (it < t.size())
        {
            if (slot)
            {
                Unit const* const unit = *t[it];
                slot->unit = unit->GetTypeId() == TYPEID_PLAYER ? RelocSlot::PLAYERS : unit->IsPet() ? RelocSlot::PETS : RelocSlot::CREATURES;
                ++slot->count[slot->unit];
            }
            Unit::OwnViewResult const ownView = (*t[it])->ProcessRelocationVisibilityUpdates();
            if (slot)
            {
                slot->Mark(RelocSlot::OWN_VIEW);
                if (ownView == Unit::OwnViewResult::Ran)
                    ++slot->ownRun;
                else if (ownView == Unit::OwnViewResult::Skipped)
                    ++slot->ownSkipped;
            }
            if (WorldTimer::getMSTimeDiffToNow(beginTime) > timeout)
                break;
            it = ait++;
        }
        t_relocSlot = nullptr;
    };
    for (uint32 i = 0; i < threads -1; ++i)
        m_visibilityThreads << f;

    std::future<void> job;
    if (m_visibilityThreads)
        job = m_visibilityThreads->processWorkload();
    if (relocProf)
        g_relocParts[GetId()].prepareNs += NsSince(partLast);

    f();
    if (job.valid())
        job.wait();
    if (relocProf)
    {
        RelocParts& parts = g_relocParts[GetId()];
        uint64 busiest = 0;
        for (RelocSlot const& slot : relocSlots)
        {
            parts.all.Add(slot);
            busiest = std::max(busiest, slot.Total());
        }
        uint64 const wall = NsSince(partLast);
        parts.busiestNs += busiest;
        parts.poolNs += wall > busiest ? wall - busiest : 0;
        parts.slots = std::max(parts.slots, threads);
    }
    if (ait >= i_unitsRelocated.size()) //ait is increased before checks, so max value is `objectsCount + threads`
        i_unitsRelocated.clear();
    else
        i_unitsRelocated.erase(t.front(), t[ait]);

    if (!i_unitsRelocated.empty())
        ++_unitRelocationThreads;
    else
        --_unitRelocationThreads;

    _processingUnitsRelocation = false;
    if (relocProf)
        g_relocParts[GetId()].clearNs += NsSince(partLast);

#ifdef MAP_UPDATEVISIBILITY_PROFILE
    uint32 diff = WorldTimer::getMSTimeDiffToNow(now);
    if (diff > 50)
        sLog.outString("VisibilityUpdate in %04u ms [%u threads/done %u/%u]", diff, threads, objectsCount - i_unitsRelocated.size(), objectsCount);
#endif
}

uint32 Map::GenerateLocalLowGuid(HighGuid guidhigh)
{
    // TODOLOCK
    // TODO: for map local guid counters possible force reload map instead shutdown server at guid counter overflow
    std::unique_lock<std::mutex> lock(m_guidGenerators_lock);
    uint32 guid = 0;
    switch (guidhigh)
    {
        case HIGHGUID_UNIT:
            guid = m_CreatureGuids.Generate();
            break;
        case HIGHGUID_GAMEOBJECT:
            guid = m_GameObjectGuids.Generate();
            break;
        case HIGHGUID_DYNAMICOBJECT:
            guid = m_DynObjectGuids.Generate();
            break;
        case HIGHGUID_PET:
            guid = m_PetGuids.Generate();
            break;
        default:
            MANGOS_ASSERT(0);
    }

    return guid;
}

/**
 * Helper structure for building static chat information
 *
 */
class StaticMonsterChatBuilder
{
public:
    StaticMonsterChatBuilder(CreatureInfo const* cInfo, ChatMsg msgtype, int32 textId, Language language, Unit const* target, uint32 senderLowGuid = 0)
        : i_cInfo(cInfo), i_msgtype(msgtype), i_textId(textId), i_language(language), i_target(target)
    {
        // 0 lowguid not used in core, but accepted fine in this case by client
        i_senderGuid = i_cInfo->GetObjectGuid(senderLowGuid);
    }
    void operator()(WorldPacket& data, int32 loc_idx)
    {
        char const* text = i_textId > 0 ? sObjectMgr.GetBroadcastText(i_textId, loc_idx) : sObjectMgr.GetMangosString(i_textId, loc_idx);

        char const* nameForLocale = "";
        if (loc_idx >= 0)
        {
            CreatureLocale const *cl = sObjectMgr.GetCreatureLocale(i_cInfo->entry);
            if (cl)
            {
                if (cl->Name.size() > (size_t)loc_idx && !cl->Name[loc_idx].empty())
                    nameForLocale = cl->Name[loc_idx].c_str();
            }
        }

        if (!(*nameForLocale))
            nameForLocale = i_cInfo->name.c_str();

        ChatHandler::BuildChatPacket(data, i_msgtype, text, i_language, CHAT_TAG_NONE, i_senderGuid, nameForLocale, i_target ? i_target->GetObjectGuid() : ObjectGuid(),
            i_target ? i_target->GetNameForLocaleIdx(loc_idx) : "");
    }

private:
    ObjectGuid i_senderGuid;
    CreatureInfo const* i_cInfo;
    ChatMsg i_msgtype;
    int32 i_textId;
    Language i_language;
    Unit const* i_target;
};


/**
 * Function simulates yell of creature
 *
 * @param guid must be creature guid of whom to Simulate the yell, non-creature guids not supported at this moment
 * @param textId Id of the simulated text
 * @param language language of the text
 * @param target, can be nullptr
 */
void Map::MonsterYellToMap(ObjectGuid guid, int32 textId, Language language, Unit const* target) const
{
    if (guid.IsAnyTypeCreature())
    {
        CreatureInfo const* cInfo = sObjectMgr.GetCreatureTemplate(guid.GetEntry());
        if (!cInfo)
        {
            sLog.outError("Map::MonsterYellToMap: Called for nonexistent creature entry in guid: %s", guid.GetString().c_str());
            return;
        }

        MonsterYellToMap(cInfo, textId, language, target, guid.GetCounter());
    }
    else
    {
        sLog.outError("Map::MonsterYellToMap: Called for non creature guid: %s", guid.GetString().c_str());
        return;
    }
}


/**
 * Function simulates yell of creature
 *
 * @param cinfo must be entry of Creature of whom to Simulate the yell
 * @param textId Id of the simulated text
 * @param language language of the text
 * @param target, can be nullptr
 * @param senderLowGuid provide way proper show yell for near spawned creature with known lowguid,
 *        0 accepted by client else if this not important
 */
void Map::MonsterYellToMap(CreatureInfo const* cinfo, int32 textId, Language language, Unit const* target, uint32 senderLowGuid /*= 0*/) const
{
    StaticMonsterChatBuilder say_build(cinfo, CHAT_MSG_MONSTER_YELL, textId, language, target, senderLowGuid);
    MaNGOS::LocalizedPacketDo<StaticMonsterChatBuilder> say_do(say_build);

    Map::PlayerList const& pList = GetPlayers();
    for (const auto& itr : pList)
        say_do(itr.getSource());
}

/**
* Function to play sound to all players in map
*
* @param soundId Played Sound
* @param zoneId Id of the Zone to which the sound should be restricted
*/
void Map::PlayDirectSoundToMap(uint32 soundId, uint32 zoneId /*=0*/) const
{
    WorldPacket data(SMSG_PLAY_SOUND, 4);
    data << uint32(soundId);

    Map::PlayerList const& pList = GetPlayers();
    for (const auto& itr : pList)
        if (!zoneId || itr.getSource()->GetZoneId() == zoneId)
            itr.getSource()->SendDirectMessage(&data);
}


// NOSTALRIUS: GameObjectCollision
bool Map::isInLineOfSight(float x1, float y1, float z1, float x2, float y2, float z2, bool checkDynLos) const
{
    ASSERT(MaNGOS::IsValidMapCoord(x1, y1, z1));
    ASSERT(MaNGOS::IsValidMapCoord(x2, y2, z2));

    return VMAP::VMapFactory::createOrGetVMapManager()->isInLineOfSight(GetId(), x1, y1, z1, x2, y2, z2)
    && (!checkDynLos || CheckDynamicTreeLoS(x1, y1, z1, x2, y2, z2));
}

bool Map::GetLosHitPosition(float srcX, float srcY, float srcZ, float& destX, float& destY, float& destZ, float modifyDist) const
{
    ASSERT(MaNGOS::IsValidMapCoord(srcX, srcY, srcZ));
    ASSERT(MaNGOS::IsValidMapCoord(destX, destY, destZ));

    // at first check all static objects
    float tempX, tempY, tempZ = 0.0f;
    bool result0 = VMAP::VMapFactory::createOrGetVMapManager()->getObjectHitPos(GetId(), srcX, srcY, srcZ, destX, destY, destZ, tempX, tempY, tempZ, modifyDist);
    if (result0)
    {
        DEBUG_LOG("Map::GetHitPosition vmaps corrects gained with static objects! new dest coords are X:%f Y:%f Z:%f", destX, destY, destZ);
        destX = tempX;
        destY = tempY;
        destZ = tempZ;
    }
    // at second all dynamic objects, if static check has an hit, then we can calculate only to this closer point
    Vector3 startPos = Vector3(srcX, srcY, srcZ);
    Vector3 dstPos = Vector3(destX, destY, destZ);
    Vector3 resultPos;
    bool result1 = GetDynamicObjectHitPos(startPos, dstPos, resultPos, modifyDist);
    if (result1)
    {
        DEBUG_LOG("Map::GetHitPosition vmaps corrects gained with dynamic objects! new dest coords are X:%f Y:%f Z:%f", destX, destY, destZ);
        destX = resultPos.x;
        destY = resultPos.y;
        destZ = resultPos.z;
    }

    return result0;
}

bool Map::GetWalkHitPosition(Transport* transport, float srcX, float srcY, float srcZ, float& destX, float& destY, float& destZ, uint32 moveAllowedFlags, float zSearchDist, bool locatedOnSteepSlope) const
{
    if (!MaNGOS::IsValidMapCoord(srcX, srcY, srcZ))
    {
        sLog.outError("Map::GetWalkHitPosition invalid source coordinates,"
            "x1: %f y1: %f z1: %f, x2: %f, y2: %f, z2: %f on map %d",
            srcX, srcY, srcZ, destX, destY, destZ, GetId());
        return false;
    }

    if (!MaNGOS::IsValidMapCoord(destX, destY, destZ))
    {
        sLog.outError("Map::GetWalkHitPosition invalid destination coordinates,"
            "x1: %f y1: %f z1: %f, x2: %f, y2: %f, z2: %f on map %u",
            srcX, srcY, srcZ, destX, destY, destZ, GetId());
        return false;
    }

    MMAP::MMapManager* mmap = MMAP::MMapFactory::createOrGetMMapManager();
    const dtNavMeshQuery* m_navMeshQuery = transport ? mmap->GetModelNavMeshQuery(transport->GetDisplayId()) : mmap->GetNavMeshQuery(GetId());
    if (!m_navMeshQuery)
    {
        DETAIL_LOG("WalkHitPos: No nav mesh loaded !");
        return false;
    }

    /// Find navmesh position near source
    float point[3] = {srcY, srcZ, srcX};
    // Warning : Coord order is Y,Z,X
    float closestPoint[3] = {0.0f, 0.0f, 0.0f};
    float endPosition[3] = {destY, destZ, destX};
    if (transport)
    {
        transport->CalculatePassengerOffset(point[2], point[0], point[1]);
        transport->CalculatePassengerOffset(endPosition[2], endPosition[0], endPosition[1]);
    }
    dtQueryFilter filter;
    filter.setIncludeFlags(moveAllowedFlags);

    if (!locatedOnSteepSlope)
        filter.setExcludeFlags(NAV_STEEP_SLOPES);

    dtPolyRef startRef = PathInfo::FindWalkPoly(m_navMeshQuery, point, filter, closestPoint, zSearchDist);
    if (!startRef)
    {
        DETAIL_LOG("WalkHitPos: Start poly not found");
        return false;
    }
    filter.setExcludeFlags(NAV_STEEP_SLOPES);

    /// Walk on the surface found
    dtPolyRef visited[50] = {0};
    int visitedCount = 0;
    float t = 0.0f;
    float hitNormal[3] = {0}; // Normal of wall hit. Not always defined by raycast (if no wall hit)
    dtStatus result = m_navMeshQuery->raycast(startRef, closestPoint, endPosition, &filter, &t, hitNormal, visited, &visitedCount, 50);
    if (dtStatusFailed(result) || !visitedCount)
    {
        DETAIL_LOG("WalkHitPos: Navmesh raycast failed");
        return false;
    }
    for (int i = 0; i < 3; ++i)
        endPosition[i] += hitNormal[i] * 0.5f;
    if (dtStatusFailed(m_navMeshQuery->closestPointOnPoly(visited[visitedCount - 1], endPosition, endPosition, nullptr)))
        return false;

    /// Compute complete path, and at each path step, check for dynamic LoS collision
    // Rq: This is non-sense on Transports, since we are using position offsets ...
    float pathPoints[MAX_POINT_PATH_LENGTH * VERTEX_SIZE];
    int pointCount = 0;
    result = m_navMeshQuery->findStraightPath(
        closestPoint,         // start position
        endPosition,           // end position
        visited,                 // current path
        visitedCount,       // length of current path
        pathPoints,         // [out] path corner points
        nullptr,
        nullptr,
        (int*)&pointCount,
        20,                  // maximum number of points/polygons to use
        DT_STRAIGHTPATH_ALL_CROSSINGS);
    if (dtStatusFailed(result))
        return false;
    // Add 1y height, because navmesh height is not very precise.
    Vector3 dstPos = Vector3(srcX, srcY, srcZ + 1.0f);
    for (int i = 0; i < pointCount; ++i)
    {
        Vector3 startPos = dstPos;
        dstPos = Vector3(pathPoints[i * VERTEX_SIZE + 2], pathPoints[i * VERTEX_SIZE], pathPoints[i * VERTEX_SIZE + 1]);
        dstPos.z += 1.0f;
        if (!transport && GetDynamicObjectHitPos(startPos, dstPos, dstPos, -0.1f))
            break;
    }
    if (transport)
        transport->CalculatePassengerPosition(dstPos.x, dstPos.y, dstPos.z);
    destX = dstPos.x;
    destY = dstPos.y;
    destZ = dstPos.z;
    if (!MaNGOS::IsValidMapCoord(destX, destY, destZ))
        return false;

    /// Finalize Z-position using vmaps (more accurate)
    if (transport)
        destZ += 0.5f;
    else
        destZ = GetHeight(destX, destY, destZ);
    return true;
}

// This will generate a random point to all directions in water for the provided point in radius range.
bool Map::GetSwimRandomPosition(float& x, float& y, float& z, float radius, GridMapLiquidData& liquid_status, bool randomRange/* = true*/) const
{
    float const angle = rand_norm_f() * (M_PI_F * 2.0f);
    float const range = (randomRange ? rand_norm_f() : 1.f) * radius;

    float i_x = x + range * cos(angle);
    float i_y = y + range * sin(angle);

    // get real ground of new point
    // the code consider cylinder instead of sphere for possible z
    float ground = GetHeight(i_x, i_y, z);
    if (ground > INVALID_HEIGHT) // GetHeight can fail
    {
        float min_z = z - 0.7f * radius; // 0.7 to have a bit a "flat" cylinder, TODO which value looks nicest
        if (min_z < ground)
            min_z = ground + 0.5f; // Get some space to prevent under map

        float liquidLevel = liquid_status.level - 2.0f; // just to make the generated point is in water and not on surface or a bit above

        // if not enough space to fit the creature better is to return from here
        if (min_z > liquidLevel)
            return false;

        // Mobs underwater do not move along Z axis
        //float max_z = std::max(z + 0.7f * radius, min_z);
        //max_z = std::min(max_z, liquidLevel);
        x = i_x;
        y = i_y;
        if (min_z > z)
            z = min_z;
        return true;
    }
    return false;
}

bool Map::GetWalkRandomPosition(Transport* transport, float& x, float& y, float& z, float maxRadius, bool allowStraightPath, uint32 moveAllowedFlags) const
{
    ASSERT(MaNGOS::IsValidMapCoord(x, y, z));

    // Find the navMeshQuery.
    MMAP::MMapManager* mmap = MMAP::MMapFactory::createOrGetMMapManager();
    dtNavMeshQuery const* m_navMeshQuery = transport ? mmap->GetModelNavMeshQuery(transport->GetDisplayId()) : mmap->GetNavMeshQuery(GetId());
    float radius = maxRadius * rand_norm_f();

    // Find a valid position nearby.
    float endPosition[3];
    float point[3] = { y, z, x };
    if (transport)
        transport->CalculatePassengerOffset(point[2], point[0], point[1]);

    bool mmapsCorrect = false;

    if (m_navMeshQuery)
    {
        do 
        {
            mmapsCorrect = true;
            // ATTENTION : Positions are Y,Z,X
            float closestPoint[3] = { 0.0f, 0.0f, 0.0f };
            dtQueryFilter filter;
            filter.setIncludeFlags(moveAllowedFlags);
            filter.setExcludeFlags(NAV_STEEP_SLOPES);
            dtPolyRef startRef = PathInfo::FindWalkPoly(m_navMeshQuery, point, filter, closestPoint);
            if (!startRef)
            {
                mmapsCorrect = false;
                continue;
            }

            dtPolyRef randomPosRef = 0;
            dtStatus result = m_navMeshQuery->findRandomPointAroundCircle(startRef, closestPoint, maxRadius, &filter, rand_norm_f, &randomPosRef, point);
            if (dtStatusFailed(result) || !MaNGOS::IsValidMapCoord(point[2], point[0], point[1]))
            {
                mmapsCorrect = false;
                continue;
            }

            // Random point may be at a bigger distance than allowed
            float d = sqrt(pow(x - point[2], 2) + pow(y - point[0], 2));
            endPosition[0] = y + radius * (y - point[0]) / d;
            endPosition[1] = z;
            endPosition[2] = x + radius * (x - point[2]) / d;
            float t = 0.0f;
            dtPolyRef visited[10] = { 0 };
            int visitedCount = 0;
            float hitNormal[3] = { 0 }; // Normal of wall hit.
            result = m_navMeshQuery->raycast(startRef, closestPoint, endPosition, &filter, &t, hitNormal, visited, &visitedCount, 10);
            if (dtStatusFailed(result) || !visitedCount)
            {
                mmapsCorrect = false;
                continue;
            }
            for (int i = 0; i < 3; ++i)
                endPosition[i] += hitNormal[i] * 0.5f;
            result = m_navMeshQuery->closestPointOnPoly(visited[visitedCount - 1], endPosition, endPosition, nullptr);
            if (dtStatusFailed(result) || !MaNGOS::IsValidMapCoord(endPosition[2], endPosition[0], endPosition[1]))
            {
                mmapsCorrect = false;
                continue;
            }
        } while (false);
    }

    if (!mmapsCorrect)
    {
        Geometry::GetNearPoint2DAroundPosition(point[2], point[0], endPosition[2], endPosition[0], radius, frand(0, M_PI_F * 2));
        endPosition[1] = point[1];
    }

    if (transport)
        transport->CalculatePassengerPosition(endPosition[2], endPosition[0], endPosition[1]);
    if (!MaNGOS::IsValidMapCoord(endPosition[2], endPosition[0], endPosition[1]))
        return false;
    x = endPosition[2];
    y = endPosition[0];
    z = endPosition[1];
    // 2. We specify with the vmaps (the first step basically allows you to select the floor)
    if (transport)
        z += 0.5f; // Allow us a little error (mmaps not very precise regarding height computations)
    else
    {
        float vmapH = GetHeight(x, y, z);
        if (vmapH > z)
            z = vmapH;
    }
    return true;
}


float Map::GetHeight(float x, float y, float z, bool vmap/*=true*/, float maxSearchDist/*=DEFAULT_HEIGHT_SEARCH*/) const
{
    ASSERT(MaNGOS::IsValidMapCoord(x, y, z));
    return std::max<float>(GetTerrain()->GetHeightStatic(x, y, z, vmap, maxSearchDist), GetDynamicTreeHeight(x, y, z, maxSearchDist));
}

VMAP::ModelInstance* Map::FindCollisionModel(float x1, float y1, float z1, float x2, float y2, float z2)
{
    ASSERT(MaNGOS::IsValidMapCoord(x1, y1, z1));
    ASSERT(MaNGOS::IsValidMapCoord(x2, y2, z2));
    return VMAP::VMapFactory::createOrGetVMapManager()->FindCollisionModel(GetId(), x1, y1, z1, x2, y2, z2);
}

void Map::RemoveGameObjectModel(const GameObjectModel &model)
{
    std::unique_lock<std::shared_mutex> lock(_dynamicTree_lock);
    _dynamicTree.remove(model);
    _dynamicTree.balance();
}

void Map::InsertGameObjectModel(const GameObjectModel &model)
{
    std::unique_lock<std::shared_mutex> lock(_dynamicTree_lock);
    _dynamicTree.insert(model);
    _dynamicTree.balance();
}

bool Map::ContainsGameObjectModel(const GameObjectModel &model) const
{
    std::shared_lock<std::shared_mutex> lock(_dynamicTree_lock);
    return _dynamicTree.contains(model);
}

bool Map::GetDynamicObjectHitPos(Movement::Vector3 start, Movement::Vector3 end, Movement::Vector3 &out, float finalDistMod) const
{
    std::shared_lock<std::shared_mutex> lock(_dynamicTree_lock);
    return _dynamicTree.getObjectHitPos(start, end, out, finalDistMod);
}

float Map::GetDynamicTreeHeight(float x, float y, float z, float maxSearchDist) const
{
    std::shared_lock<std::shared_mutex> lock(_dynamicTree_lock);
    return _dynamicTree.getHeight(x, y, z, maxSearchDist);
}

bool Map::CheckDynamicTreeLoS(float x1, float y1, float z1, float x2, float y2, float z2) const
{
    std::shared_lock<std::shared_mutex> lock(_dynamicTree_lock);
    return _dynamicTree.isInLineOfSight(x1, y1, z1, x2, y2, z2);
}

void Map::CrashUnload()
{
    sLog.outError("Map %u (instance %u) crashed. Has players: %d", GetId(), GetInstanceId(), HavePlayers());
    /// Logout players
    for (m_mapRefIter = m_mapRefManager.begin(); m_mapRefIter != m_mapRefManager.end(); ++m_mapRefIter)
    {
        Player* player = m_mapRefIter->getSource();
        if (player)
        {
            WorldSession* session = player->GetSession();
            sLog.out(LOG_CHAR, "[%s:%u@%s] Logout Character:[%s] (guid: %u)", session->GetUsername().c_str(), session->GetAccountId(), session->GetRemoteAddress().c_str(), player->GetName() , player->GetGUIDLow());
            sDBLogger.LogCharAction({ player->GetGUIDLow(), session->GetAccountId(), LogCharAction::ActionLogout, {} });
            session->SetPlayer(nullptr);
            player->SaveInventoryAndGoldToDB(); // Prevent possible exploits
            player->UninviteFromGroup();

            if (player->GetSocial())
            {
                sSocialMgr.RemovePlayerSocial(player->GetObjectGuid());
                session->GetMasterPlayer()->SetSocial(nullptr);
            }

            if (false)
                delete player; // May crash if player is corrupted
            else
                sObjectAccessor.RemoveObject(player);


            // Go back to character selection
            WorldPacket data(SMSG_LOGOUT_COMPLETE, 0);
            session->SendPacket(&data);
            session->LogoutPlayer(false);
        }
    }
    //UnloadAll(true);

    if (!m_scriptSchedule.empty())
        sScriptMgr.DecreaseScheduledScriptCount(m_scriptSchedule.size());

    if (m_persistentState)
    {
        m_persistentState->SetUsedByMapState(nullptr);         // field pointer can be deleted after this
        m_persistentState = nullptr;
    }

    if (i_data)
        i_data->SaveToDB();

    //release reference count
    if (m_TerrainData->Release())
        sTerrainMgr.UnloadTerrain(m_TerrainData->GetMapId());
}


void Map::BindToInstanceOrRaid(Player* player, time_t objectResetTime, bool permBindToRaid)
{
    // TODO: do instance binding anyway if the charmer/owner is offline
    if (IsDungeon())
    {
        if (IsRaid())
        {
            if (permBindToRaid)
                ((DungeonMap *)this)->PermBindAllPlayers(player);
        }
        else
        {
            DungeonPersistentState* save = ((DungeonMap*)this)->GetPersistanceState();
            // the reset time is set but not added to the scheduler
            // until the players leave the instance
            time_t resettime = objectResetTime + 2 * HOUR;
            if (save->GetResetTime() < resettime)
                save->SetResetTime(resettime);
        }
    }
}


void Map::PrintInfos(ChatHandler& handler)
{
    handler.PSendSysMessage("Performance infos on Map (%u, %u)", GetId(), GetInstanceId());
    handler.PSendSysMessage("%u non player active", m_activeNonPlayers.size());
    handler.PSendSysMessage("%u objects to client update [%u threads]", i_objectsToClientUpdate.size(), _objUpdatesThreads);
    handler.PSendSysMessage("%u objects relocated [%u threads]", i_unitsRelocated.size(), _unitRelocationThreads);
    handler.PSendSysMessage("%u scripts scheduled", m_scriptSchedule.size());
    handler.PSendSysMessage("Vis:%.1f Act:%.1f", m_VisibleDistance, m_GridActivationDistance);
}

bool Map::ShouldUpdateMap(uint32 now, uint32 inactiveTimeLimit)
{
    auto update = true;


    //For now just always update and let Battlegroud::Update kill its own Map.
    if (IsBattleGround())
        return true;

    if (!HavePlayers() && inactiveTimeLimit)
    {
        if (WorldTimer::getMSTimeDiff(_lastPlayerLeftTime, now) > inactiveTimeLimit)
            update = false;
    }

    // If we have corpses to be removed, we should force an update of the map.
    // Otherwise players may die elsewhere and generate another corpse while
    // this one still exists. If the server crashes before the map unloads,
    // they'll have two active corpses. We can't immediately remove the corpse
    // in AddCorpseToRemove because it can be called concurrently.
    if (!update)
    {
        std::unique_lock<MapMutexType> guard(_corpseRemovalLock);
        if (!_corpseToRemove.empty())
            update = true;
    }

    return update;
}

/**
 * Add a corpse to be removed, conditionally spawning bones in its place.
 * May be called from other maps or threads
 */
void Map::AddCorpseToRemove(Corpse* corpse, ObjectGuid looter_guid)
{
    std::unique_lock<MapMutexType> guard(_corpseRemovalLock);
    _corpseToRemove.emplace_back(corpse, looter_guid);
}

/**
* Remove bones from the list. Called from Corpse destructor.
*/
void Map::RemoveBones(Corpse* corpse)
{
    std::unique_lock<MapMutexType> guard(_bonesLock);
    _bones.remove(corpse);
}

/**
 * Remove any recovered corpses in the map.
 */
void Map::RemoveCorpses(bool unload)
{
    std::unique_lock<MapMutexType> guard(_corpseRemovalLock);
    for (auto iter = _corpseToRemove.begin(); iter != _corpseToRemove.end();)
    {
        auto corpse = iter->first;
        auto& looterGuid = iter->second;

        Remove(corpse, false);

        const ObjectGuid& player_guid = corpse->GetOwnerGuid();
        Player* owner = GetPlayer(player_guid);

        bool mapSpawnsBones = IsBattleGround() ? sWorld.getConfig(CONFIG_BOOL_DEATH_BONES_BG) : sWorld.getConfig(CONFIG_BOOL_DEATH_BONES_WORLD);
        // Create the bones only if the map and the grid is loaded at the corpse's location
        // Don't spawn bones if the map is unloading
        if ((looterGuid || mapSpawnsBones) && !unload && !IsRemovalGrid(corpse->GetPositionX(), corpse->GetPositionY()))
        {
            // Create bones, don't change Corpse
            Corpse* bones = new Corpse;
            bones->Create(corpse->GetGUIDLow());
            if (owner)
            {
                bones->SetFactionTemplate(owner->GetFactionTemplateEntry());
                if (looterGuid)
                {
                    // Notify the client that the corpse is gone
                    WorldPacket cdata(MSG_CORPSE_QUERY, 1);
                    cdata << uint8(0);
                    owner->GetSession()->SendPacket(&cdata);
                }
            }

            for (int i = 3; i < CORPSE_END; ++i)                    // don't overwrite guid and object type
                bones->SetUInt32Value(i, corpse->GetUInt32Value(i));

            bones->SetGrid(corpse->GetGrid());
            bones->Relocate(corpse->GetPositionX(), corpse->GetPositionY(), corpse->GetPositionZ(), corpse->GetOrientation());

            bones->SetUInt32Value(CORPSE_FIELD_FLAGS, CORPSE_FLAG_UNK2 | CORPSE_FLAG_BONES);
            bones->SetGuidValue(CORPSE_FIELD_OWNER, player_guid);

            for (int i = 0; i < EQUIPMENT_SLOT_END; ++i)
            {
                if (corpse->GetUInt32Value(CORPSE_FIELD_ITEM + i))
                    bones->SetUInt32Value(CORPSE_FIELD_ITEM + i, 0);
            }

            // add bones in grid store if grid loaded where corpse placed
            Add(bones);

            if (looterGuid)
            {
                // Now we must make bones lootable, and send player loot
                bones->SetFlag(CORPSE_FIELD_DYNAMIC_FLAGS, CORPSE_DYNFLAG_LOOTABLE);

                if (Player* looter = GetPlayer(looterGuid))
                {
                    bones->lootRecipient = looter;
                    looter->SendLoot(bones->GetObjectGuid(), LOOT_INSIGNIA, owner);
                }
            }

            // Only take the lock for a second
            {
                std::unique_lock<MapMutexType> guard(_bonesLock);
                _bones.push_back(bones);
            }
        }

        // Save player after corpse removal to prevent the player logging in
        // with no corpse but as a ghost, unless we are logging out in which
        // case a save is already scheduled
        if (owner && !IsBattleGround() && !owner->GetSession()->PlayerLogoutWithSave())
            owner->SaveToDB();

        corpse->DeleteFromDB();
        delete corpse;

        iter = _corpseToRemove.erase(iter);
    }
}

/**
 * Cleanup any old bones. We don't need to check every update, instead let
 * it be configurable
 */
void Map::RemoveOldBones(const uint32 diff)
{
    _bonesCleanupTimer += diff;
    if (_bonesCleanupTimer < sWorld.GetWorldUpdateTimerInterval(WUPDATE_CORPSES))
        return;

    _bonesCleanupTimer = 0u;

    time_t now = time(nullptr);
    std::unique_lock<MapMutexType> guard(_bonesLock);
    for (auto iter = _bones.begin(); iter != _bones.end();)
    {
        Corpse* bones = *iter;
        if (bones->IsExpired(now))
        {
            Remove(bones, true);
            iter = _bones.erase(iter);
        }
        else
            ++iter;
    }
}

void Map::ScheduleCorpseRemoval()
{
    //explicitly set timer to interval timer so that RemoveOldBones() is called on next tick.
    _bonesCleanupTimer = sWorld.GetWorldUpdateTimerInterval(WUPDATE_CORPSES);
}

GameObject* Map::SummonGameObject(uint32 entry, float x, float y, float z, float ang, float rotation0, float rotation1, float rotation2, float rotation3, uint32 respawnTime, uint32 worldMask)
{
    GameObjectInfo const* goinfo = sObjectMgr.GetGameObjectInfo(entry);
    if (!goinfo)
    {
        sLog.outErrorDb("Gameobject template %u not found in database!", entry);
        return nullptr;
    }
    GameObject *go = new GameObject();
    if (!go->Create(GenerateLocalLowGuid(HIGHGUID_GAMEOBJECT), entry, this, x, y, z, ang, rotation0, rotation1, rotation2, rotation3, 100, GO_STATE_READY))
    {
        delete go;
        return nullptr;
    }
    go->SetRespawnTime(respawnTime);
    go->SetSpawnedByDefault(false);

    Add(go);
    go->SetWorldMask(worldMask);
    return go;
}

Creature* Map::LoadCreatureSpawn(uint32 dbGuid, bool delaySpawn)
{
    CreatureData const* pSpawnData = sObjectMgr.GetCreatureData(dbGuid);
    if (!pSpawnData)
        return nullptr;

    Creature* pCreature;
    ObjectGuid guid = pSpawnData->GetObjectGuid(dbGuid);
    if (pCreature = GetCreature(guid))
        return pCreature;

    if (!IsLoaded(pSpawnData->position.x, pSpawnData->position.y))
        return nullptr;

    pCreature = new Creature();
    if (!pCreature->LoadFromDB(dbGuid, this, true))
    {
        delete pCreature;
        return nullptr;
    }

    if (delaySpawn)
    {
        pCreature->SetRespawnTime(pCreature->GetRespawnDelay());
        if (sWorld.getConfig(CONFIG_BOOL_SAVE_RESPAWN_TIME_IMMEDIATELY) || pCreature->IsWorldBoss())
            pCreature->SaveRespawnTime();
    }

    Add(pCreature);
    return pCreature;
}

Creature* Map::LoadCreatureSpawnWithGroup(uint32 leaderDbGuid, bool delaySpawn)
{
    Creature* pLeader = LoadCreatureSpawn(leaderDbGuid, delaySpawn);
    if (!pLeader)
        return nullptr;

    if (CreatureGroup* pGroup = pLeader->GetCreatureGroup())
    {
        for (auto const& itr : pGroup->GetMembers())
            LoadCreatureSpawn(itr.first.GetCounter(), delaySpawn);

        if (!delaySpawn && pGroup->HasGroupFlag(OPTION_RESPAWN_TOGETHER) && pLeader->IsAlive())
            pGroup->RespawnAll(pLeader);
    }

    return pLeader;
}
