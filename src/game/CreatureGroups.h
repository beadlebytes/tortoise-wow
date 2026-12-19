/*
 * Copyright (C) 2008-2011 TrinityCore <http://www.trinitycore.org/>
 * Copyright (C) 2005-2009 MaNGOS <http://getmangos.com/>
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 2 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef _CREATURE_GROUPS_H
#define _CREATURE_GROUPS_H

#include "Common.h"
#include "RaceProbe.h"
#include <unordered_map>

class CreatureGroup;


enum OptionFlags
{
    OPTION_FORMATION_MOVE               = 0x001,
    OPTION_AGGRO_TOGETHER               = 0x002,
    OPTION_EVADE_TOGETHER               = 0x004,
    OPTION_RESPAWN_TOGETHER             = 0x008,
    OPTION_RESPAWN_ALL_ON_MASTER_EVADE  = 0x010,
    OPTION_RESPAWN_ALL_ON_ANY_EVADE     = 0x020,
    OPTION_INFORM_LEADER_ON_MEMBER_DIED = 0x040,
    OPTION_INFORM_MEMBERS_ON_ANY_DIED   = 0x080,
};

#define ALL_CREATURE_GROUP_OPTIONS (OPTION_FORMATION_MOVE | OPTION_AGGRO_TOGETHER | OPTION_EVADE_TOGETHER | OPTION_RESPAWN_TOGETHER | OPTION_RESPAWN_ALL_ON_MASTER_EVADE | OPTION_RESPAWN_ALL_ON_ANY_EVADE | OPTION_INFORM_LEADER_ON_MEMBER_DIED | OPTION_INFORM_MEMBERS_ON_ANY_DIED)

struct CreatureGroupMember
{
    bool ComputeRelativePosition(float leaderAngle, float &x, float &y) const;
    float followDistance;
    float followAngle;
    uint32 memberFlags;
};

class CreatureGroup
{
    public:
        CreatureGroup(ObjectGuid leader) : m_leaderGuid(leader), m_originalLeaderGuid(leader), m_options(0), m_assistGuard(false), m_respawnGuard(false), m_lastReachedWaypoint(0)
        {
        }
        // A map's own copy of a DB group (Map::GetCreatureGroupCopy): the members are copied, not shared, and the
        // run state (leader, waypoint, guards) starts fresh, so dungeon copies no longer share one group object.
        CreatureGroup(CreatureGroup const& tmpl, bool mapCopy);
        CreatureGroup(CreatureGroup const&) = delete;
        CreatureGroup& operator=(CreatureGroup const&) = delete;
        ~CreatureGroup();
        // Owned by its map, which deletes it: Creature::LeaveCreatureGroup must not.
        bool IsMapCopy() const { return m_mapCopy; }
        CreatureGroupMember* AddMember(ObjectGuid guid, float followDist, float followAngle, uint32 memberFlags = (OPTION_FORMATION_MOVE|OPTION_AGGRO_TOGETHER));
        void RemoveMember(ObjectGuid guid);
        void RemoveTemporaryLeader(Creature* pLeader);
        void DisbandGroup(Creature* pMember);
        void DeleteFromDb();
        void SaveToDb();
        void DoForAllMembers(Map* pMap, std::function<void(Creature*)>&& pFunc);

        ObjectGuid const& GetLeaderGuid() const { return m_leaderGuid; }
        ObjectGuid const& GetOriginalLeaderGuid() const { return m_originalLeaderGuid; }
        std::map<ObjectGuid, CreatureGroupMember*> const& GetMembers() const { return m_members; }
        bool ContainsGuid(ObjectGuid guid) const { return m_members.find(guid) != m_members.end(); }
        bool IsFormation() const { return m_options & OPTION_FORMATION_MOVE; }
        bool HasGroupFlag(uint32 flag) const { return m_options & flag; }
        void SetLastReachedWaypoint(uint32 point) { m_lastReachedWaypoint = point; }

        void OnMemberAttackStart(Creature* member, Unit* target);
        void MemberAssist(Creature* member, Unit* target, Creature* alliedAttacker);

        void OnMemberDied(Creature* member);

        void OnLeaveCombat(Creature* creature);
        void OnRespawn(Creature* member);
        void RespawnAll(Creature* except);
    protected:
        void Respawn(Creature* member, CreatureGroupMember const* memberEntry);
        ObjectGuid m_leaderGuid;
        ObjectGuid m_originalLeaderGuid;
        uint32 m_options;
        bool m_assistGuard;
        bool m_respawnGuard;
        uint32 m_lastReachedWaypoint;
        std::map<ObjectGuid, CreatureGroupMember*> m_members;
        bool m_mapCopy = false;
        // RaceProbe (Diag.RaceProbe): which threads are inside this group's methods at once. Per group: maps that
        // each use their own copy never overlap; a DB group shared by instance copies does.
        RaceProbe::Cell m_raceCell;
};

class CreatureGroupsManager
{
    public:
        void LoadCreatureGroup(Creature* creature, CreatureGroup*& group);
        void RegisterNewGroup(CreatureGroup* group) { m_groups[group->GetOriginalLeaderGuid()] = group; }
        void Load();
        static ObjectGuid ConvertDBGuid(uint32 guidlow);
        // Keep the guid index in step when a registered (DB) group's members change after load (GM commands).
        void OnMemberAdded(CreatureGroup* group, ObjectGuid guid);
        void OnMemberRemoved(CreatureGroup* group, ObjectGuid guid);
        // A DB group that m_groups (and the guid index) points at: never deleted, only emptied.
        bool IsRegistered(CreatureGroup const* group) const;
    protected:
        void RebuildGuidIndex();
        std::map<ObjectGuid, CreatureGroup*> m_groups;
        // Leader and member guid -> the first group (in m_groups order) that has it: the answer the old scan over
        // every group gave, in one lookup. Built at the end of Load.
        std::unordered_map<ObjectGuid, CreatureGroup*> m_groupByGuid;
};

extern CreatureGroupsManager sCreatureGroupsManager;

#endif
