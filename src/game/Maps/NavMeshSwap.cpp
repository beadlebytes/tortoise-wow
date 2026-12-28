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
#include "GridDefines.h"
#include "MoveMap.h"
#include "MoveMapSharedDefines.h"
#include "NavMeshGate.h"
#include "NavMeshSwap.h"
#include "NavMeshTileCheck.h"

#include <cstdio>
#include <cstring>
#ifdef WIN32
#include "..\zlib\zlib.h"
#else
#include "zlib.h"
#endif

namespace MMAP
{
namespace
{
constexpr long kMaxFileBytes = 64 * 1024 * 1024; // the largest live square has 4.6 MB

struct FileCloser
{
    void operator()(FILE* file) const { fclose(file); }
};
typedef std::unique_ptr<FILE, FileCloser> FilePtr;

uint32 MsSince(std::chrono::steady_clock::time_point start)
{
    return static_cast<uint32>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
}

float MsWithParts(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count() / 1000.0f;
}

// The navmesh's own settings on disk are those it was started with: a square made for others would lie elsewhere.
bool SameMapSettings(uint32 mapId, dtNavMeshParams const& loaded, std::string& why)
{
    char name[32];
    snprintf(name, sizeof(name), "mmaps/%03u.mmap", mapId);
    FilePtr const file(fopen((sWorld.GetDataPath() + name).c_str(), "rb"));
    if (!file)
    {
        why = std::string(name) + " cannot be opened";
        return false;
    }
    unsigned char bytes[sizeof(dtNavMeshParams) + 1]; // one more: a longer file is not ours
    if (fread(bytes, 1, sizeof(bytes), file.get()) != sizeof(dtNavMeshParams) || memcmp(bytes, &loaded, sizeof(dtNavMeshParams)) != 0)
    {
        why = std::string(name) + " differs from the one this server started with (that needs a restart)";
        return false;
    }
    return true;
}
}

std::string NavMeshSquare::Name() const
{
    char name[32];
    snprintf(name, sizeof(name), "%03u%02i%02i", mapId, first, second);
    return name;
}

void NavMeshSwap::TileDataFree::operator()(unsigned char* data) const
{
    dtFree(data);
}

NavMeshSwap& NavMeshSwap::Instance()
{
    static NavMeshSwap swap;
    return swap;
}

bool NavMeshSwap::ParseName(std::string const& name, NavMeshSquare& square)
{
    std::string digits = name;
    std::string const ending = ".mmtile";
    if (digits.size() > ending.size() && digits.compare(digits.size() - ending.size(), ending.size(), ending) == 0)
        digits.resize(digits.size() - ending.size());
    if (digits.size() != 7)
        return false;
    for (char c : digits)
        if (c < '0' || c > '9')
            return false;

    square.mapId = static_cast<uint32>((digits[0] - '0') * 100 + (digits[1] - '0') * 10 + (digits[2] - '0'));
    square.first = (digits[3] - '0') * 10 + (digits[4] - '0');
    square.second = (digits[5] - '0') * 10 + (digits[6] - '0');
    return square.first < MAX_NUMBER_OF_GRIDS && square.second < MAX_NUMBER_OF_GRIDS;
}

bool NavMeshSwap::ReadSquare(NavMeshSquare const& square, Pending& pending, std::string& why)
{
    MMapManager* const manager = MMapFactory::createOrGetMMapManager();
    dtNavMesh const* const mesh = manager->GetNavMesh(square.mapId);
    if (!mesh)
    {
        why = "this map has no navmesh loaded";
        return false;
    }
    if (!manager->isTileLoaded(square.mapId, square.second, square.first))
    {
        why = "this square is not loaded, there is nothing to replace (a new square needs a restart)";
        return false;
    }
    if (!SameMapSettings(square.mapId, *mesh->getParams(), why))
        return false;

    FilePtr const file(fopen((sWorld.GetDataPath() + "mmaps/" + square.Name() + ".mmtile").c_str(), "rb"));
    if (!file)
    {
        why = "the file cannot be opened";
        return false;
    }
    if (fseek(file.get(), 0, SEEK_END) != 0)
    {
        why = "the file cannot be read";
        return false;
    }
    long const fileBytes = ftell(file.get());
    if (fileBytes <= static_cast<long>(sizeof(MmapTileHeader)) || fileBytes > kMaxFileBytes || fseek(file.get(), 0, SEEK_SET) != 0)
    {
        why = "the file is empty, too short or too long (" + std::to_string(fileBytes) + " bytes)";
        return false;
    }

    MmapTileHeader header;
    if (fread(&header, sizeof(header), 1, file.get()) != 1)
    {
        why = "the header cannot be read";
        return false;
    }
    if (header.mmapMagic != MMAP_MAGIC)
    {
        why = "not a navmesh file: wrong magic";
        return false;
    }
    if (header.mmapVersion != MMAP_VERSION || header.dtVersion != static_cast<uint32>(DT_NAVMESH_VERSION))
    {
        why = "made by another generator version (" + std::to_string(header.mmapVersion) + "/" + std::to_string(header.dtVersion) +
            ", this server needs " + std::to_string(MMAP_VERSION) + "/" + std::to_string(DT_NAVMESH_VERSION) + ")";
        return false;
    }
    uint32 const dataBytes = static_cast<uint32>(fileBytes) - static_cast<uint32>(sizeof(MmapTileHeader));
    if (header.size != dataBytes)
    {
        why = "the file is not complete: " + std::to_string(dataBytes) + " bytes of data, the header says " + std::to_string(header.size);
        return false;
    }

    pending.data.reset(static_cast<unsigned char*>(dtAlloc(dataBytes, DT_ALLOC_PERM)));
    if (!pending.data)
    {
        why = "no memory for it";
        return false;
    }
    if (fread(pending.data.get(), dataBytes, 1, file.get()) != 1)
    {
        why = "the data cannot be read";
        return false;
    }

    // The middle of the square, in Detour's axes (world y, height, world x).
    float const middle[3] = { (CENTER_GRID_ID - square.second - 0.5f) * SIZE_OF_GRIDS, 0.0f, (CENTER_GRID_ID - square.first - 0.5f) * SIZE_OF_GRIDS };
    int tileX = 0, tileY = 0;
    mesh->calcTileLoc(middle, &tileX, &tileY);
    if (!TileCheck::Check(pending.data.get(), dataBytes, tileX, tileY, *mesh->getParams(), why))
        return false;

    pending.fileBytes = static_cast<uint32>(fileBytes);
    pending.fileCrc = static_cast<uint32>(crc32(crc32(0L, reinterpret_cast<Bytef const*>(&header), static_cast<uInt>(sizeof(header))),
        reinterpret_cast<Bytef const*>(pending.data.get()), static_cast<uInt>(dataBytes)));
    pending.before.square = square;
    manager->countJoins(square.mapId, square.second, square.first, pending.before.links, pending.before.neighbours);
    pending.square = square;
    pending.size = static_cast<int32>(dataBytes);
    return true;
}

bool NavMeshSwap::Queue(std::vector<NavMeshSquare> const& squares, std::vector<std::string>& message)
{
    if (!m_pending.empty())
    {
        message.push_back("Refused: " + std::to_string(m_pending.size()) + " square(s) of the last command still wait. Look for their MMAPSWAP lines in the log.");
        return false;
    }
    if (squares.empty() || squares.size() > kMaxSquares)
    {
        message.push_back("Refused: give 1 to " + std::to_string(kMaxSquares) + " squares.");
        return false;
    }

    std::chrono::steady_clock::time_point const start = std::chrono::steady_clock::now();
    std::vector<Pending> read;
    read.reserve(squares.size());
    uint32 bad = 0;
    for (size_t i = 0; i < squares.size(); ++i)
    {
        std::string why;
        bool twice = false;
        for (size_t j = 0; j < i; ++j)
            twice = twice || squares[j].Name() == squares[i].Name();
        Pending pending;
        if (twice)
            why = "it is in the list twice";
        if (twice || !ReadSquare(squares[i], pending, why))
        {
            ++bad;
            message.push_back(squares[i].Name() + ".mmtile: refused, " + why);
            sLog.outString("MMAPSWAP square=%s result=refused why='%s'", squares[i].Name().c_str(), why.c_str());
            continue;
        }
        message.push_back(squares[i].Name() + ".mmtile: good, " +
            std::to_string(reinterpret_cast<dtMeshHeader const*>(pending.data.get())->polyCount) + " polygons");
        read.push_back(std::move(pending));
    }
    float const checkMs = MsWithParts(start);
    if (bad)
    {
        message.push_back("Nothing was changed: " + std::to_string(bad) + " of " + std::to_string(squares.size()) + " files were refused.");
        return false;
    }

    std::chrono::steady_clock::time_point const now = std::chrono::steady_clock::now();
    for (Pending& pending : read)
        pending.since = now;
    m_pending = std::move(read);
    m_swapped.clear();
    m_forcedBefore = NavMeshGate::Instance().ForcedOpen();
    sLog.outString("MMAPSWAP queued=%u check=%.1fms", static_cast<uint32>(m_pending.size()), checkMs);
    message.push_back(std::to_string(m_pending.size()) + " square(s) checked, swapped one per tick from now on. The result of each is an MMAPSWAP line in the log.");
    if (m_pending.size() > 1)
        message.push_back("If one fails or gives up, those before it stay new and the rest stay old. To go back, put the old files in place and reload those squares.");
    return true;
}

void NavMeshSwap::Update()
{
    if (m_pending.empty())
        return;

    NavMeshGate& gate = NavMeshGate::Instance();
    if (gate.TryBeginSwap())
    {
        SwapFirst();
        return;
    }

    Pending& first = m_pending.front();
    ++first.ticks;
    if (MsSince(first.since) < kGiveUpAfterMs)
        return;
    Pending const gaveUp = std::move(first);
    m_pending.erase(m_pending.begin());
    sLog.outError("MMAPSWAP square=%s result=gave-up why='%u readers outside the tick for %u s' ticks=%u forced=%u",
        gaveUp.square.Name().c_str(), gate.Readers(), kGiveUpAfterMs / 1000, gaveUp.ticks, gate.ForcedOpen() - m_forcedBefore);
    Cancel("the square before gave up");
}

void NavMeshSwap::SwapFirst()
{
    std::chrono::steady_clock::time_point const start = std::chrono::steady_clock::now();
    NavMeshGate& gate = NavMeshGate::Instance();
    uint32 const straysBefore = gate.Strays();

    // Opens the gate on every way out.
    struct EndOfSwap
    {
        NavMeshGate& gate;
        ~EndOfSwap() { gate.EndSwap(); }
    };

    Pending pending;
    MMapTileReplace result;
    bool swapped = false;
    {
        EndOfSwap const endOfSwap{ gate };
        pending = std::move(m_pending.front());
        m_pending.erase(m_pending.begin());

        NavMeshSquare const& square = pending.square;
        swapped = MMapFactory::createOrGetMMapManager()->replaceTile(square.mapId, square.second, square.first,
            pending.data.get(), pending.size, result);
        if (swapped)
        {
            pending.data.release(); // the navmesh owns it now

            DoneSwap done;
            done.number = m_count.load(std::memory_order_relaxed) + 1;
            done.mapId = square.mapId;
            done.maxX = (CENTER_GRID_ID - square.first) * SIZE_OF_GRIDS;
            done.minX = done.maxX - SIZE_OF_GRIDS;
            done.maxY = (CENTER_GRID_ID - square.second) * SIZE_OF_GRIDS;
            done.minY = done.maxY - SIZE_OF_GRIDS;
            if (m_done.size() >= kMaxDone)
                m_done.erase(m_done.begin());
            m_done.push_back(done);
            m_count.store(done.number, std::memory_order_release);
        }
    }
    float const pauseMs = MsWithParts(start);
    uint32 const waitedMs = static_cast<uint32>(std::chrono::duration_cast<std::chrono::milliseconds>(start - pending.since).count());
    uint32 const forced = gate.ForcedOpen() - m_forcedBefore;

    // The next square waits from now on, not from when the list was given.
    if (!m_pending.empty())
        m_pending.front().since = std::chrono::steady_clock::now();
    m_forcedBefore = gate.ForcedOpen();

    std::string const name = pending.square.Name();
    char line[512];
    snprintf(line, sizeof(line), "MMAPSWAP map=%u square=%s file=%s.mmtile bytes=%u crc=%08x polys=%u->%u swap=%.1fms pause=%.1fms "
        "waited=%ums ticks=%u strays=%u forced=%u left=%u result=%s",
        pending.square.mapId, name.c_str(), name.c_str(), pending.fileBytes, pending.fileCrc, result.oldPolys, result.newPolys,
        result.swapUs / 1000.0f, pauseMs, waitedMs, pending.ticks, gate.Strays() - straysBefore, forced,
        static_cast<uint32>(m_pending.size()), swapped ? "ok" : result.oldPutBack ? "failed-old-kept" : "FAILED-HOLE");
    if (!swapped)
    {
        sLog.outError("%s why='%s'", line, result.error ? result.error : "");
        Cancel("the square before failed");
        return;
    }
    sLog.outString("%s", line);
    m_swapped.push_back(pending.before);
    if (m_pending.empty())
        ListDone();
}

// The joins of a square are compared once its whole list is in: before, a neighbour may still be the old one.
void NavMeshSwap::ListDone()
{
    for (Joins const& before : m_swapped)
    {
        uint32 links = 0, neighbours = 0;
        MMapFactory::createOrGetMMapManager()->countJoins(before.square.mapId, before.square.second, before.square.first, links, neighbours);
        sLog.outString("MMAPSWAP joins square=%s links=%u->%u neighbours=%u->%u result=%s", before.square.Name().c_str(),
            before.links, links, before.neighbours, neighbours,
            neighbours < before.neighbours ? "NEIGHBOUR-LOST" : links < before.links / 2 ? "HALF-LOST" : "ok");
    }
    m_swapped.clear();
}

void NavMeshSwap::Cancel(char const* why)
{
    for (Pending const& pending : m_pending)
        sLog.outString("MMAPSWAP square=%s result=cancelled why='%s'", pending.square.Name().c_str(), why);
    m_pending.clear();
    NavMeshGate::Instance().Open();
    for (Joins const& done : m_swapped)
        sLog.outString("MMAPSWAP square=%s of the same list stays new. To go back, put its old file in place and reload it.", done.square.Name().c_str());
    ListDone();
}
}
