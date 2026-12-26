#include "ScriptMgr.h"
#include "LFTMgr.h"
#include "LFTOfferRules.h"

#include "Group.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "World.h"
#include "WorldSession.h"

#include <algorithm>

namespace
{
    static uint32 const LFT_ROLECHECK_TIMEOUT = 90 * IN_MILLISECONDS;
    static uint32 const LFT_OFFER_TIMEOUT = 90 * IN_MILLISECONDS;

    std::vector<std::string> SplitPreserveEmpty(std::string const& value, char delimiter)
    {
        std::vector<std::string> parts;
        std::string current;

        for (char c : value)
        {
            if (c == delimiter)
            {
                parts.push_back(current);
                current.clear();
            }
            else
            {
                current += c;
            }
        }

        parts.push_back(current);
        return parts;
    }

    bool HasInstance(std::vector<std::string> const& instances, std::string const& instance)
    {
        return std::find(instances.begin(), instances.end(), instance) != instances.end();
    }

    bool HasString(std::vector<std::string> const& values, std::string const& value)
    {
        return std::find(values.begin(), values.end(), value) != values.end();
    }

    uint8 PickRole(uint8 roleMask, uint8 tankCount, uint8 healerCount, uint8 damageCount)
    {
        if ((roleMask & LFT_ROLE_TANK) && tankCount < 1)
            return LFT_ROLE_TANK;

        if ((roleMask & LFT_ROLE_HEALER) && healerCount < 1)
            return LFT_ROLE_HEALER;

        if ((roleMask & LFT_ROLE_DAMAGE) && damageCount < 3)
            return LFT_ROLE_DAMAGE;

        return 0;
    }
}


void LFTManager::HandleQueueJoin(Player* player, std::vector<std::string> const& fields)
{
    // A managed bot never queues on its own behalf: a group formed for one steals
    // members from groups formed for people, and nobody at the other end wanted it.
    if (player && sScriptMgr.IsBotManaged(player))
        return;

    if (fields.size() < 3)
        return;

    if (player->GetGroup() && player->GetGroup()->isRaidGroup())
    {
        Send(player, "S2C_QUEUE_ERROR;raid");
        return;
    }

    if (player->GetGroup() && !player->GetGroup()->IsLeader(player->GetObjectGuid()))
    {
        Send(player, "S2C_QUEUE_ERROR;not_leader");
        return;
    }

    std::vector<std::string> instances = GetSharedInstances(SplitPreserveEmpty(fields[1], ':'));
    uint8 roleMask = ParseRoleMask(fields[2]) & AllowedRoleMask(player);

    if (instances.empty() || !roleMask)
    {
        Send(player, "S2C_QUEUE_ERROR;invalid");
        return;
    }

    CleanupPlayer(player->GetObjectGuid());
    StartRolecheck(player, instances);
}

void LFTManager::HandleQueueLeave(Player* player)
{
    if (!player)
        return;
    // Single owner for cancellation: addon and module both route through LeaveQueue.
    LeaveQueue(player->GetObjectGuid());
}

void LFTManager::HandleGetQueueStatus(Player* player)
{
    SendQueueStatus(player);
}

void LFTManager::HandleRolecheckResponse(Player* player, std::vector<std::string> const& fields)
{
    if (fields.size() < 2 || !player)
        return;

    uint8 roleMask = ParseRoleMask(fields[1]) & AllowedRoleMask(player);
    if (!roleMask)
        return;

    ObjectGuid guid = player->GetObjectGuid();
    for (RolecheckMap::iterator itr = m_rolechecks.begin(); itr != m_rolechecks.end(); ++itr)
    {
        if (std::find(itr->second.members.begin(), itr->second.members.end(), guid) == itr->second.members.end())
            continue;

        itr->second.responses[guid] = roleMask;

        std::string roleText = fields[1];
        for (ObjectGuid const& memberGuid : itr->second.members)
            if (Player* member = GetPlayer(memberGuid))
                Send(member, "S2C_ROLECHECK_INFO;" + std::string(player->GetName()) + ";" + roleText);

        if (itr->second.responses.size() == itr->second.members.size())
        {
            PendingRolecheck finished = itr->second;
            m_rolechecks.erase(itr);
            EnqueueRolecheck(finished);
        }

        return;
    }
}

void LFTManager::HandleOfferAccept(Player* player)
{
    if (!player)
        return;

    std::map<ObjectGuid, uint32>::iterator playerOffer = m_playerOffers.find(player->GetObjectGuid());
    if (playerOffer == m_playerOffers.end())
        return;

    OffersMap::iterator offerItr = m_offers.find(playerOffer->second);
    if (offerItr == m_offers.end())
        return;

    offerItr->second.accepted.insert(player->GetObjectGuid());

    uint8 tanks = 0;
    uint8 healers = 0;
    uint8 damage = 0;
    for (ObjectGuid const& acceptedGuid : offerItr->second.accepted)
    {
        uint8 role = offerItr->second.roles[acceptedGuid];
        if (role == LFT_ROLE_TANK)
            ++tanks;
        else if (role == LFT_ROLE_HEALER)
            ++healers;
        else if (role == LFT_ROLE_DAMAGE)
            ++damage;
    }

    std::string countMessage = "S2C_OFFER_UPDATE_COUNT;" + std::to_string(tanks) + ":" + std::to_string(healers) + ":" + std::to_string(damage);
    for (std::map<ObjectGuid, uint8>::const_iterator itr = offerItr->second.roles.begin(); itr != offerItr->second.roles.end(); ++itr)
        if (Player* offerPlayer = GetPlayer(itr->first))
            Send(offerPlayer, countMessage);

    if (offerItr->second.accepted.size() == offerItr->second.roles.size())
        CompleteOffer(offerItr->first);
}

void LFTManager::SendQueueStatus(Player* player) const
{
    if (!player)
        return;

    ObjectGuid guid = player->GetObjectGuid();

    if (m_playerOffers.find(guid) != m_playerOffers.end())
    {
        Send(player, "S2C_UPDATE_QUEUE_STATUS;pending_offer");
        return;
    }

    for (RolecheckMap::const_iterator itr = m_rolechecks.begin(); itr != m_rolechecks.end(); ++itr)
    {
        if (std::find(itr->second.members.begin(), itr->second.members.end(), guid) != itr->second.members.end())
        {
            Send(player, "S2C_UPDATE_QUEUE_STATUS;pending_rolecheck");
            return;
        }
    }

    QueueMap::const_iterator queueItr = m_queue.find(guid);
    if (queueItr != m_queue.end())
        SendQueuedStatus(player, queueItr->second);
}

void LFTManager::SendQueuedStatus(Player* player, QueuedPlayer const& queued) const
{
    uint8 tanks = queued.assignedRole == LFT_ROLE_TANK ? 1 : 0;
    uint8 healers = queued.assignedRole == LFT_ROLE_HEALER ? 1 : 0;
    uint8 damage = queued.assignedRole == LFT_ROLE_DAMAGE ? 1 : 0;

    Send(player, "S2C_UPDATE_QUEUE_STATUS;queued;" + JoinStrings(queued.instances, ':') + ";" +
        std::to_string(uint32(queued.joinTime)) + ";0;" + std::to_string(tanks) + ":" +
        std::to_string(healers) + ":" + std::to_string(damage));
}

void LFTManager::SendQueueJoined(Player* player, QueuedPlayer const& queued) const
{
    Send(player, "S2C_QUEUE_JOINED");
    SendQueuedStatus(player, queued);
}

void LFTManager::SendQueueLeft(ObjectGuid const& guid, std::string const& name)
{
    if (Player* player = GetPlayer(guid))
        Send(player, "S2C_QUEUE_LEFT;" + name);
}

void LFTManager::StartRolecheck(Player* leader, std::vector<std::string> const& instances)
{
    PendingRolecheck rolecheck;
    rolecheck.leaderGuid = leader->GetObjectGuid();
    rolecheck.members = GetPartyMembers(leader);
    rolecheck.instances = instances;
    rolecheck.timer = LFT_ROLECHECK_TIMEOUT;

    m_rolechecks[rolecheck.leaderGuid] = rolecheck;

    std::string joinedInstances = JoinStrings(instances, ':');
    for (ObjectGuid const& guid : rolecheck.members)
    {
        if (Player* member = GetPlayer(guid))
        {
            // A managed bot answers for itself, here and now.
            //
            // The rolecheck is an addon conversation: the server asks every member
            // what they want to be, the addon opens a window, somebody clicks. A
            // managed bot has no client and therefore no window and no click, so it
            // never answered -- and because the check only completes when everybody
            // has, a party with a managed bot in it could not list itself at all. It
            // waited ninety seconds and expired, every time.
            //
            // The module knows its role, the same answer it would give in any group.
            // There is nothing to ask and nobody to ask, so
            // the response is simply written down, and no message is sent to a client
            // that does not exist.
            if (sScriptMgr.IsBotManaged(member))
            {
                if (uint8 roles = sScriptMgr.GetBotRoles(member))
                    m_rolechecks[rolecheck.leaderGuid].responses[guid] = roles;

                continue;
            }

            Send(member, "S2C_ROLECHECK_START;" + joinedInstances);
            Send(member, "S2C_UPDATE_QUEUE_STATUS;pending_rolecheck");
        }
    }

    // And if that was everybody -- a party of managed bots with nobody left to ask -- the
    // check is already finished rather than pending.
    RolecheckMap::iterator itr = m_rolechecks.find(rolecheck.leaderGuid);

    if (itr != m_rolechecks.end() &&
        itr->second.responses.size() == itr->second.members.size())
    {
        PendingRolecheck finished = itr->second;
        m_rolechecks.erase(itr);
        EnqueueRolecheck(finished);
    }
}

void LFTManager::EnqueuePlayer(Player* player, ObjectGuid const& leaderGuid, std::vector<std::string> const& instances, uint8 roleMask)
{
    if (!player)
        return;

    QueuedPlayer queued;
    queued.guid = player->GetObjectGuid();
    queued.queueLeaderGuid = leaderGuid;
    queued.name = player->GetName();
    queued.className = ClassName(player);
    queued.level = player->GetLevel();
    queued.team = player->GetTeam();
    queued.isHardcore = player->IsHardcore();
    queued.joinTime = sWorld.GetGameTime();
    queued.queueOrder = m_nextQueueOrder++;
    queued.instances = instances;
    queued.roleMask = roleMask;
    queued.assignedRole = PickRole(roleMask, 0, 0, 0);
    m_signedUpRole[queued.guid] = queued.assignedRole;   // outlives the queue entry

    m_queue[queued.guid] = queued;
    SendQueueJoined(player, m_queue[queued.guid]);
}

void LFTManager::EnqueueRolecheck(PendingRolecheck const& rolecheck)
{
    for (ObjectGuid const& guid : rolecheck.members)
    {
        Player* player = GetPlayer(guid);
        if (!player)
            continue;

        std::map<ObjectGuid, uint8>::const_iterator response = rolecheck.responses.find(guid);
        if (response == rolecheck.responses.end())
            continue;

        EnqueuePlayer(player, rolecheck.leaderGuid, rolecheck.instances, response->second);
    }

    TryMakeOffers();
}

void LFTManager::CancelRolecheck(RolecheckMap::iterator itr)
{
    if (itr == m_rolechecks.end())
        return;

    for (ObjectGuid const& guid : itr->second.members)
        SendQueueLeft(guid, GetPlayer(guid) ? GetPlayer(guid)->GetName() : "");

    m_rolechecks.erase(itr);
}

void LFTManager::CancelOffer(uint32 offerId, bool requeueAccepted, ObjectGuid const& removeGuid, bool requeueOthers)
{
    OffersMap::iterator offerItr = m_offers.find(offerId);
    if (offerItr == m_offers.end())
        return;

    Offer offer = offerItr->second;
    for (std::map<ObjectGuid, uint8>::const_iterator itr = offer.roles.begin(); itr != offer.roles.end(); ++itr)
    {
        m_playerOffers.erase(itr->first);

        bool const keepQueued = requeueAccepted && itr->first != removeGuid &&
            (requeueOthers || offer.accepted.find(itr->first) != offer.accepted.end());
        QueueMap::iterator queued = m_queue.find(itr->first);
        if (keepQueued && queued != m_queue.end())
        {
            queued->second.assignedRole = PickRole(queued->second.roleMask, 0, 0, 0);
            m_signedUpRole[queued->first] = queued->second.assignedRole;
            if (Player* player = GetPlayer(itr->first))
                SendQueueJoined(player, queued->second);
        }
        else
        {
            m_queue.erase(itr->first);
            SendQueueLeft(itr->first, GetPlayer(itr->first) ? GetPlayer(itr->first)->GetName() : "");
        }
    }

    m_offers.erase(offerItr);
}

void LFTManager::TryMakeOffers()
{
    std::set<std::string> instances;
    for (QueueMap::const_iterator itr = m_queue.begin(); itr != m_queue.end(); ++itr)
    {
        if (m_playerOffers.find(itr->first) != m_playerOffers.end())
            continue;

        for (std::string const& instance : itr->second.instances)
            instances.insert(instance);
    }

    for (std::string const& instance : instances)
        TryBuildOfferForInstance(instance);
}

bool LFTManager::TryBuildOfferForInstance(std::string const& instance)
{
    std::map<ObjectGuid, uint8> selectedRoles;
    bool foundOffer = false;
    std::vector<ObjectGuid> queueOrder = GetQueueOrder();

    // Each seed first with its own side only: a player of the other side taken in early would keep out every bot.
    std::vector<std::pair<ObjectGuid, bool>> tries;
    for (ObjectGuid const& seedGuid : queueOrder)
    {
        tries.emplace_back(seedGuid, true);
        tries.emplace_back(seedGuid, false);
    }

    for (std::pair<ObjectGuid, bool> const& attempt : tries)
    {
        ObjectGuid const& seedGuid = attempt.first;
        bool const ownSideOnly = attempt.second;
        QueueMap::const_iterator seed = m_queue.find(seedGuid);
        if (seed == m_queue.end())
            continue;

        if (m_playerOffers.find(seed->first) != m_playerOffers.end() || !HasInstance(seed->second.instances, instance))
            continue;

        // An offer has room for one party that exists already: the seed's own, else the first one taken in.
        Group const* party = PartyOf(seedGuid);

        // A bot on its own has nobody of the other side to gain.
        if (!ownSideOnly && !party)
        {
            Player* seedPlayer = GetPlayer(seedGuid);
            if (!seedPlayer || !seedPlayer->GetSession()->HasNetworkTransport())
                continue;
        }

        selectedRoles.clear();
        std::set<ObjectGuid> selected;
        uint8 tanks = 0;
        uint8 healers = 0;
        uint8 damage = 0;

        for (ObjectGuid const& candidateGuid : queueOrder)
        {
            if (selected.size() >= 5)
                break;

            QueueMap::iterator itr = m_queue.find(candidateGuid);
            if (itr == m_queue.end())
                continue;

            if (selected.find(itr->first) != selected.end() || m_playerOffers.find(itr->first) != m_playerOffers.end())
                continue;

            if (!HasInstance(itr->second.instances, instance))
                continue;

            if (!CanQueuedPlayersGroup(seed->second, itr->second))
                continue;

            ObjectGuid blockLeader = itr->second.queueLeaderGuid.IsEmpty() ? itr->first : itr->second.queueLeaderGuid;
            Group const* const candidateParty = PartyOf(itr->first); // also two that queued alone and are a party by now
            std::vector<ObjectGuid> block;
            for (ObjectGuid const& blockGuid : queueOrder)
            {
                QueueMap::const_iterator blockItr = m_queue.find(blockGuid);
                if (blockItr == m_queue.end())
                    continue;

                ObjectGuid otherLeader = blockItr->second.queueLeaderGuid.IsEmpty() ? blockItr->first : blockItr->second.queueLeaderGuid;
                if (otherLeader == blockLeader || (candidateParty && PartyOf(blockItr->first) == candidateParty))
                    block.push_back(blockItr->first);
            }

            std::map<ObjectGuid, uint8> blockRoles;
            uint8 blockTanks = tanks;
            uint8 blockHealers = healers;
            uint8 blockDamage = damage;
            Group const* blockParty = party;
            bool blockFits = true;

            for (ObjectGuid const& guid : block)
            {
                QueueMap::const_iterator queued = m_queue.find(guid);
                if (queued == m_queue.end() || selected.find(guid) != selected.end() ||
                    m_playerOffers.find(guid) != m_playerOffers.end() || !HasInstance(queued->second.instances, instance) ||
                    !CanQueuedPlayersGroup(seed->second, queued->second) ||
                    (ownSideOnly && SideOf(queued->second) != SideOf(seed->second)) ||
                    // The seed alone doesn't settle it: a player of each side may match, but no bot matches both.
                    !std::all_of(selected.begin(), selected.end(), [&](ObjectGuid const& other)
                        { return CanQueuedPlayersGroup(m_queue.find(other)->second, queued->second); }))
                {
                    blockFits = false;
                    break;
                }

                Group const* const ownParty = PartyOf(guid);
                if (!LFTOfferRules::FitsParty(blockParty, ownParty) || (ownParty && !IsWholeParty(ownParty,
                        [&block](ObjectGuid const& member) { return std::find(block.begin(), block.end(), member) != block.end(); })))
                {
                    blockFits = false;
                    break;
                }
                if (ownParty)
                    blockParty = ownParty;

                uint8 role = PickRole(queued->second.roleMask, blockTanks, blockHealers, blockDamage);
                if (!role)
                {
                    blockFits = false;
                    break;
                }

                blockRoles[guid] = role;
                if (role == LFT_ROLE_TANK)
                    ++blockTanks;
                else if (role == LFT_ROLE_HEALER)
                    ++blockHealers;
                else if (role == LFT_ROLE_DAMAGE)
                    ++blockDamage;
            }

            if (!blockFits || blockRoles.empty() || selected.size() + blockRoles.size() > 5)
                continue;

            for (std::map<ObjectGuid, uint8>::const_iterator roleItr = blockRoles.begin(); roleItr != blockRoles.end(); ++roleItr)
            {
                selected.insert(roleItr->first);
                selectedRoles[roleItr->first] = roleItr->second;
            }

            tanks = blockTanks;
            healers = blockHealers;
            damage = blockDamage;
            party = blockParty;
        }

        if (tanks == 1 && healers == 1 && damage == 3 && selectedRoles.size() == 5)
        {
            foundOffer = true;
            break;
        }
    }

    if (!foundOffer)
        return false;

    Offer offer;
    offer.id = m_nextOfferId++;
    offer.instance = instance;
    offer.roles = selectedRoles;
    for (std::pair<ObjectGuid const, uint8> const& entry : selectedRoles)
        if (Group const* const party = PartyOf(entry.first))
            offer.partyId = party->GetId();
    offer.timer = LFT_OFFER_TIMEOUT;
    m_offers[offer.id] = offer;

    for (std::map<ObjectGuid, uint8>::const_iterator itr = selectedRoles.begin(); itr != selectedRoles.end(); ++itr)
    {
        m_queue[itr->first].assignedRole = itr->second;
        m_signedUpRole[itr->first] = itr->second;
        m_playerOffers[itr->first] = offer.id;
        if (Player* player = GetPlayer(itr->first))
        {
            std::string role = itr->second == LFT_ROLE_TANK ? "t" : itr->second == LFT_ROLE_HEALER ? "h" : "d";
            Send(player, "S2C_UPDATE_QUEUE_STATUS;pending_offer");
            Send(player, "S2C_OFFER_NEW;" + instance + ";" + role);
            Send(player, "S2C_OFFER_UPDATE_COUNT;0:0:0");
        }
    }

    return true;
}

bool LFTManager::CompleteOffer(uint32 offerId)
{
    OffersMap::iterator offerItr = m_offers.find(offerId);
    if (offerItr == m_offers.end())
        return false;

    Offer offer = offerItr->second;

    // The party that was in the offer from the start takes the others in; without one the tank leads the new group.
    Group* group = nullptr;
    ObjectGuid leaderGuid = offer.roles.begin()->first;
    for (std::pair<ObjectGuid const, uint8> const& entry : offer.roles)
    {
        if (entry.second == LFT_ROLE_TANK)
            leaderGuid = entry.first;
        Group* const own = offer.partyId && !group ? PartyOf(entry.first) : nullptr;
        if (own && own->GetId() == offer.partyId)
            group = own;
    }
    if (group)
        leaderGuid = group->GetLeaderGuid();

    // It took somebody in since, or became a raid: everybody keeps the place, and it gets no offer until it is whole again.
    if (group && !IsWholeParty(group, [&offer](ObjectGuid const& guid) { return offer.roles.count(guid) != 0; }))
    {
        CancelOffer(offerId, true, ObjectGuid(), true);
        return false;
    }

    // Everybody is checked before anybody is added, so a refusal leaves no half-made group. Who can't join leaves the queue,
    // the others keep their place.
    Player* leader = GetPlayer(leaderGuid);
    ObjectGuid blocker;
    for (std::pair<ObjectGuid const, uint8> const& entry : offer.roles)
    {
        Player* player = GetPlayer(entry.first);
        if (!(group && group->IsMember(entry.first)) && (!player || player->GetGroup()))
            blocker = entry.first;
    }
    for (std::pair<ObjectGuid const, uint8> const& entry : offer.roles)
    {
        if (blocker.IsEmpty() && leader && entry.first != leaderGuid && !(group && group->IsMember(entry.first)) &&
            !CanPlayersGroup(leader, GetPlayer(entry.first)))
            blocker = entry.first;
    }
    if (!blocker.IsEmpty())
    {
        CancelOffer(offerId, true, blocker, true);
        return false;
    }

    for (std::pair<ObjectGuid const, uint8> const& entry : offer.roles)
    {
        if (group && group->IsMember(entry.first))
            continue; // also one between two maps, whom AddPlayerToGroup would refuse
        if (!AddPlayerToGroup(group, leaderGuid, entry.first))
        {
            CancelOffer(offerId, true, entry.first, true);
            return false;
        }
    }

    for (std::map<ObjectGuid, uint8>::const_iterator itr = offer.roles.begin(); itr != offer.roles.end(); ++itr)
    {
        m_queue.erase(itr->first);
        m_playerOffers.erase(itr->first);
        if (Player* player = GetPlayer(itr->first))
            Send(player, "S2C_OFFER_COMPLETE");
    }

    m_offers.erase(offerId);
    return true;
}

Group* LFTManager::PartyOf(ObjectGuid const& guid) const
{
    Player* player = sObjectAccessor.FindPlayerNotInWorld(guid);
    return player ? player->GetGroup() : nullptr;
}

bool LFTManager::IsWholeParty(Group const* group, std::function<bool(ObjectGuid const&)> const& isIn) const
{
    return LFTOfferRules::IsWhole(group->isRaidGroup() || group->isBGGroup(), group->GetMemberSlots(),
        [&isIn](Group::MemberSlot const& slot) { return isIn(slot.guid); });
}

bool LFTManager::AddPlayerToGroup(Group*& group, ObjectGuid const& leaderGuid, ObjectGuid const& memberGuid)
{
    Player* member = GetPlayer(memberGuid);
    if (!member)
        return false;

    if (!group)
    {
        Player* leader = GetPlayer(leaderGuid);
        if (!leader)
            return false;

        group = leader->GetGroup();
        if (!group)
        {
            group = new Group;
            if (!group->Create(leader->GetObjectGuid(), leader->GetName()))
            {
                delete group;
                group = nullptr;
                return false;
            }
            sObjectMgr.AddGroup(group);
        }
    }

    if (group->IsMember(memberGuid))
        return true;

    if (member->GetGroup() && member->GetGroup() != group)
        return false;

    Player* leader = GetPlayer(leaderGuid);
    if (leader && !CanPlayersGroup(leader, member))
        return false;

    if (group->IsFull())
        return false;

    return group->AddMember(memberGuid, member->GetName(), GROUP_LFG);
}

uint32 LFTManager::SideOf(QueuedPlayer const& queued) const
{
    // Its leader now: the lead may have passed on since they queued.
    Group const* const party = PartyOf(queued.guid);
    QueueMap::const_iterator leader = party ? m_queue.find(party->GetLeaderGuid()) : m_queue.end();
    return LFTOfferRules::SideOf(queued.team, leader != m_queue.end() ? leader->second.team : 0);
}

bool LFTManager::CanQueuedPlayersGroup(QueuedPlayer const& seed, QueuedPlayer const& candidate) const
{
    Player* seedPlayer = GetPlayer(seed.guid);
    Player* candidatePlayer = GetPlayer(candidate.guid);
    // One that is not in the world counts as a bot: nobody knows.
    auto const entry = [this](QueuedPlayer const& queued, Player* player)
    {
        LFTOfferRules::Entry e;
        Group const* const party = PartyOf(queued.guid);
        e.party = (party ? party->GetLeaderGuid() : queued.guid).GetRawValue();
        e.team = queued.team;
        e.side = SideOf(queued);
        e.real = player && player->GetSession()->HasNetworkTransport();
        return e;
    };
    if (!LFTOfferRules::MayMatch(entry(seed, seedPlayer), entry(candidate, candidatePlayer),
        sWorld.getConfig(CONFIG_BOOL_ALLOW_TWO_SIDE_INTERACTION_GROUP)))
        return false;

    if (seedPlayer && candidatePlayer)
        return CanPlayersGroup(seedPlayer, candidatePlayer, true); // the sides are settled above

    return seed.isHardcore == candidate.isHardcore;
}

std::vector<ObjectGuid> LFTManager::GetPartyMembers(Player* leader) const
{
    std::vector<ObjectGuid> members;
    if (!leader)
        return members;

    Group* group = leader->GetGroup();
    if (!group)
    {
        members.push_back(leader->GetObjectGuid());
        return members;
    }

    for (Group::MemberSlot const& slot : group->GetMemberSlots())
    {
        if (GetPlayer(slot.guid))
            members.push_back(slot.guid);
    }

    return members;
}

std::vector<ObjectGuid> LFTManager::GetQueueOrder() const
{
    std::vector<ObjectGuid> order;
    order.reserve(m_queue.size());

    for (QueueMap::const_iterator itr = m_queue.begin(); itr != m_queue.end(); ++itr)
        order.push_back(itr->first);

    std::sort(order.begin(), order.end(), [this](ObjectGuid const& leftGuid, ObjectGuid const& rightGuid)
    {
        QueueMap::const_iterator left = m_queue.find(leftGuid);
        QueueMap::const_iterator right = m_queue.find(rightGuid);
        if (left == m_queue.end() || right == m_queue.end())
            return leftGuid < rightGuid;

        if (left->second.queueOrder != right->second.queueOrder)
            return left->second.queueOrder < right->second.queueOrder;

        return leftGuid < rightGuid;
    });

    return order;
}

std::vector<std::string> LFTManager::GetSharedInstances(std::vector<std::string> const& requested) const
{
    std::vector<std::string> instances;
    for (std::string const& instance : requested)
    {
        if (!instance.empty() && !HasString(instances, instance))
            instances.push_back(instance);
    }

    return instances;
}

uint8 LFTManager::ParseRoleMask(std::string const& roles) const
{
    uint8 mask = 0;
    for (char role : roles)
    {
        if (role == 't' || role == 'T')
            mask |= LFT_ROLE_TANK;
        else if (role == 'h' || role == 'H')
            mask |= LFT_ROLE_HEALER;
        else if (role == 'd' || role == 'D')
            mask |= LFT_ROLE_DAMAGE;
    }

    return mask;
}

std::string LFTManager::JoinStrings(std::vector<std::string> const& values, char delimiter) const
{
    std::string joined;
    for (std::string const& value : values)
    {
        if (!joined.empty())
            joined += delimiter;
        joined += value;
    }

    return joined;
}

uint8 LFTManager::AllowedRoleMask(Player const* player) const
{
    if (!player)
        return 0;

    switch (player->GetClass())
    {
        case CLASS_DRUID:   return LFT_ROLE_TANK | LFT_ROLE_HEALER | LFT_ROLE_DAMAGE;
        case CLASS_HUNTER:  return LFT_ROLE_DAMAGE;
        case CLASS_MAGE:    return LFT_ROLE_DAMAGE;
        case CLASS_PALADIN: return LFT_ROLE_TANK | LFT_ROLE_HEALER | LFT_ROLE_DAMAGE;
        case CLASS_PRIEST:  return LFT_ROLE_HEALER | LFT_ROLE_DAMAGE;
        case CLASS_ROGUE:   return LFT_ROLE_DAMAGE;
        case CLASS_SHAMAN:  return LFT_ROLE_TANK | LFT_ROLE_HEALER | LFT_ROLE_DAMAGE;
        case CLASS_WARLOCK: return LFT_ROLE_DAMAGE;
        case CLASS_WARRIOR: return LFT_ROLE_TANK | LFT_ROLE_DAMAGE;
        default:            return 0;
    }
}

void LFTManager::CleanupPlayer(ObjectGuid const& guid)
{
    m_queue.erase(guid);

    std::map<ObjectGuid, uint32>::iterator offerItr = m_playerOffers.find(guid);
    if (offerItr != m_playerOffers.end())
        CancelOffer(offerItr->second, true, guid, true);

    for (RolecheckMap::iterator itr = m_rolechecks.begin(); itr != m_rolechecks.end();)
    {
        if (std::find(itr->second.members.begin(), itr->second.members.end(), guid) != itr->second.members.end())
        {
            RolecheckMap::iterator removed = itr++;
            CancelRolecheck(removed);
            continue;
        }

        ++itr;
    }

}

// Generic module API. World-thread only. Reuses native queue/rolecheck/offers/groups
// and addon packet behavior (SendQueueJoined/SendQueueLeft/TryMakeOffers).
// Validates instances and role (AllowedRoleMask, native class mask); native grouping
// constraints are team (a bot never joins the other side), hardcore and group formation (see CanQueuedPlayersGroup/
// CanPlayersGroup); level is not compared by the core and remains caller/instance
// policy. Grouped callers enter native rolecheck requiring per-member responses;
// the leader's roleMask is only initial validation. Solo enqueues directly and is
// the expected module use case.
bool LFTManager::QueuePlayer(Player* player, std::vector<std::string> const& instances, uint8 roleMask)
{
    if (!player || !player->IsInWorld())
        return false;

    if (player->GetGroup() && player->GetGroup()->isRaidGroup())
        return false;

    if (player->GetGroup() && !player->GetGroup()->IsLeader(player->GetObjectGuid()))
        return false;

    std::vector<std::string> valid = GetSharedInstances(instances);
    uint8 effective = roleMask & AllowedRoleMask(player);
    if (valid.empty() || !effective)
        return false;

    ObjectGuid guid = player->GetObjectGuid();
    CleanupPlayer(guid);

    // Grouped players go through the native rolecheck so each member can pick a role.
    // Solo participants enqueue directly without a roundtrip.
    if (player->GetGroup())
    {
        StartRolecheck(player, valid);
        return true;
    }

    EnqueuePlayer(player, guid, valid, effective);
    TryMakeOffers();
    return true;
}

bool LFTManager::LeaveQueue(Player* player)
{
    if (!player)
        return false;
    return LeaveQueue(player->GetObjectGuid());
}

bool LFTManager::LeaveQueue(ObjectGuid const& guid)
{
    for (RolecheckMap::iterator itr = m_rolechecks.begin(); itr != m_rolechecks.end(); ++itr)
    {
        if (std::find(itr->second.members.begin(), itr->second.members.end(), guid) != itr->second.members.end())
        {
            CancelRolecheck(itr);
            return true;
        }
    }

    std::map<ObjectGuid, uint32>::iterator offerItr = m_playerOffers.find(guid);
    if (offerItr != m_playerOffers.end())
    {
        CancelOffer(offerItr->second, true, guid, true);
        TryMakeOffers();
        return true;
    }

    QueueMap::iterator queueItr = m_queue.find(guid);
    if (queueItr == m_queue.end())
        return false;

    ObjectGuid leaderGuid = queueItr->second.queueLeaderGuid.IsEmpty() ? guid : queueItr->second.queueLeaderGuid;
    std::vector<ObjectGuid> toRemove;
    for (QueueMap::const_iterator itr = m_queue.begin(); itr != m_queue.end(); ++itr)
    {
        ObjectGuid itrLeader = itr->second.queueLeaderGuid.IsEmpty() ? itr->first : itr->second.queueLeaderGuid;
        if (itrLeader == leaderGuid)
            toRemove.push_back(itr->first);
    }

    for (ObjectGuid const& removeGuid : toRemove)
    {
        QueueMap::iterator it = m_queue.find(removeGuid);
        if (it != m_queue.end())
        {
            std::string name = it->second.name;
            m_queue.erase(it);
            SendQueueLeft(removeGuid, name);
        }
    }

    return true;
}

bool LFTManager::IsQueued(ObjectGuid const& guid) const
{
    return m_queue.find(guid) != m_queue.end();
}

bool LFTManager::IsInOffer(ObjectGuid const& guid) const
{
    return m_playerOffers.find(guid) != m_playerOffers.end();
}

bool LFTManager::AcceptOffer(Player* player)
{
    if (!player)
        return false;
    return AcceptOffer(player->GetObjectGuid());
}

bool LFTManager::AcceptOffer(ObjectGuid const& guid)
{
    if (guid.IsEmpty())
        return false;
    Player* player = GetPlayer(guid);
    if (!player)
        return false;
    if (!IsInOffer(guid))
        return false;
    // Reuse native handler: validates m_playerOffers/m_offers, updates accepted,
    // broadcasts S2C_OFFER_UPDATE_COUNT, and completes the offer when full.
    // Preserves timers, cancellation/requeue, packets, private state, addon behavior.
    HandleOfferAccept(player);
    return true;
}

std::vector<LFTManager::QueuedInfo> LFTManager::GetQueuedPlayers() const
{
    std::vector<QueuedInfo> out;
    out.reserve(m_queue.size());
    for (QueueMap::const_iterator itr = m_queue.begin(); itr != m_queue.end(); ++itr)
    {
        QueuedInfo info;
        info.guid = itr->second.guid;
        info.name = itr->second.name;
        info.className = itr->second.className;
        info.level = itr->second.level;
        info.team = itr->second.team;
        info.isHardcore = itr->second.isHardcore;
        info.instances = itr->second.instances;
        info.roleMask = itr->second.roleMask;
        info.assignedRole = itr->second.assignedRole;
        info.joinTime = itr->second.joinTime;
        out.push_back(std::move(info));
    }
    return out;
}
