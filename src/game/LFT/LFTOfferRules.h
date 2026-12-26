#ifndef MANGOS_LFTOFFERRULES_H
#define MANGOS_LFTOFFERRULES_H

// Who may be in one offer of the dungeon finder. No game types, so tools/lft_offer_rules tests it alone.
namespace LFTOfferRules
{
    // An offer has room for one party that exists already: a player can't be moved out of a second one. Null: none.
    inline bool FitsParty(void const* offerParty, void const* ownParty)
    {
        return !offerParty || !ownParty || offerParty == ownParty;
    }
}

#endif
