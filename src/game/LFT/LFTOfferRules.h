#ifndef MANGOS_LFTOFFERRULES_H
#define MANGOS_LFTOFFERRULES_H

// Who may be in one offer of the dungeon finder. No game types, so tools/lft_offer_rules tests it alone.
namespace LFTOfferRules
{
    // The side a queued player counts for: a party of both sides counts as its leader's. leaderTeam 0: no party, or the leader is not queued.
    inline unsigned SideOf(unsigned ownTeam, unsigned leaderTeam) { return leaderTeam ? leaderTeam : ownTeam; }

    struct Entry
    {
        unsigned long long party = 0; // the guid of its party's leader now, or its own
        unsigned team = 0;
        unsigned side = 0; // SideOf
        bool real = false; // a player, no bot
    };

    // A bot only joins its own side: the leader's, for a party of both sides. Two real players may mix where the server allows it.
    inline bool MayMatch(Entry const& a, Entry const& b, bool serverMixesSides)
    {
        if (a.team != b.team && !serverMixesSides)
            return false;
        return a.party == b.party || a.side == b.side || (a.real && b.real);
    }

    // An offer has room for one party that exists already: a player can't be moved out of a second one. Null: none.
    inline bool FitsParty(void const* offerParty, void const* ownParty)
    {
        return !offerParty || !ownParty || offerParty == ownParty;
    }

    // And only for a whole one: a member who is not in the offer would take a seat too, so the offer could never complete.
    template <typename Members, typename IsIn>
    inline bool IsWhole(bool raidOrBattleground, Members const& members, IsIn const& isIn)
    {
        if (raidOrBattleground)
            return false;
        for (auto const& member : members)
            if (!isIn(member))
                return false;
        return true;
    }
}

#endif
