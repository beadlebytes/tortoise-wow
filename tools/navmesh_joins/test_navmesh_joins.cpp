// Compares the joins between the squares of the walking map as Detour made them before connectExtLinks collected the
// border polygons, and as it makes them now. The whole data of every square is compared byte for byte: links (ref, next,
// edge, side, bmin, bmax), the first link of every polygon, and the points off-mesh links are moved to.
// Build and run it with run_test.py, which takes the old version from git and makes the spoiled ones.
//   test_navmesh_joins planted
//   test_navmesh_joins real <folder with .mmap and .mmtile files> [map ...]
#include "mesh_side.h"
#include "DetourAlloc.h"
#include "DetourCommon.h"
#include "DetourNavMeshBuilder.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

typedef std::vector<unsigned char> Bytes;
typedef std::chrono::steady_clock Clock;

static int g_fail = 0, g_checks = 0;
#define CHECK(x) do { ++g_checks; if (!(x)) { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static double MsSince(Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); }

// ---- comparing -------------------------------------------------------------

static bool SameTile(MeshSide const& a, MeshSide const& b, int x, int y, int layer, bool say)
{
    dtMeshTile const* const s = a.At(x, y, layer);
    dtMeshTile const* const t = b.At(x, y, layer);
    if (!s && !t)
        return true;
    if (s && t && a.RefOf(s) == b.RefOf(t) && s->dataSize == t->dataSize && s->linksFreeList == t->linksFreeList &&
        !std::memcmp(s->data, t->data, s->dataSize))
        return true;
    if (!say)
        return false;
    std::printf("DIFFERENT square %d,%d layer %d", x, y, layer);
    if (s && t && s->dataSize == t->dataSize)
    {
        int polys = 0, links = 0, firstPoly = -1, firstLink = -1;
        for (int i = 0; i < s->header->polyCount; ++i)
            if (std::memcmp(&s->polys[i], &t->polys[i], sizeof(dtPoly)) && !polys++)
                firstPoly = i;
        for (int i = 0; i < s->header->maxLinkCount; ++i)
            if (std::memcmp(&s->links[i], &t->links[i], sizeof(dtLink)) && !links++)
                firstLink = i;
        std::printf(": %d polygons (first %d), %d links (first %d), free link %u / %u", polys, firstPoly, links, firstLink,
            s->linksFreeList, t->linksFreeList);
    }
    std::printf("\n");
    return false;
}

struct Place { int x, y, layer; };

static Place PlaceOf(Bytes const& data)
{
    dtMeshHeader const* const head = reinterpret_cast<dtMeshHeader const*>(data.data());
    return { head->x, head->y, head->layer };
}

static int Differences(MeshSide const& a, MeshSide const& b, std::vector<Bytes> const& squares, bool say)
{
    int count = 0;
    for (Bytes const& square : squares)
    {
        Place const p = PlaceOf(square);
        count += !SameTile(a, b, p.x, p.y, p.layer, say && count < 5);
    }
    return count;
}

// How much there is to compare: links into other squares, and those of off-mesh links.
static void Count(MeshSide const& mesh, std::vector<Bytes> const& squares, size_t& outside, size_t& offMesh)
{
    for (Bytes const& square : squares)
    {
        Place const p = PlaceOf(square);
        dtMeshTile const* const tile = mesh.At(p.x, p.y, p.layer);
        if (!tile)
            continue;
        for (int i = 0; i < tile->header->polyCount; ++i)
            for (unsigned int k = tile->polys[i].firstLink; k != DT_NULL_LINK; k = tile->links[k].next)
            {
                outside += tile->links[k].side != 0xff;
                offMesh += tile->links[k].edge == 0xff || tile->polys[i].getType() == DT_POLYTYPE_OFFMESH_CONNECTION;
            }
    }
}

// ---- one version with its squares -------------------------------------------

struct Loaded
{
    std::unique_ptr<MeshSide> mesh;
    std::vector<Bytes> data;        // Detour writes the links into it
    std::vector<dtTileRef> refs;
    double ms = 0;                  // of the last call

    Loaded(MeshSide* side, dtNavMeshParams const& params, size_t squares) : mesh(side), data(squares), refs(squares, 0)
    {
        CHECK(dtStatusSucceed(mesh->Init(params)));
    }
    bool Load(size_t i, Bytes const& square)
    {
        data[i] = square;
        Clock::time_point const start = Clock::now();
        dtStatus const status = mesh->Add(data[i].data(), static_cast<int>(data[i].size()), 0, &refs[i]);
        ms = MsSince(start);
        return dtStatusSucceed(status);
    }
    // As the live swap does it: the old one out, a new one in.
    bool Swap(size_t i, Bytes const& square)
    {
        Bytes next = square;
        unsigned char* old = nullptr;
        int size = 0;
        Clock::time_point const start = Clock::now();
        bool ok = dtStatusSucceed(mesh->Remove(refs[i], &old, &size));
        ok = dtStatusSucceed(mesh->Add(next.data(), static_cast<int>(next.size()), 0, &refs[i])) && ok;
        ms = MsSince(start);
        data[i].swap(next);         // the buffers keep their place in memory
        return ok;
    }
    // As the live swap goes back: the same data and the same reference again.
    bool OutAndBack(size_t i)
    {
        dtTileRef const ref = refs[i];
        unsigned char* old = nullptr;
        int size = 0;
        return dtStatusSucceed(mesh->Remove(ref, &old, &size)) && old == data[i].data() &&
            dtStatusSucceed(mesh->Add(old, size, ref, &refs[i])) && refs[i] == ref;
    }
};

// ---- planted squares ----------------------------------------------------------

static int const kSide = 100;

struct Row { int from, to; std::vector<int> left, right; }; // one polygon; its border edges are split at these places

// A strip of polygons, one above the other, open on both long sides and at both ends.
// 'turned' swaps the axes, so the same shapes meet at the other two borders.
static Bytes MakeStrip(int tileX, int tileY, int layer, int x0, int x1, std::vector<Row> const& rows, bool turned,
    std::mt19937* heights = nullptr, bool offMesh = false)
{
    std::vector<unsigned short> verts, polys;
    auto const vert = [&](int x, int z)
    {
        verts.push_back(static_cast<unsigned short>(turned ? z : x));
        verts.push_back(static_cast<unsigned short>(heights ? (*heights)() % 4 : 0));
        verts.push_back(static_cast<unsigned short>(turned ? x : z));
        return static_cast<unsigned short>(verts.size() / 3 - 1);
    };
    unsigned short const low = turned ? 0x8003 : 0x8000, high = turned ? 0x8001 : 0x8002; // the borders at x0 and x1
    unsigned short const start = turned ? 0x8000 : 0x8003, end = turned ? 0x8002 : 0x8001;
    for (size_t r = 0; r < rows.size(); ++r)
    {
        Row const& row = rows[r];
        std::vector<unsigned short> v, n;
        auto const edge = [&](int x, int z, unsigned short to) { v.push_back(vert(x, z)); n.push_back(to); };
        edge(x0, row.from, low);
        for (int z : row.left)
            edge(x0, z, low);
        edge(x0, row.to, r + 1 < rows.size() ? static_cast<unsigned short>(r + 1) : end);
        edge(x1, row.to, high);
        for (auto z = row.right.rbegin(); z != row.right.rend(); ++z)
            edge(x1, *z, high);
        edge(x1, row.from, r ? static_cast<unsigned short>(r - 1) : start);
        CHECK(v.size() <= 6);
        v.resize(6, 0xffff);
        n.resize(6, 0xffff);
        polys.insert(polys.end(), v.begin(), v.end());
        polys.insert(polys.end(), n.begin(), n.end());
    }
    std::vector<unsigned short> const flags(rows.size(), 1);
    std::vector<unsigned char> const areas(rows.size(), 1);

    dtNavMeshCreateParams params;
    std::memset(&params, 0, sizeof(params));
    params.verts = verts.data();
    params.vertCount = static_cast<int>(verts.size() / 3);
    params.polys = polys.data();
    params.polyFlags = flags.data();
    params.polyAreas = areas.data();
    params.polyCount = static_cast<int>(rows.size());
    params.nvp = 6;
    params.tileX = tileX;
    params.tileY = tileY;
    params.tileLayer = layer;
    params.bmin[0] = static_cast<float>(tileX * kSide);
    params.bmin[2] = static_cast<float>(tileY * kSide);
    params.bmax[0] = params.bmin[0] + kSide;
    params.bmax[1] = 4.0f;
    params.bmax[2] = params.bmin[2] + kSide;
    params.walkableHeight = 2.0f;
    params.walkableRadius = 0.5f;
    params.walkableClimb = 1.0f;
    params.cs = 1.0f;
    params.ch = 1.0f;
    params.buildBvTree = true;
    // from this square over the border at x1 (turned: at the upper z), both ways
    float link[6] = { params.bmax[0] - 10, 1, params.bmin[2] + 50, params.bmax[0] + 10, 1, params.bmin[2] + 50 };
    if (turned)
    {
        link[0] = link[3] = params.bmin[0] + 50;
        link[2] = params.bmax[2] - 10;
        link[5] = params.bmax[2] + 10;
    }
    float const rad = 4.0f;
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
    Bytes const tile(data, data + size);
    dtFree(data);
    return tile;
}

static dtNavMeshParams PlantedParams()
{
    dtNavMeshParams params;
    std::memset(&params, 0, sizeof(params));
    params.tileWidth = params.tileHeight = static_cast<float>(kSide);
    params.maxTiles = 32;
    params.maxPolys = 1 << DT_POLY_BITS;
    return params;
}

static std::vector<Row> Even(int count)
{
    std::vector<Row> rows;
    for (int i = 0; i < count; ++i)
        rows.push_back({ i * kSide / count, (i + 1) * kSide / count, {}, {} });
    return rows;
}

typedef MeshSide* (*Maker)();

// Loads the squares in this order, swaps each once and puts each back once. Returns the number of different squares seen.
static int Run(Maker other, std::vector<Bytes> const& squares, std::vector<size_t> const& order, bool say)
{
    dtNavMeshParams const params = PlantedParams();
    Loaded old(MakeOld(), params, squares.size()), now(other(), params, squares.size());
    int different = 0;
    for (size_t i : order)
    {
        CHECK(old.Load(i, squares[i]));
        CHECK(now.Load(i, squares[i]));
        different += Differences(*old.mesh, *now.mesh, squares, say);
    }
    for (size_t i : order)
    {
        CHECK(old.Swap(i, squares[i]));
        CHECK(now.Swap(i, squares[i]));
        different += Differences(*old.mesh, *now.mesh, squares, say);
        CHECK(old.OutAndBack(i));
        CHECK(now.OutAndBack(i));
        different += Differences(*old.mesh, *now.mesh, squares, say);
    }
    return different;
}

static int LinksTo(MeshSide const& mesh, dtMeshTile const* tile, int poly, dtMeshTile const* other)
{
    dtPolyRef const first = mesh.RefOf(other), last = first + other->header->polyCount;
    int count = 0;
    for (unsigned int k = tile->polys[poly].firstLink; k != DT_NULL_LINK; k = tile->links[k].next)
        count += tile->links[k].ref >= first && tile->links[k].ref < last;
    return count;
}

static bool g_noMemory = false;
static int g_refused = 0;
static void* TestAlloc(size_t size, dtAllocHint hint)
{
    if (g_noMemory && hint == DT_ALLOC_TEMP)
    {
        ++g_refused;
        return nullptr;
    }
    return std::malloc(size);
}
static void TestFree(void* p) { std::free(p); }

static std::vector<Row> RandomRows(std::mt19937& dice)
{
    std::vector<Row> rows;
    for (int from = 0; from < kSide;)
    {
        int const longest = dice() % 3 ? 12 : 60;
        int const to = std::min<int>(kSide, from + 1 + static_cast<int>(dice() % longest));
        Row row{ from, to, {}, {} };
        if (to - from > 3)              // up to two more corners on the borders
            for (int i = static_cast<int>(dice() % 3); i > 0; --i)
                (dice() % 2 ? row.left : row.right).push_back(from + i * (to - from) / 3);
        std::sort(row.left.begin(), row.left.end());
        std::sort(row.right.begin(), row.right.end());
        rows.push_back(row);
        from = to;
    }
    return rows;
}

static void TestPlanted()
{
    struct Bad { char const* name; Maker make; int caught; };
    Bad bad[] = { { "falling order", MakeBadOrder, 0 }, { "left after the first border edge", MakeBadFirstEdge, 0 },
        { "not left after the first match", MakeBadNoBreak, 0 }, { "one border polygon missing", MakeBadMissing, 0 },
        { "one side's list for layers", MakeBadLayers, 0 } };

    for (bool turned : { false, true })
    {
        int const x = turned ? 0 : 1, y = turned ? 1 : 0;
        // One polygon with three edges on the border (100-60, 60-30, 30-0) against three polygons.
        std::vector<Bytes> const edges = { MakeStrip(0, 0, 0, 0, 100, { { 0, 100, {}, { 30, 60 } } }, turned),
            MakeStrip(x, y, 0, 0, 100, { { 0, 20, {}, {} }, { 20, 50, {}, {} }, { 50, 100, {}, {} } }, turned) };
        // One polygon against ten: only the first four are joined.
        std::vector<Bytes> const many = { MakeStrip(0, 0, 0, 0, 100, Even(1), turned), MakeStrip(x, y, 0, 0, 100, Even(10), turned) };
        // Two layers of one square, side by side, and a neighbour.
        std::vector<Bytes> const layers = { MakeStrip(0, 0, 0, 0, 50, Even(3), turned), MakeStrip(0, 0, 1, 50, 100, Even(5), turned),
            MakeStrip(x, y, 0, 0, 100, Even(4), turned) };

        // The cases are what they are meant to be, in the old version.
        dtNavMeshParams const params = PlantedParams();
        {
            Loaded old(MakeOld(), params, 2);
            CHECK(old.Load(0, edges[0]) && old.Load(1, edges[1]));
            dtMeshTile const* const a = old.mesh->At(0, 0, 0);
            dtMeshTile const* const b = old.mesh->At(x, y, 0);
            CHECK(LinksTo(*old.mesh, b, 1, a) == 1);    // misses the first border edge, touches the other two: one join
            CHECK(LinksTo(*old.mesh, b, 0, a) == 1);    // touches only the last one
            CHECK(LinksTo(*old.mesh, a, 0, b) == 5);    // 1 + 2 + 2 over its three edges
        }
        {
            Loaded old(MakeOld(), params, 2);
            CHECK(old.Load(0, many[0]) && old.Load(1, many[1]));
            CHECK(LinksTo(*old.mesh, old.mesh->At(0, 0, 0), 0, old.mesh->At(x, y, 0)) == 4);
            CHECK(LinksTo(*old.mesh, old.mesh->At(x, y, 0), 9, old.mesh->At(0, 0, 0)) == 1);
        }
        {
            Loaded old(MakeOld(), params, 3);
            CHECK(old.Load(0, layers[0]) && old.Load(1, layers[1]) && old.Load(2, layers[2]));
            CHECK(LinksTo(*old.mesh, old.mesh->At(0, 0, 0), 0, old.mesh->At(0, 0, 1)) > 0);
            CHECK(LinksTo(*old.mesh, old.mesh->At(0, 0, 1), 0, old.mesh->At(0, 0, 0)) > 0);
        }

        for (std::vector<Bytes> const* const squares : { &edges, &many, &layers })
        {
            std::vector<size_t> order(squares->size());
            for (size_t i = 0; i < order.size(); ++i)
                order[i] = i;
            do
                CHECK(Run(MakeNew, *squares, order, true) == 0);
            while (std::next_permutation(order.begin(), order.end()));
        }
        // Each spoiled version is caught by the case made for it.
        CHECK(Run(MakeBadOrder, many, { 0, 1 }, false) > 0);
        CHECK(Run(MakeBadFirstEdge, edges, { 0, 1 }, false) > 0);
        CHECK(Run(MakeBadNoBreak, edges, { 0, 1 }, false) > 0);
        CHECK(Run(MakeBadMissing, many, { 0, 1 }, false) > 0);
        CHECK(Run(MakeBadLayers, layers, { 0, 1, 2 }, false) > 0);
    }

    // Random squares, 3 x 3, some of them in two layers, with heights, off-mesh links and any load order.
    dtAllocSetCustom(TestAlloc, TestFree);
    int const rounds = 1000;
    size_t outside = 0, offMesh = 0;
    for (int round = 0; round < rounds; ++round)
    {
        std::mt19937 dice(static_cast<unsigned int>(round));
        bool const turned = round % 2 != 0;
        std::vector<Bytes> squares;
        for (int x = 0; x < 3; ++x)
            for (int y = 0; y < 3; ++y)
            {
                std::mt19937* const heights = dice() % 2 ? &dice : nullptr;
                if (dice() % 4)
                {
                    std::vector<Row> const rows = RandomRows(dice);
                    bool const link = dice() % 2 != 0;
                    squares.push_back(MakeStrip(x, y, 0, 0, 100, rows, turned, heights, link));
                }
                else
                    for (int layer = 0; layer < 2; ++layer)
                    {
                        std::vector<Row> const rows = RandomRows(dice);
                        bool const link = layer && dice() % 2;
                        squares.push_back(MakeStrip(x, y, layer, layer * 50, 50 + layer * 50, rows, turned, heights, link));
                    }
            }
        std::vector<size_t> order(squares.size());
        for (size_t i = 0; i < order.size(); ++i)
            order[i] = i;
        std::shuffle(order.begin(), order.end(), dice);

        g_noMemory = round % 4 == 3;    // no memory for the list: the full search, with the same joins
        CHECK(Run(MakeNew, squares, order, true) == 0);
        g_noMemory = false;
        if (round < 100)
        {
            for (Bad& b : bad)
                b.caught += Run(b.make, squares, order, false) > 0;
            Loaded old(MakeOld(), PlantedParams(), squares.size());
            for (size_t i : order)
                CHECK(old.Load(i, squares[i]));
            Count(*old.mesh, squares, outside, offMesh);
        }
    }
    dtAllocSetCustom(nullptr, nullptr);
    CHECK(g_refused > 0 && outside > 0 && offMesh > 0);
    std::printf("random squares: %d rounds; %zu joins and %zu off-mesh links in the first 100; no memory for the list %d times\n",
        rounds, outside, offMesh, g_refused);
    for (Bad const& b : bad)
    {
        CHECK(b.caught > 0);
        std::printf("spoiled on purpose, %s: caught in %d of 100 rounds\n", b.name, b.caught);
    }
}

// ---- the real squares -----------------------------------------------------------

static size_t const kFileHeader = 20;

static bool ReadFile(std::filesystem::path const& path, size_t skip, Bytes& out)
{
    FILE* const file = std::fopen(path.string().c_str(), "rb");
    if (!file)
        return false;
    size_t const size = static_cast<size_t>(std::filesystem::file_size(path));
    bool ok = size > skip && !std::fseek(file, static_cast<long>(skip), SEEK_SET);
    if (ok)
    {
        out.resize(size - skip);
        ok = std::fread(out.data(), 1, out.size(), file) == out.size();
    }
    std::fclose(file);
    return ok;
}

struct Timing { std::string name; double old, now; };

static void NormalLoad(std::filesystem::path const& folder, dtNavMeshParams const& params)
{
    // 0005235 and the eight around it, each read from its file and put in, five times; the quickest counts.
    double best[2] = { 1e9, 1e9 }, joins[2] = { 1e9, 1e9 };
    int found = 0;
    for (int round = 0; round < 10; ++round)
    {
        int const side = round % 2;
        Loaded mesh(side ? MakeNew() : MakeOld(), params, 9);
        double added = 0;
        found = 0;
        Clock::time_point const start = Clock::now();
        for (int i = 0; i < 9; ++i)
        {
            char name[32];
            std::snprintf(name, sizeof(name), "000%02d%02d.mmtile", 51 + i / 3, 34 + i % 3);
            Bytes square;
            if (!ReadFile(folder / name, kFileHeader, square))
                continue;
            ++found;
            CHECK(mesh.Load(i, square));
            added += mesh.ms;
        }
        best[side] = std::min(best[side], MsSince(start));
        joins[side] = std::min(joins[side], added);
    }
    std::printf("normal load of 0005235 and its neighbours (%d squares): old %.1f ms, new %.1f ms; of it putting in: old %.1f ms, new %.1f ms\n",
        found, best[0], best[1], joins[0], joins[1]);
}

static void TestReal(std::filesystem::path const& folder, std::vector<std::string> const& only)
{
    std::map<std::string, std::vector<std::filesystem::path>> maps;
    for (auto const& entry : std::filesystem::directory_iterator(folder))
        if (entry.path().extension() == ".mmtile")
        {
            std::string const stem = entry.path().stem().string();
            maps[stem.substr(0, stem.size() - 4)].push_back(entry.path());
        }

    size_t all = 0, outside = 0, offMesh = 0, compared = 0;
    int different = 0;
    std::vector<Timing> swaps;
    double loadOld = 0, loadNew = 0;
    for (auto& map : maps)
    {
        if (!only.empty() && std::find(only.begin(), only.end(), map.first) == only.end())
            continue;
        Bytes raw;
        CHECK(ReadFile(folder / (map.first + ".mmap"), 0, raw));
        CHECK(raw.size() == sizeof(dtNavMeshParams));
        if (raw.size() != sizeof(dtNavMeshParams))
            continue;
        dtNavMeshParams params;
        std::memcpy(&params, raw.data(), sizeof(params));

        std::sort(map.second.begin(), map.second.end());
        std::vector<Bytes> squares(map.second.size());
        for (size_t i = 0; i < squares.size(); ++i)
            CHECK(ReadFile(map.second[i], kFileHeader, squares[i]));
        all += squares.size();

        std::vector<size_t> order(squares.size());
        for (size_t i = 0; i < order.size(); ++i)
            order[i] = i;
        int here = 0;
        for (int pass = 0; pass < 3; ++pass)    // by name, backwards, shuffled
        {
            if (pass == 1)
                std::reverse(order.begin(), order.end());
            if (pass == 2)
                std::shuffle(order.begin(), order.end(), std::mt19937(1));
            Loaded old(MakeOld(), params, squares.size()), now(MakeNew(), params, squares.size());
            bool newFirst = false;
            for (size_t i : order)
            {
                newFirst = !newFirst;
                bool const a = (newFirst ? now : old).Load(i, squares[i]);
                bool const b = (newFirst ? old : now).Load(i, squares[i]);
                CHECK(a && b);
                if (!pass)
                {
                    loadOld += old.ms;
                    loadNew += now.ms;
                }
            }
            here += Differences(*old.mesh, *now.mesh, squares, true);
            compared += squares.size();
            if (pass)
                continue;

            Count(*old.mesh, squares, outside, offMesh);
            for (int kind = 0; kind < 2; ++kind)    // a new copy in its place, then the same one out and back
            {
                for (size_t i = 0; i < squares.size(); ++i)
                {
                    newFirst = !newFirst;
                    Loaded& first = newFirst ? now : old;
                    Loaded& second = newFirst ? old : now;
                    bool const a = kind ? first.OutAndBack(i) : first.Swap(i, squares[i]);
                    bool const b = kind ? second.OutAndBack(i) : second.Swap(i, squares[i]);
                    CHECK(a && b);
                    if (!kind)
                        swaps.push_back({ map.second[i].stem().string(), old.ms, now.ms });
                    Place const p = PlaceOf(squares[i]);
                    for (int dx = -1; dx <= 1; ++dx)
                        for (int dy = -1; dy <= 1; ++dy)
                            here += !SameTile(*old.mesh, *now.mesh, p.x + dx, p.y + dy, p.layer, here < 5);
                }
                here += Differences(*old.mesh, *now.mesh, squares, true);
                compared += squares.size();
            }
        }
        different += here;
        std::printf("map %s: %zu squares, %d different\n", map.first.c_str(), squares.size(), here);
        if (map.first == "000")
            NormalLoad(folder, params);
        std::fflush(stdout);
    }
    CHECK(all > 0 && outside > 0);
    CHECK(different == 0);
    std::printf("%zu squares, compared %zu times after full passes and with their neighbours after every swap, %d different; "
        "%zu joins, %zu off-mesh links\n", all, compared, different, outside, offMesh);
    std::printf("putting all in once, by name: old %.1f s, new %.1f s\n", loadOld / 1000, loadNew / 1000);

    std::printf("swap of one square     old ms   new ms\n");
    auto const line = [](Timing const& t) { std::printf("  %-18s %8.1f %8.1f\n", t.name.c_str(), t.old, t.now); };
    for (Timing const& t : swaps)
        if (t.name == "0005235" || t.name == "0012940")
            line(t);
    std::sort(swaps.begin(), swaps.end(), [](Timing const& a, Timing const& b) { return a.now > b.now; });
    std::printf(" slowest in the new version:\n");
    for (size_t i = 0; i < swaps.size() && i < 8; ++i)
        line(swaps[i]);
    std::sort(swaps.begin(), swaps.end(), [](Timing const& a, Timing const& b) { return a.old > b.old; });
    std::printf(" slowest in the old version:\n");
    for (size_t i = 0; i < swaps.size() && i < 8; ++i)
        line(swaps[i]);
}

int main(int argc, char** argv)
{
    std::string const what = argc > 1 ? argv[1] : "";
    if (what == "planted")
        TestPlanted();
    else if (what == "real" && argc > 2)
        TestReal(argv[2], std::vector<std::string>(argv + 3, argv + argc));
    else
    {
        std::printf("test_navmesh_joins planted | real <folder> [map ...]\n");
        return 2;
    }
    std::printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
