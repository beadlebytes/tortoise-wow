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

/** \file
    \ingroup mangosd
*/

#include "WorldSocketMgr.h"
#include "Common.h"
#include "World.h"
#include "WorldRunnable.h"
#include "ScriptObjects.h"
#include "Timer.h"
#include "ObjectAccessor.h"
#include "MapManager.h"
#include "BattleGroundMgr.h"
#include "Master.h"
#include "PerfStats.h"
#include "Database/DatabaseEnv.h"
#include "PerformanceMonitor.h"

#ifdef ENABLE_ELUNA
#include "LuaEngine.h"
#endif
// Target server framerate is 1000/WORLD_SLEEP_CONST
#define WORLD_SLEEP_CONST 50

#ifdef _WIN32
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

namespace
{
    // The pause that fills a world tick up to WORLD_SLEEP_CONST.
    // On Windows a plain sleep ends on the system timer's next beat, and that timer beats
    // every 15.6 ms unless the process asks for more, which this server does not. A tick
    // that needed a 10 ms pause got one of 10 to 25 ms: measured 2026-12-14 with 1000 bots,
    // update 53 ms on average but 62 ms from tick to tick. A high-resolution waitable timer
    // (Windows 10 1803 and later) ends within about half a millisecond and changes nothing
    // for the rest of the process. Where it is missing the old sleep is used.
    void SleepRestOfTick(uint32 ms)
    {
#ifdef _WIN32
        static HANDLE const timer = CreateWaitableTimerExW(nullptr, nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (timer)
        {
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>(ms) * 10000; // relative, in 100 ns steps
            if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) &&
                WaitForSingleObject(timer, INFINITE) == WAIT_OBJECT_0)
                return;
        }
#endif
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
}

// Heartbeat for the World
void WorldRunnable::operator()()
{
    thread_name("World");
    // Init new SQL thread for the world database
    WorldDatabase.ThreadStart();                                // let thread do safe mySQL requests (one connection call enough)
    sWorld.InitResultQueue();

    Master::ArmAnticrash();
    uint32 anticrashRearmTimer = 0;

    // Aim for WORLD_SLEEP_CONST update times
    // If we update slower, update again immediately.
    // If we update faster, then slow down!
    uint32 prevTime = WorldTimer::getMSTime();
    uint32 currTime = 0u;
#ifdef ENABLE_ELUNA
    sWorld.SetElunaWorldThread();
    if (Eluna* eluna = sWorld.GetEluna())
        eluna->OnStartup();
#endif

    // While we have not World::m_stopEvent, update the world
    while (!World::IsStopped())
    {
        sPerfMonitor.FrameStart();
        sPerfMonitor.Tick.Begin();
        ++World::m_worldLoopCounter;

        currTime = WorldTimer::getMSTime();
        uint32 diff = WorldTimer::getMSTimeDiff(prevTime, currTime);

        sWorld.SetLastDiff(diff);

        // ANTICRASH
        if (sWorld.GetAnticrashRearmTimer())
        {
            anticrashRearmTimer = sWorld.GetAnticrashRearmTimer();
            sWorld.SetAnticrashRearmTimer(0);
        }
        if (anticrashRearmTimer)
        {
            if (anticrashRearmTimer <= diff)
            {
                anticrashRearmTimer = 0;
                Master::ArmAnticrash();
                sLog.outInfo("Anticrash rearmed");
            }
            else
                anticrashRearmTimer -= diff;
        }

        sWorld.Update(diff);
		sPerfMonitor.Tick.End();

        // diff is the actual time since last tick
        // updateTime is the actual time taken to update this round
        // aim for WORLD_SLEEP_CONST tickrate

        // Update at the target 1000/WORLD_SLEEP_CONST framerate
        // Previous implementation attempted to smooth diffs out, but did not
        // account properly for the spikes which using a constant causes.
        // If a smoothing filter is desired, consider a moving average
        // or other simple filter.
        uint32 updateTime = WorldTimer::getMSTimeDiffToNow(currTime);
        prevTime = currTime;

        sPerfMonitor.WorldSleep.Begin();
        if (updateTime < WORLD_SLEEP_CONST)
            SleepRestOfTick(WORLD_SLEEP_CONST - updateTime);
        sPerfMonitor.WorldSleep.End();

		sPerfMonitor.FrameEnd(diff);
    }

    sLog.outString("Shutting down world...");
#ifdef ENABLE_ELUNA
    if (Eluna* eluna = sWorld.GetEluna())
        eluna->OnShutdown();
#endif
    sWorld.Shutdown();

    // unload battleground templates before different singletons destroyed
    sBattleGroundMgr.DeleteAllBattleGrounds();

    sLog.outString("Stopping network threads...");
    sWorldSocketMgr->StopNetwork();
    ScriptRegistry<ServerScript>::ForEachEnabledHook(SERVERHOOK_ON_NETWORK_STOP, [](ServerScript* script)
    {
        script->OnNetworkStop();
    });

    sLog.outString("Unloading all maps...");
    sMapMgr.UnloadAll(); // unload all grids (including locked in memory)

    sLog.outString("Unloading all transports...");
    sTransportMgr.Unload();

    // End the database thread
    WorldDatabase.ThreadEnd(); // free mySQL thread resources
}
