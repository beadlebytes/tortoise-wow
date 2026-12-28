// The parts of the live navmesh swap that run without the game: the gate that keeps readers outside the tick away
// (NavMeshGate.h), the check of a square's bytes (NavMeshTileCheck.h), and what Detour does when a square is taken out
// and another put in, in the order MMapManager::replaceTile does it.
//   cl /EHsc /std:c++17 /O2 /Isrc/game/Maps /Idep/recastnavigation /Idep/recastnavigation/Detour/Include
//     tools/navmesh_swap/test_navmesh_swap.cpp dep/recastnavigation/Detour/Source/*.cpp
#include "NavMeshGate.h"
#include "NavMeshTileCheck.h"

#include "Detour/Include/DetourAlloc.h"
#include "Detour/Include/DetourCommon.h"
#include "Detour/Include/DetourNavMeshBuilder.h"
#include "Detour/Include/DetourNavMeshQuery.h"

#include <cstdio>
#include <cstring>
#include <future>
#include <limits>
#include <vector>

using namespace MMAP;

static std::atomic<int> g_fail{ 0 }, g_checks{ 0 }; // some checks run on the threads of the gate test
#define CHECK(x) do { ++g_checks; if (!(x)) { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static bool Ready(std::future<void>& job, int ms)
{
    return job.wait_for(std::chrono::milliseconds(ms)) == std::future_status::ready;
}

static void TestGate()
{
    {
        NavMeshGate gate;
        CHECK(gate.TryBeginSwap());                     // nobody in
        std::future<void> late = std::async(std::launch::async, [&gate] { NavMeshGate::OffTickRead read(gate); });
        CHECK(!Ready(late, 1500));                      // a swap is running: no forced opening, however long
        gate.EndSwap();
        CHECK(Ready(late, 5000));
        CHECK(gate.Readers() == 0 && gate.ForcedOpen() == 0);
    }
    {
        NavMeshGate gate;
        std::promise<void> in, leave;
        std::future<void> leaveNow = leave.get_future();
        std::future<void> reader = std::async(std::launch::async, [&]
        {
            NavMeshGate::OffTickRead read(gate);
            in.set_value();
            leaveNow.wait();
            NavMeshGate::OffTickRead inner(gate);       // nested at a closed gate: must not wait for itself
            CHECK(gate.Readers() == 1);
        });
        in.get_future().wait();
        CHECK(!gate.TryBeginSwap());                    // a reader is in: no swap, no waiting
        std::future<void> next = std::async(std::launch::async, [&gate] { NavMeshGate::OffTickRead read(gate); });
        CHECK(!Ready(next, 200));                       // the gate is closed for new ones
        leave.set_value();
        CHECK(Ready(reader, 5000));
        CHECK(gate.TryBeginSwap());
        CHECK(!Ready(next, 200));
        gate.EndSwap();
        CHECK(Ready(next, 5000));
        CHECK(gate.ForcedOpen() == 0);
    }
    {
        // The world thread waits for a job that stands at the closed gate: the job opens it itself.
        NavMeshGate gate;
        std::promise<void> in, leave;
        std::future<void> leaveNow = leave.get_future();
        std::future<void> reader = std::async(std::launch::async, [&]
        {
            NavMeshGate::OffTickRead read(gate);
            in.set_value();
            leaveNow.wait();
        });
        in.get_future().wait();
        CHECK(!gate.TryBeginSwap());
        std::future<void> joined = std::async(std::launch::async, [&gate] { NavMeshGate::OffTickRead read(gate); });
        CHECK(Ready(joined, NavMeshGate::kMaxEnterWaitMs + 4000));
        CHECK(gate.ForcedOpen() == 1);
        leave.set_value();
        CHECK(Ready(reader, 5000));
        CHECK(gate.TryBeginSwap());                     // and the swap still comes
        gate.EndSwap();
    }
    {
        NavMeshGate gate;                               // giving up lets the waiting ones in
        std::promise<void> in, leave;
        std::future<void> leaveNow = leave.get_future();
        std::future<void> reader = std::async(std::launch::async, [&]
        {
            NavMeshGate::OffTickRead read(gate);
            in.set_value();
            leaveNow.wait();
        });
        in.get_future().wait();
        CHECK(!gate.TryBeginSwap());
        std::future<void> next = std::async(std::launch::async, [&gate] { NavMeshGate::OffTickRead read(gate); });
        gate.Open();
        CHECK(Ready(next, 500));
        leave.set_value();
        CHECK(Ready(reader, 5000));
    }
    {
        NavMeshGate gate;
        gate.NoteLookup();
        CHECK(gate.TryBeginSwap());
        gate.NoteLookup();                              // the swapping thread itself: no wait
        CHECK(gate.Strays() == 0);
        std::future<void> stray = std::async(std::launch::async, [&gate] { gate.NoteLookup(); });
        CHECK(!Ready(stray, 200));
        gate.EndSwap();
        CHECK(Ready(stray, 5000));
        CHECK(gate.Strays() == 1);
    }
    {
        // Many jobs against many swaps: never both at once.
        NavMeshGate gate;
        std::atomic<int> inside{ 0 };
        std::atomic<bool> swapping{ false }, stop{ false }, both{ false };
        std::vector<std::thread> jobs;
        for (int i = 0; i < 4; ++i)
            jobs.emplace_back([&]
            {
                while (!stop)
                {
                    NavMeshGate::OffTickRead read(gate);
                    ++inside;
                    if (swapping)
                        both = true;
                    --inside;
                }
            });
        int swaps = 0;
        auto const until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (swaps < 1000 && std::chrono::steady_clock::now() < until)
        {
            if (!gate.TryBeginSwap())
            {
                std::this_thread::yield();
                continue;
            }
            swapping = true;
            if (inside)
                both = true;
            swapping = false;
            gate.EndSwap();
            ++swaps;
        }
        stop = true;
        for (std::thread& job : jobs)
            job.join();
        CHECK(swaps == 1000);
        CHECK(!both);
    }
}

static float const kSide = 100.0f;

// A square of cells x cells quads, open to its four neighbours; optionally with an off-mesh link into the next square.
static std::vector<unsigned char> MakeTile(int tileX, int tileY, int cells, bool offMesh = false)
{
    unsigned short const step = static_cast<unsigned short>(100 / cells);
    std::vector<unsigned short> verts, polys;
    for (int z = 0; z <= cells; ++z)
        for (int x = 0; x <= cells; ++x)
        {
            verts.push_back(static_cast<unsigned short>(x * step));
            verts.push_back(0);
            verts.push_back(static_cast<unsigned short>(z * step));
        }
    auto const vert = [cells](int x, int z) { return static_cast<unsigned short>(z * (cells + 1) + x); };
    auto const poly = [cells](int x, int z) { return static_cast<unsigned short>(z * cells + x); };
    for (int z = 0; z < cells; ++z)
        for (int x = 0; x < cells; ++x)
        {
            unsigned short const row[12] = {
                vert(x, z), vert(x, z + 1), vert(x + 1, z + 1), vert(x + 1, z), 0xffff, 0xffff,
                x ? poly(x - 1, z) : static_cast<unsigned short>(0x8000),
                z + 1 < cells ? poly(x, z + 1) : static_cast<unsigned short>(0x8001),
                x + 1 < cells ? poly(x + 1, z) : static_cast<unsigned short>(0x8002),
                z ? poly(x, z - 1) : static_cast<unsigned short>(0x8003), 0xffff, 0xffff };
            polys.insert(polys.end(), row, row + 12);
        }
    std::vector<unsigned short> const flags(cells * cells, 1);
    std::vector<unsigned char> const areas(cells * cells, 1);

    dtNavMeshCreateParams params;
    std::memset(&params, 0, sizeof(params));
    params.verts = verts.data();
    params.vertCount = static_cast<int>(verts.size() / 3);
    params.polys = polys.data();
    params.polyFlags = flags.data();
    params.polyAreas = areas.data();
    params.polyCount = cells * cells;
    params.nvp = 6;
    params.tileX = tileX;
    params.tileY = tileY;
    params.bmin[0] = tileX * kSide;
    params.bmin[2] = tileY * kSide;
    params.bmax[0] = (tileX + 1) * kSide;
    params.bmax[1] = 1.0f;
    params.bmax[2] = (tileY + 1) * kSide;
    params.walkableHeight = 2.0f;
    params.walkableRadius = 0.5f;
    params.walkableClimb = 1.0f;
    params.cs = 1.0f;
    params.ch = 1.0f;
    params.buildBvTree = true;
    float const link[6] = { params.bmax[0] - 10, 0, params.bmin[2] + 50, params.bmax[0] + 10, 0, params.bmin[2] + 50 };
    float const rad = 2.0f;
    unsigned short const linkFlags = 1;
    unsigned char const one = 1;
    if (offMesh)
    {
        params.offMeshConVerts = link;
        params.offMeshConRad = &rad;
        params.offMeshConFlags = &linkFlags;
        params.offMeshConAreas = &one;
        params.offMeshConDir = &one;
        params.offMeshConCount = 1;
    }
    unsigned char* data = nullptr;
    int size = 0;
    CHECK(dtCreateNavMeshData(&params, &data, &size));
    std::vector<unsigned char> const tile(data, data + size);
    dtFree(data);
    return tile;
}

static dtNavMeshParams MeshParams()
{
    dtNavMeshParams params;
    std::memset(&params, 0, sizeof(params));
    params.tileWidth = kSide;
    params.tileHeight = kSide;
    params.maxTiles = 9;
    params.maxPolys = 1 << DT_POLY_BITS;
    return params;
}

static void TestCheck()
{
    dtNavMeshParams const params = MeshParams();
    std::string why;
    std::vector<unsigned char> const good = MakeTile(1, 1, 4, true);
    CHECK(TileCheck::Check(good.data(), good.size(), 1, 1, params, why));

    // Each spoils one thing; every one must be refused, with a reason.
    dtMeshHeader const head = *reinterpret_cast<dtMeshHeader const*>(good.data());
    size_t const vertsAt = sizeof(dtMeshHeader), polysAt = vertsAt + 12 * size_t(head.vertCount);
    size_t const linksAt = polysAt + sizeof(dtPoly) * head.polyCount, detailAt = linksAt + sizeof(dtLink) * head.maxLinkCount;
    size_t const trisAt = detailAt + sizeof(dtPolyDetail) * head.detailMeshCount + 12 * size_t(head.detailVertCount);
    size_t const treeAt = trisAt + 4 * size_t(head.detailTriCount), conAt = treeAt + sizeof(dtBVNode) * head.bvNodeCount;
    auto const refused = [&](auto spoil)
    {
        std::vector<unsigned char> bad = good;
        spoil(bad);
        why.clear();
        return !TileCheck::Check(bad.data(), bad.size(), 1, 1, params, why) && !why.empty();
    };
    typedef std::vector<unsigned char> Bytes;
    auto const header = [](Bytes& b) -> dtMeshHeader& { return *reinterpret_cast<dtMeshHeader*>(b.data()); };
    CHECK(refused([&](Bytes& b) { b.clear(); }));
    CHECK(refused([&](Bytes& b) { b.resize(50); }));
    CHECK(refused([&](Bytes& b) { b.resize(b.size() - 4); }));
    CHECK(refused([&](Bytes& b) { b.resize(b.size() + 4); }));
    CHECK(refused([&](Bytes& b) { header(b).magic ^= 1; }));
    CHECK(refused([&](Bytes& b) { ++header(b).version; }));
    CHECK(refused([&](Bytes& b) { ++header(b).x; }));
    CHECK(refused([&](Bytes& b) { header(b).layer = 1; }));
    CHECK(refused([&](Bytes& b) { header(b).polyCount = -1; }));
    CHECK(refused([&](Bytes& b) { header(b).vertCount = 0x7fffffff; }));
    CHECK(refused([&](Bytes& b) { header(b).maxLinkCount = 0; }));
    CHECK(refused([&](Bytes& b) { header(b).detailTriCount = -1; }));
    CHECK(refused([&](Bytes& b) { ++header(b).offMeshBase; }));
    CHECK(refused([&](Bytes& b) { header(b).bmin[0] += 100.0f; }));
    CHECK(refused([&](Bytes& b) { reinterpret_cast<float*>(&b[vertsAt])[4] = std::numeric_limits<float>::quiet_NaN(); }));
    CHECK(refused([&](Bytes& b) { reinterpret_cast<dtPoly*>(&b[polysAt])->vertCount = 7; }));
    CHECK(refused([&](Bytes& b) { reinterpret_cast<dtPoly*>(&b[polysAt])->verts[2] = static_cast<unsigned short>(head.vertCount); }));
    CHECK(refused([&](Bytes& b) { reinterpret_cast<dtPoly*>(&b[polysAt])->neis[0] = static_cast<unsigned short>(head.polyCount + 1); }));
    CHECK(refused([&](Bytes& b) { reinterpret_cast<dtPoly*>(&b[polysAt])->setType(DT_POLYTYPE_OFFMESH_CONNECTION); }));
    CHECK(refused([&](Bytes& b) { reinterpret_cast<dtPolyDetail*>(&b[detailAt])->triBase = 0xffffffffu; }));
    CHECK(refused([&](Bytes& b) { b[trisAt] = 200; }));
    CHECK(refused([&](Bytes& b) { reinterpret_cast<dtPolyDetail*>(&b[detailAt])->triCount = 0; }));
    CHECK(refused([&](Bytes& b)                         // no height triangle of polygon 0 has a border edge
    {
        dtPolyDetail const& detail = *reinterpret_cast<dtPolyDetail const*>(&b[detailAt]);
        for (unsigned int t = detail.triBase; t < detail.triBase + detail.triCount; ++t)
            b[trisAt + t * 4 + 3] = 0;
    }));
    CHECK(refused([&](Bytes& b) { reinterpret_cast<dtBVNode*>(&b[treeAt])->i = -1000000; }));
    CHECK(refused([&](Bytes& b) { reinterpret_cast<dtBVNode*>(&b[treeAt])->i = head.polyCount; }));
    CHECK(refused([&](Bytes& b) { reinterpret_cast<dtOffMeshConnection*>(&b[conAt])->poly = 0; }));
}

static dtTileRef Add(dtNavMesh& mesh, std::vector<unsigned char> const& tile, dtTileRef last = 0)
{
    unsigned char* data = static_cast<unsigned char*>(dtAlloc(tile.size(), DT_ALLOC_PERM));
    std::memcpy(data, tile.data(), tile.size());
    dtTileRef ref = 0;
    if (dtStatusFailed(mesh.addTile(data, static_cast<int>(tile.size()), DT_TILE_FREE_DATA, last, &ref)))
    {
        dtFree(data);
        return 0;
    }
    return ref;
}

static dtPolyRef Nearest(dtNavMeshQuery const& query, float x, float z)
{
    float const pos[3] = { x, 0, z }, reach[3] = { 1, 2, 1 };
    float point[3];
    dtQueryFilter filter;
    dtPolyRef ref = 0;
    query.findNearestPoly(pos, reach, &filter, &ref, point);
    return ref;
}

// From the middle of the left square to the middle of the right one, through the middle square.
static bool Through(dtNavMeshQuery const& query)
{
    dtPolyRef const from = Nearest(query, 20, 120), to = Nearest(query, 280, 180);
    float const a[3] = { 20, 0, 120 }, b[3] = { 280, 0, 180 };
    dtPolyRef path[256];
    int count = 0;
    dtQueryFilter filter;
    dtStatus const status = query.findPath(from, to, a, b, &filter, path, &count, 256);
    return dtStatusSucceed(status) && count && path[count - 1] == to;
}

static void TestSwap()
{
    dtNavMeshParams const params = MeshParams();
    dtNavMesh mesh;
    CHECK(dtStatusSucceed(mesh.init(&params)));
    dtTileRef middle = 0;
    for (int x = 0; x < 3; ++x)
        for (int y = 0; y < 3; ++y)
        {
            dtTileRef const ref = Add(mesh, MakeTile(x, y, 4, x == 0 && y == 1));
            CHECK(ref != 0);
            if (x == 1 && y == 1)
                middle = ref;
        }
    dtNavMeshQuery query;
    CHECK(dtStatusSucceed(query.init(&mesh, 2048)));
    CHECK(Through(query));

    for (int round = 0; round < 100; ++round)
    {
        dtPolyRef const old = Nearest(query, 150, 150);
        CHECK(mesh.isValidPolyRef(old));

        dtMeshTile* const tile = const_cast<dtMeshTile*>(mesh.getTileByRef(middle));
        int const flags = tile->flags;
        tile->flags &= ~DT_TILE_FREE_DATA;
        unsigned char* oldData = nullptr;
        int oldSize = 0;
        CHECK(dtStatusSucceed(mesh.removeTile(middle, &oldData, &oldSize)));
        CHECK(oldData && oldSize);
        CHECK(!mesh.isValidPolyRef(old));

        if (round % 10 == 9)
        {
            // Detour refuses the new one: the old one goes back, with its old references.
            std::vector<unsigned char> bad = MakeTile(1, 1, 5);
            bad[0] ^= 1;
            CHECK(Add(mesh, bad) == 0);
            dtTileRef back = 0;
            CHECK(dtStatusSucceed(mesh.addTile(oldData, oldSize, flags, middle, &back)));
            CHECK(back == middle);
            CHECK(mesh.isValidPolyRef(old));
        }
        else
        {
            middle = Add(mesh, MakeTile(1, 1, round % 2 ? 4 : 5));
            CHECK(middle != 0);
            dtFree(oldData);
            CHECK(!mesh.isValidPolyRef(old));           // the old reference stays refused
            CHECK(Nearest(query, 150, 150) != old);
        }
        CHECK(Through(query));                          // still joined on both sides
    }

    // The off-mesh link of the left square lands in the middle one: it is tied to it again after a swap.
    dtMeshTile const* const left = mesh.getTileAt(0, 1, 0);
    dtPoly const& link = left->polys[left->header->offMeshBase];
    bool tied = false;
    for (unsigned int i = link.firstLink; i != DT_NULL_LINK; i = left->links[i].next)
        tied = tied || mesh.decodePolyIdTile(left->links[i].ref) == mesh.decodePolyIdTile(static_cast<dtPolyRef>(middle));
    CHECK(tied);
}

int main()
{
    TestGate();
    TestCheck();
    TestSwap();
    std::printf("%d checks, %d failed\n", g_checks.load(), g_fail.load());
    return g_fail ? 1 : 0;
}
