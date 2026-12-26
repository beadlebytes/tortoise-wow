#ifndef MANGOSSERVER_HIDDENPATH_H
#define MANGOSSERVER_HIDDENPATH_H

#include <atomic>

class Unit;

namespace Movement
{
    // What is about to be sent to the players around a unit that moves on a server path.
    enum class PathPart
    {
        Path, // a new path
        Stop, // the stop that ends one
        Rest  // the next points of a long path
    };

    // Asked before each of them, once the unit's own path is set up. True: players do not get it, and the one who asked for
    // that shows them the movement in another way. The server's path runs on as if it was sent.
    // origin: the name given to MoveSplineInit, a string literal.
    // Called on the thread that moves the unit, for creatures too, so it has to answer fast.
    typedef bool (*HidePathFn)(Unit const& unit, char const* origin, PathPart part);

    // Not set: every path is sent, as always. A module sets it.
    inline std::atomic<HidePathFn>& HidePathHook()
    {
        static std::atomic<HidePathFn> hook{nullptr};
        return hook;
    }

    inline bool IsPathHidden(Unit const& unit, char const* origin, PathPart part)
    {
        HidePathFn const hook = HidePathHook().load(std::memory_order_acquire);
        return hook && hook(unit, origin, part);
    }
}

#endif // MANGOSSERVER_HIDDENPATH_H
