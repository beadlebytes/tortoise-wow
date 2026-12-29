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

#ifndef MANGOS_PATH_FINDER_H
#define MANGOS_PATH_FINDER_H

#include "Path.h"
#include "MoveMapSharedDefines.h"
#include "../recastnavigation/Detour/Include/DetourNavMesh.h"
#include "../recastnavigation/Detour/Include/DetourNavMeshQuery.h"
#include "MoveSplineInitArgs.h"


using Movement::Vector3;
using Movement::PointsArray;

class Unit;
class Map;
class TerrainInfo;
class Transport;
struct GridMapLiquidData;

// A mover's facts, copied on the mover's own thread, so a path can be built later
// without reading the Unit (TortoiseBots move-plan step 2). A PathInfo built from
// one answers like one built from the Unit at the moment From() ran. No transport:
// a mover on a transport keeps using PathInfo(Unit const*). map must not be null.
struct PathSource
{
    Map const* map = nullptr;
    TerrainInfo const* terrain = nullptr;
    uint32 mapId = 0;
    uint32 zoneId = 0;
    uint32 areaId = 0;
    uint32 guidLow = 0;
    float x = 0.f, y = 0.f, z = 0.f;           // GetSafePosition, no transport
    float boundingRadius = 0.f;
    bool canWalk = false;
    bool canSwim = false;
    bool canFly = false;
    bool isPlayer = false;
    bool isFlyingCreature = false;             // TYPEID_UNIT and Creature::CanFly
    bool ignorePathfinding = false;            // UNIT_STAT_IGNORE_PATHFINDING

    // Owner's thread only. map stays null when the unit has no map.
    static PathSource From(Unit const* unit);
};

// 64*6.0f=384y  number_of_points*interval = max_path_len
// this is way more than actual evade range
// I think we can safely cut those down even more
#define MAX_PATH_LENGTH         256
#define MAX_POINT_PATH_LENGTH   256

// Corners of the path that findSmoothPath looks ahead for the next one to walk to: the usual number and the most.
#define STEER_POINTS            3
#define MAX_STEER_POINTS        32

#define VERTEX_SIZE       3
#define INVALID_POLYREF   0

enum PathType
{
    PATHFIND_BLANK          = 0x0000,   // path not built yet
    PATHFIND_NORMAL         = 0x0001,   // normal path
    PATHFIND_SHORTCUT       = 0x0002,   // travel through obstacles, terrain, air, etc (old behavior)
    PATHFIND_INCOMPLETE     = 0x0004,   // we have partial path to follow - getting closer to target
    PATHFIND_NOPATH         = 0x0008,   // no valid path at all or error in generating one
    PATHFIND_NOT_USING_PATH = 0x0010,   // used when we are either flying/swiming or on map w/o mmaps
    PATHFIND_DEST_FORCED    = 0x0020,   // NOSTALRIUS: forced destination
    PATHFIND_FLYPATH        = 0x0040,
    PATHFIND_UNDERWATER     = 0x0080,
    PATHFIND_CASTER         = 0x0100,
};

class PathInfo
{
    public:
        PathInfo(Unit const* owner);
        explicit PathInfo(PathSource const& source); // source.map must not be null
        ~PathInfo();

        // return value : true if new path was calculated
        bool calculate(float destX, float destY, float destZ, bool forceDest = false, bool offsets = false);
        bool calculate(Vector3 const& start, Vector3 dest, bool forceDest = false, bool offsets = false);

        void setUseStrightPath(bool useStraightPath) { m_useStraightPath = useStraightPath; };
        void setPathLengthLimit(float distance);

        inline void getStartPosition(float &x, float &y, float &z) { x = m_startPosition.x; y = m_startPosition.y; z = m_startPosition.z; }
        inline void getEndPosition(float &x, float &y, float &z) { x = m_endPosition.x; y = m_endPosition.y; z = m_endPosition.z; }
        inline void getActualEndPosition(float &x, float &y, float &z) { x = m_actualEndPosition.x; y = m_actualEndPosition.y; z = m_actualEndPosition.z; }

        inline Vector3 getStartPosition() const { return m_startPosition; }
        inline Vector3 getEndPosition() const { return m_endPosition; }
        inline Vector3 getActualEndPosition() const { return m_actualEndPosition; }

        inline PointsArray& getFullPath() { return m_pathPoints; }
        inline PointsArray const& getPath() const { return m_pathPoints; }
        inline PathType getPathType() const { return PathType(m_type); }
        // Nostalrius
        bool UpdateForCaster(Unit* pTarget, float castRange);
        bool UpdateForMelee(Unit* pTarget, float meleeReach);
        void CutPathWithDynamicLoS();
        float Length() const;
        void ExcludeSteepSlopes() { m_filter.setExcludeFlags(NAV_STEEP_SLOPES); }
        // A per-area travel cost for this finder's queries (detour default 1.0): a caller can make a slow
        // surface such as deep water cost more than its length, so routes take it only when land is much longer.
        void SetAreaCost(int area, float cost) { m_filter.setAreaCost(area, cost); }
        // For a way the usual search gives up on: room for this many nodes (2048 is usual, MMapManager::GetLongNavMeshQuery)
        // and this many corners looked ahead. Costs more time; creatures never ask for it.
        void SetLongSearch(int32 maxNodes, uint32 steerPoints);
        static dtPolyRef FindWalkPoly(dtNavMeshQuery const* query, float const* pointYZX, dtQueryFilter const& filter, float* closestPointYZX, float zSearchDist = 10.0f);
        void SetTransport(Transport* t) { m_transport = t; }
        Transport* GetTransport() const { return m_transport; }
        void FillTargetAllowedFlags(Unit* target);
    private:

        dtPolyRef       m_pathPolyRefs[MAX_PATH_LENGTH];   // array of detour polygon references
        uint32          m_polyLength;                      // number of polygons in the path

        PointsArray     m_pathPoints;       // our actual (x,y,z) path to the target
        uint32          m_type;             // tells what kind of path this is

        bool           m_useStraightPath;  // type of path will be generated
        bool           m_forceDestination; // when set, we will always arrive at given point
        uint32         m_pointPathLimit;   // limit point path size; min(this, MAX_POINT_PATH_LENGTH)

        Vector3        m_startPosition;    // {x, y, z} of current location
        Vector3        m_endPosition;      // {x, y, z} of the destination
        Vector3        m_actualEndPosition;  // {x, y, z} of the closest possible point to given destination
        Transport*     m_transport;
        const Unit* const       m_sourceUnit;       // the unit that is moving; null when built from a PathSource
        PathSource const        m_source;           // the mover's facts when m_sourceUnit is null
        const dtNavMesh*        m_navMesh;          // the nav mesh
        const dtNavMeshQuery*   m_navMeshQuery;     // the nav mesh query used to find the path
        uint32          m_targetAllowedFlags;
        int32           m_longSearchNodes = 0;      // SetLongSearch; 0 = the usual query
        uint32          m_steerPoints = STEER_POINTS;

        dtQueryFilter m_filter;                     // use single filter for all movements, update it when needed

        inline void setStartPosition(const Vector3& point) { m_startPosition = point; }
        inline void setEndPosition(const Vector3& point) { m_actualEndPosition = point; m_endPosition = point; }
        inline void setActualEndPosition(const Vector3& point) { m_actualEndPosition = point; }

        inline void clear()
        {
            m_polyLength = 0;
            m_pathPoints.clear();
        }
        static bool inRange(Vector3 const& p1, Vector3 const& p2, float r, float h);
        static float dist3DSqr(Vector3 const& p1, Vector3 const& p2);
        static bool inRangeYZX(float const* v1, float const* v2, float r, float h);

        dtPolyRef getPolyByLocation(const float* point, float *distance, uint32 flags = 0);
        bool HaveTiles(const Vector3& p) const;

        void BuildPolyPath(const Vector3 &startPos, const Vector3 &endPos);
        void BuildPointPath(const float *startPoint, const float *endPoint, float distToStartPoly, float distToEndPoly);
        void BuildShortcut();
        void BuildUnderwaterPath();

        void createFilter();
        void updateFilter();

        // The mover's facts: the live Unit, or the PathSource copy.
        uint32 srcMapId() const;
        bool srcCanWalk() const;
        bool srcCanSwim() const;
        bool srcCanFly() const;
        bool srcIsPlayer() const;
        bool srcIsFlyingCreature() const;
        bool srcIgnorePathfinding() const;
        float srcBoundingRadius() const;
        uint32 srcGuidLow() const;
        char const* srcName() const;
        TerrainInfo const* srcTerrain() const;
        void srcZoneAndArea(uint32& zoneId, uint32& areaId) const;
        void srcSafePosition(float& x, float& y, float& z) const;
        void srcPosition(float& x, float& y, float& z) const;
        void srcGroundZ(float x, float y, float& z) const;
        bool srcFindCollisionModel(float x1, float y1, float z1, float x2, float y2, float z2) const;
        bool srcDynamicHitPos(Vector3 const& start, Vector3 const& end, Vector3& out) const;

        // smooth path functions
        static uint32 fixupCorridor(dtPolyRef* path, uint32 const npath, uint32 const maxPath, dtPolyRef const* visited, uint32 const nvisited);
        bool getSteerTarget(const float* startPos, const float* endPos, const float minTargetDist, const dtPolyRef* path, const uint32 pathSize, float* steerPos, unsigned char& steerPosFlag, dtPolyRef& steerPosRef) const;
        dtStatus findSmoothPath(const float* startPos, const float* endPos, const dtPolyRef* polyPath, uint32 polyPathSize, float* smoothPath, int* smoothPathSize, uint32 maxSmoothPathSize);
};

typedef PathInfo PathFinder;

#endif
