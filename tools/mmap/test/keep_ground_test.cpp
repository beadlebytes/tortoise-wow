// Test of --keepGroundUnder on made-up shapes. Not part of the build: compile it like the generator's own files and link vmap, g3dlite, shared and framework.
// Exit code 0: all as expected.
#include "../src/KeepGround.h"

#include <cstdio>

using G3D::Vector3;
using namespace MMAP;
using VMAP::GroupModel;
using VMAP::MeshTriangle;

static int failed = 0;
static int checked = 0;

static void check(bool ok, char const* what)
{
    ++checked;
    if (!ok)
    {
        ++failed;
        printf("FAILED: %s\n", what);
    }
}

// A solid part over x x1..x2, y -5..5. Its underside runs from z1 at x1 to z2 at x2, its top lies `thick` above that.
static GroupModel part(float x1, float x2, float z1, float z2, float thick)
{
    std::vector<Vector3> v;
    for (int top = 0; top < 2; ++top)
    {
        float const up = top ? thick : 0.0f;
        v.push_back(Vector3(x1, -5, z1 + up));
        v.push_back(Vector3(x2, -5, z2 + up));
        v.push_back(Vector3(x2, 5, z2 + up));
        v.push_back(Vector3(x1, 5, z1 + up));
    }
    std::vector<MeshTriangle> t;
    // the underside is entered from below, the top is left
    t.push_back(MeshTriangle(0, 1, 2));
    t.push_back(MeshTriangle(0, 2, 3));
    t.push_back(MeshTriangle(4, 6, 5));
    t.push_back(MeshTriangle(4, 7, 6));
    G3D::AABox const box(Vector3(x1, -5, std::min(z1, z2)), Vector3(x2, 5, std::max(z1, z2) + thick));
    GroupModel group(0, 0, box);
    group.setMeshData(v, t);
    return group;
}

// The same two questions as in TerrainBuilder::loadVMap. yards 0: the building isn't listed. Ground at height 0, x and the building's sizes in yards at scale 1.
static bool removed(std::vector<GroupModel> const& parts, float x, float yards, float scale = 1.0f)
{
    Vector3 const up(0, 0, 1);
    Vector3 const spot = Vector3(x, 0.3f, kGroundLookHeight) / scale;
    for (GroupModel const& group : parts)
    {
        float outDist = -1.0f, inDist = -1.0f;
        if (group.IsUnderObject(spot, up, false, &outDist, &inDist) && !(yards > 0.0f && BuildingIsHigher(parts, spot, up, scale, yards)))
            return true;
    }
    return false;
}

static bool line(char const* text, char const* name, float yards)
{
    KeepGroundList list;
    return AddKeepGroundLine(text, list) && list.size() == 1 && list.begin()->first == name && list.begin()->second == yards;
}

static bool refused(char const* text)
{
    KeepGroundList list;
    return !AddKeepGroundLine(text, list) && list.empty();
}

int main(int, char**) // ACE wants both
{
    float const X = 10.0f;

    std::vector<GroupModel> high(1, part(0, 20, 15, 15, 1));
    check(removed(high, 9, 0), "high part, not listed: ground goes, as before");
    check(!removed(high, 9, X), "high part, listed: ground stays");
    check(!removed(high, 30, 0) && !removed(high, 30, X), "beside the building: ground stays");

    std::vector<GroupModel> low(1, part(0, 20, 3, 3, 1));
    check(removed(low, 9, 0) && removed(low, 9, X), "low part: ground goes, listed or not");

    std::vector<GroupModel> slope(1, part(0, 36, 2, 20, 1)); // underside at 2 + x / 2, so 10 yards up at x = 16
    bool same = true, unlisted = true;
    for (float x = 0.25f; x < 36; x += 0.5f)
    {
        same &= removed(slope, x, X) == (2 + x / 2 <= X);
        unlisted &= removed(slope, x, 0);
    }
    check(same, "slope from low to high: changes over at 10 yards");
    check(unlisted, "slope, not listed: ground goes everywhere");
    check(removed(slope, 15.9f, X) && !removed(slope, 16.1f, X), "slope: goes at 9.95 yards, stays at 10.05");

    std::vector<GroupModel> both(1, part(0, 20, 15, 15, 1));
    both.push_back(part(0, 8, 3, 3, 1));
    check(removed(both, 4, X) && !removed(both, 12, X), "low part under a high one: the lowest counts");
    std::swap(both[0], both[1]);
    check(removed(both, 4, X) && !removed(both, 12, X), "the same with the parts in the other order");

    std::vector<GroupModel> footing(1, part(0, 20, 15, 15, 1));
    footing.push_back(part(0, 8, -2, -2, 3)); // from 2 yards under the ground to 1 above it
    check(removed(footing, 4, X), "ground inside a low footing, under a high part: goes");

    std::vector<GroupModel> mid(1, part(0, 20, 6, 6, 1));
    check(removed(mid, 9, X) && !removed(mid, 9, X, 2) && removed(high, 5, X, 0.5f), "sizes count as they stand in the world");

    check(line("Trolltent.wmo", "trolltent.wmo", 0), "name alone");
    check(line("  1000Needlesbridge.wmo 10\r", "1000needlesbridge.wmo", 10), "name with a height, spaces, line end");
    check(line("Excavationplatform~Set1.wmo\t10.5 ", "excavationplatform.wmo", 10.5f), "~Set1 with a height with a dot");
    check(line("Farm~Human_Farm~Cd7F91Cb.wmo", "farm~human_farm~cd7f91cb.wmo", 0), "another ~ belongs to the name");
    char const* const bad[] = { "Tree.m2", "Tree.m2 10", ".wmo", "Tent.wmo10", "Tent.wmo x", "Tent.wmo 0", "Tent.wmo -3", "Tent.wmo nan", "Tent.wmo 501", "Tent.wmo 10 yards", "" };
    for (char const* text : bad)
        check(refused(text), text);
    KeepGroundList list;
    check(AddKeepGroundLine("Tent.wmo 10", list) && AddKeepGroundLine("tent~Set2.wmo 10", list) && !AddKeepGroundLine("Tent.wmo 12", list) && !AddKeepGroundLine("Tent.wmo", list), "listed twice: only with the same height");

    printf("%d of %d as expected\n", checked - failed, checked);
    return failed ? 1 : 0;
}
