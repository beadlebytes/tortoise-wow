/*
 * What the event modules (mod-world-events, mod-custom-events) have in common:
 * who helped, the reward, quest credit, calls to a zone, the list of events
 * that are running now, and the request for bots to come and help.
 *
 * Header only, on purpose: include it in the event modules and in the few
 * scripts that take their signal, never in a header that much of the core
 * includes. It reads no config; every number comes from the caller.
 *
 * Threads: everything that takes a Map, Player or Creature belongs in that
 * map's own update (AllMapScript::OnMapUpdate). RunningEvents and HelpRequests
 * may be used from any thread; each has its own lock and hands out copies.
 *
 * Static build only: as separate DLLs every module would get its own lists.
 *
 * With WORLD_EVENT_RULES_ONLY defined only the plain rules and the list are
 * left, without server types, so they can be tested without a server.
 */

#ifndef MANGOS_WORLD_EVENT_SHARED_H
#define MANGOS_WORLD_EVENT_SHARED_H

// Lets other modules ask whether this core has the file.
#define TORTOISE_WORLD_EVENT_SHARED 1

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace WorldEventShared
{
    // CreatureAI::OnScriptEventHappened(SCRIPT_EVENT_TIMED_EVENT, start or stop, nullptr)
    enum ScriptSignal : std::uint32_t
    {
        SCRIPT_EVENT_TIMED_EVENT = 5740001,

        TIMED_EVENT_STOP  = 0,
        TIMED_EVENT_START = 1
    };

    // ---- Rules -----------------------------------------------------------

    // Time near the event that counts as helping: the setting, or a third of
    // an event that was shorter than three times that.
    inline std::uint32_t NeededNearMs(std::uint32_t eventMs, std::uint32_t secondsNear)
    {
        return std::min<std::uint32_t>(secondsNear * 1000, eventMs / 3);
    }

    struct Reward
    {
        std::uint32_t xp = 0;
        std::uint32_t copper = 0;
    };

    // share: 1 for a win, less for a loss.
    inline Reward RewardFor(std::uint32_t level, std::uint32_t levelCap, std::uint32_t killsWorthOfXp,
        std::uint32_t copperPerLevel, float share)
    {
        std::uint32_t const counted = std::min(level, levelCap);
        share = std::max(0.0f, share);

        Reward reward;
        reward.xp = std::uint32_t(float(killsWorthOfXp * (45 + 5 * counted)) * share + 0.5f);
        reward.copper = std::uint32_t(float(copperPerLevel * counted) * share + 0.5f);
        return reward;
    }

    // ---- Events that are running now ---------------------------------------

    struct RunningEvent
    {
        std::string module;
        std::string row;
        std::uint32_t mapId = 0;
        std::uint32_t zoneId = 0;
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
        float radius = 0.0f;
        std::time_t end = 0;        // past this time the entry no longer counts
    };

    struct StartLimits
    {
        std::uint32_t inZone = 2;               // both modules together
        std::uint32_t ofModuleInZone = 1;
        float distanceToOtherModule = 200.0f;
    };

    class RunningEvents
    {
        public:
            // Adds the event if the limits allow it, in one step: two maps can't
            // both get a yes. An entry of the same module and row is replaced.
            bool TryStart(RunningEvent const& wanted, StartLimits const& limits, std::time_t now)
            {
                std::lock_guard<std::mutex> guard(m_lock);

                std::uint32_t inZone = 0;
                std::uint32_t ofModule = 0;
                for (RunningEvent const& event : m_events)
                {
                    if (event.end <= now || event.mapId != wanted.mapId || IsSame(event, wanted))
                        continue;

                    bool const sameModule = event.module == wanted.module;
                    if (event.zoneId == wanted.zoneId)
                    {
                        ++inZone;
                        if (sameModule)
                            ++ofModule;
                    }

                    float const dx = event.x - wanted.x;
                    float const dy = event.y - wanted.y;
                    if (!sameModule && dx * dx + dy * dy < limits.distanceToOtherModule * limits.distanceToOtherModule)
                        return false;
                }

                if (inZone >= limits.inZone || ofModule >= limits.ofModuleInZone)
                    return false;

                Replace(wanted, now);
                return true;
            }

            // For an event that has its place already: a new end, another radius.
            void Update(RunningEvent const& event, std::time_t now)
            {
                std::lock_guard<std::mutex> guard(m_lock);
                Replace(event, now);
            }

            void Remove(std::string const& module, std::string const& row)
            {
                std::lock_guard<std::mutex> guard(m_lock);
                m_events.erase(std::remove_if(m_events.begin(), m_events.end(), [&](RunningEvent const& old)
                {
                    return old.module == module && old.row == row;
                }), m_events.end());
            }

            std::vector<RunningEvent> Copy(std::time_t now) const
            {
                std::lock_guard<std::mutex> guard(m_lock);
                std::vector<RunningEvent> running;
                for (RunningEvent const& event : m_events)
                    if (event.end > now)
                        running.push_back(event);
                return running;
            }

        private:
            static bool IsSame(RunningEvent const& one, RunningEvent const& other)
            {
                return one.module == other.module && one.row == other.row;
            }

            void Replace(RunningEvent const& event, std::time_t now)
            {
                m_events.erase(std::remove_if(m_events.begin(), m_events.end(), [&](RunningEvent const& old)
                {
                    return old.end <= now || IsSame(old, event);
                }), m_events.end());
                m_events.push_back(event);
            }

            mutable std::mutex m_lock;
            std::vector<RunningEvent> m_events;
    };

    inline RunningEvents& Running()
    {
        static RunningEvents running;
        return running;
    }

    // ---- Bots that come and help ---------------------------------------------

    enum class HelpSide { Alliance, Horde };

    enum class HelpState
    {
        Asked,      // helpers gather
        Running     // the fight may begin
    };                  // over = the request is gone

    struct Spot
    {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
    };

    // Written by the event module, about once a second while it stands.
    struct HelpRequest
    {
        std::string module;
        std::string row;
        std::uint32_t number = 0;           // from NextNumber(), a new one for each turn of the row
        std::uint32_t mapId = 0;
        std::uint32_t zoneId = 0;
        Spot place;                         // moves with a boss that walks
        Spot gather;                        // where helpers wait
        HelpSide side = HelpSide::Alliance;
        std::uint32_t levelFrom = 0;
        std::uint32_t levelTo = 0;
        std::uint32_t wanted = 0;
        std::uint32_t atLeast = 0;
        std::time_t start = 0;              // planned, then the real one
        std::time_t end = 0;                // past this time it counts as over
        HelpState state = HelpState::Asked;
        std::vector<std::uint64_t> enemies; // raw guids; empty until they are there
        bool playerNear = false;            // a real player within 100 yd of the place
    };

    // Written by the bot module.
    struct HelpAnswer
    {
        std::uint32_t coming = 0;           // said yes
        std::uint32_t there = 0;            // of those, alive within 60 yd of the gather point or the place
    };

    class HelpRequests
    {
        public:
            // ---- Event module

            std::uint32_t NextNumber()
            {
                std::lock_guard<std::mutex> guard(m_lock);
                return ++m_lastNumber;
            }

            // Adds the request or brings it up to date. A new number drops the
            // answer to the old one.
            void Put(HelpRequest const& request)
            {
                std::lock_guard<std::mutex> guard(m_lock);
                for (Entry& entry : m_entries)
                {
                    if (entry.request.module != request.module || entry.request.row != request.row)
                        continue;
                    if (entry.request.number != request.number)
                        entry.answer = HelpAnswer();
                    entry.request = request;
                    return;
                }
                m_entries.push_back({ request, HelpAnswer() });
            }

            void Remove(std::string const& module, std::string const& row)
            {
                std::lock_guard<std::mutex> guard(m_lock);
                m_entries.erase(std::remove_if(m_entries.begin(), m_entries.end(), [&](Entry const& entry)
                {
                    return entry.request.module == module && entry.request.row == row;
                }), m_entries.end());
            }

            // Zero without an answer, and while nobody listens.
            HelpAnswer AnswerTo(std::uint32_t number, std::time_t now) const
            {
                std::lock_guard<std::mutex> guard(m_lock);
                if (IsHeard(now))
                    for (Entry const& entry : m_entries)
                        if (entry.request.number == number)
                            return entry.answer;
                return HelpAnswer();
            }

            bool IsListening(std::time_t now) const
            {
                std::lock_guard<std::mutex> guard(m_lock);
                return IsHeard(now);
            }

            // ---- Bot module

            // About once a second while its switch is on: says that somebody
            // listens, and gives the requests that are not over.
            std::vector<HelpRequest> Listen(std::time_t now)
            {
                std::lock_guard<std::mutex> guard(m_lock);
                m_heard = now;
                std::vector<HelpRequest> requests;
                for (Entry const& entry : m_entries)
                    if (entry.request.end > now)
                        requests.push_back(entry.request);
                return requests;
            }

            // An answer to a turn that is over goes nowhere.
            void Answer(std::uint32_t number, HelpAnswer const& answer)
            {
                std::lock_guard<std::mutex> guard(m_lock);
                for (Entry& entry : m_entries)
                    if (entry.request.number == number)
                        entry.answer = answer;
            }

        private:
            struct Entry
            {
                HelpRequest request;
                HelpAnswer answer;
            };

            static constexpr std::time_t HEARD_SECONDS = 5;

            bool IsHeard(std::time_t now) const { return m_heard && now <= m_heard + HEARD_SECONDS; }

            mutable std::mutex m_lock;
            std::vector<Entry> m_entries;
            std::uint32_t m_lastNumber = 0;
            std::time_t m_heard = 0;
    };

    inline HelpRequests& Help()
    {
        static HelpRequests requests;
        return requests;
    }
}

#ifndef WORLD_EVENT_RULES_ONLY

#include "Chat.h"
#include "Creature.h"
#include "Map.h"
#include "ObjectGuid.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "WorldPacket.h"
#include "WorldSession.h"

namespace WorldEventShared
{
    // ---- Players -------------------------------------------------------------

    // Without a bot module everybody is real.
    inline bool IsRealPlayer(Player* player)
    {
        return player && !sScriptMgr.IsBotManaged(player);
    }

    inline std::vector<Player*> RealPlayersInZone(Map* map, uint32 zoneId, uint32 minLevel = 0)
    {
        std::vector<Player*> players;
        for (auto const& ref : map->GetPlayers())
        {
            Player* player = ref.getSource();
            // Zone first: it leaves few to ask the bot module about.
            if (player && player->IsInWorld() && player->GetCachedZoneId() == zoneId &&
                player->GetLevel() >= minLevel && IsRealPlayer(player))
                players.push_back(player);
        }
        return players;
    }

    // ---- Calls ---------------------------------------------------------------

    // Yell of a creature to one player, however far away. The creature need not
    // be loaded: then the name comes from its template and the guid stays empty.
    inline void SendYellTo(Player* player, uint32 speakerEntry, std::string const& text, ObjectGuid speakerGuid = ObjectGuid())
    {
        CreatureInfo const* speaker = sObjectMgr.GetCreatureTemplate(speakerEntry);
        if (!player || !player->GetSession() || !speaker || text.empty())
            return;

        WorldPacket data;
        ChatHandler::BuildChatPacket(data, CHAT_MSG_MONSTER_YELL, text, LANG_UNIVERSAL, CHAT_TAG_NONE,
            speakerGuid, speaker->name.c_str());
        player->GetSession()->SendPacket(&data);
    }

    // To all real players of the zone. Returns who heard it.
    inline std::vector<ObjectGuid> SendZoneYell(Map* map, uint32 zoneId, uint32 speakerEntry, std::string const& text,
        ObjectGuid speakerGuid = ObjectGuid())
    {
        std::vector<ObjectGuid> heard;
        for (Player* player : RealPlayersInZone(map, zoneId))
        {
            SendYellTo(player, speakerEntry, text, speakerGuid);
            heard.push_back(player->GetObjectGuid());
        }
        return heard;
    }

    // ---- Who helped ------------------------------------------------------------

    struct Place
    {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
        float radius = 0.0f;
    };

    struct NearNow
    {
        uint32 real = 0;
        uint32 bots = 0;
    };

    // Counted by character, so logging out and in again keeps the time.
    // One per event; belongs to the map update that drives the event.
    class Helpers
    {
        public:
            // Call it regularly with the time since the last call. The places
            // may be different ones each time. Near one of them is enough.
            NearNow Look(Map* map, std::vector<Place> const& places, uint32 diffMs)
            {
                NearNow now;
                for (auto const& ref : map->GetPlayers())
                {
                    Player* player = ref.getSource();
                    if (!player || !player->IsInWorld() || !player->IsAlive())
                        continue;

                    bool const isNear = std::any_of(places.begin(), places.end(), [&](Place const& place)
                    {
                        return player->IsWithinDist3d(place.x, place.y, place.z, place.radius);
                    });
                    if (!isNear)
                        continue;

                    if (IsRealPlayer(player))
                    {
                        ++now.real;
                        m_nearMs[player->GetObjectGuid()] += diffMs;
                    }
                    else
                        ++now.bots;
                }
                return now;
            }

            // Lost and "nobody came" are told apart by this.
            bool AnyoneNearFor(uint32 ms) const
            {
                return std::any_of(m_nearMs.begin(), m_nearMs.end(), [ms](auto const& entry) { return entry.second >= ms; });
            }

            // Hands out everyone who helped and forgets them, so an event can't
            // pay twice.
            std::vector<ObjectGuid> Take(uint32 neededMs)
            {
                std::vector<ObjectGuid> helped;
                for (auto const& entry : m_nearMs)
                    if (entry.second && entry.second >= neededMs)
                        helped.push_back(entry.first);
                m_nearMs.clear();
                return helped;
            }

            uint32 RealPlayers() const { return uint32(m_nearMs.size()); }

            void Clear() { m_nearMs.clear(); }

        private:
            std::map<ObjectGuid, uint32> m_nearMs;
    };

    // ---- Reward ----------------------------------------------------------------

    enum class PayResult { Paid, Waiting, Gone };

    // Pays who is alive; for the dead it waits. One per map: each module keeps
    // its own and calls Update from that map's update.
    class Rewards
    {
        public:
            PayResult Pay(Map* map, ObjectGuid guid, Reward const& reward, std::time_t now, uint32 waitSeconds)
            {
                Player* player = map->GetPlayer(guid);
                if (!player)
                    return PayResult::Gone;

                if (player->IsAlive())
                {
                    Give(player, reward);
                    return PayResult::Paid;
                }

                m_waiting.push_back({ guid, reward, now + std::time_t(waitSeconds) });
                return PayResult::Waiting;
            }

            // Returns how many were paid now.
            uint32 Update(Map* map, std::time_t now)
            {
                if (m_waiting.empty())
                    return 0;

                uint32 paid = 0;
                std::vector<Entry> const waiting = std::move(m_waiting);
                m_waiting.clear();
                for (Entry const& entry : waiting)
                {
                    if (entry.until < now)
                        continue;

                    Player* player = map->GetPlayer(entry.guid);
                    if (player && player->IsAlive())
                    {
                        Give(player, entry.reward);
                        ++paid;
                    }
                    else
                        m_waiting.push_back(entry);
                }
                return paid;
            }

            void Clear() { m_waiting.clear(); }

        private:
            struct Entry
            {
                ObjectGuid guid;
                Reward reward;
                std::time_t until;
            };

            static void Give(Player* player, Reward const& reward)
            {
                if (reward.copper)
                {
                    player->LogModifyMoney(int32(reward.copper), "WorldEvent");

                    // The client prints its own money line from this.
                    WorldPacket data(SMSG_LOOT_MONEY_NOTIFY, 4);
                    data << uint32(reward.copper);
                    player->GetSession()->SendPacket(&data);
                }

                player->GiveXP(reward.xp, nullptr);
            }

            std::vector<Entry> m_waiting;
    };

    // ---- Quest credit ------------------------------------------------------------

    // One at a time, only while a quest still asks for it. Bags full: it stops.
    inline uint32 GiveQuestItem(Player* player, uint32 itemId, uint32 count = 1)
    {
        uint32 given = 0;
        while (given < count && player->HasQuestForItem(itemId))
        {
            ItemPosCountVec dest;
            if (player->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, itemId, 1) != EQUIP_ERR_OK)
                break;

            Item* item = player->StoreNewItem(dest, itemId, true);
            if (!item)
                break;

            player->SendNewItem(item, 1, true, false);
            ++given;
        }
        return given;
    }

    // A bot has the right to the boss, and a real player near him is fighting
    // him too: it goes to the player, so the core's own loot and quest credit
    // work. A player who already has it, or whose group has it, keeps it.
    // Returns the player who got it.
    inline Player* GiveBossToPlayer(Creature* boss, float nearDistance)
    {
        if (!boss->IsAlive() || !boss->HasLootRecipient() || IsRealPlayer(boss->GetOriginalLootRecipient()))
            return nullptr;

        Player* fighter = nullptr;
        for (auto const& ref : boss->GetMap()->GetPlayers())
        {
            Player* player = ref.getSource();
            if (!player || !player->IsInWorld() || !player->IsAlive() ||
                !player->IsWithinDistInMap(boss, nearDistance) || !IsRealPlayer(player))
                continue;
            if (boss->IsTappedBy(player))
                return nullptr;
            if (!fighter && boss->GetThreatManager().getThreat(player) > 0.0f)
                fighter = player;
        }

        if (fighter)
        {
            boss->SetLootRecipient(nullptr);
            boss->SetLootRecipient(fighter);
        }
        return fighter;
    }

    // For helpers who have no right to the kill themselves; the core has
    // already credited those who do.
    inline bool GiveKillCredit(Player* player, Creature const* killed)
    {
        if (killed->IsTappedBy(player))
            return false;

        player->KilledMonsterCredit(killed->GetEntry(), killed->GetObjectGuid());
        return true;
    }
}

#endif // WORLD_EVENT_RULES_ONLY
#endif // MANGOS_WORLD_EVENT_SHARED_H
