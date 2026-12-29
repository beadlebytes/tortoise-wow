// Included by the small files run_test.py writes, each with its own SIDE and DETOUR_SOURCE.
// Every name DetourNavMesh.cpp gives to the linker gets the name of the version.
#define SIDE_CAT2(a, b) a##b
#define SIDE_CAT(a, b) SIDE_CAT2(a, b)
#define dtNavMesh SIDE_CAT(NavMesh_, SIDE)
#define dtAllocNavMesh SIDE_CAT(AllocNavMesh_, SIDE)
#define dtFreeNavMesh SIDE_CAT(FreeNavMesh_, SIDE)
#define overlapSlabs SIDE_CAT(overlapSlabs_, SIDE)
#define computeTileHash SIDE_CAT(computeTileHash_, SIDE)
#define allocLink SIDE_CAT(allocLink_, SIDE)
#define freeLink SIDE_CAT(freeLink_, SIDE)

#include DETOUR_SOURCE
#include "mesh_side.h"

namespace
{
struct Side final : MeshSide
{
    dtNavMesh mesh;
    dtStatus Init(dtNavMeshParams const& params) override { return mesh.init(&params); }
    dtStatus Add(unsigned char* data, int size, dtTileRef last, dtTileRef* ref) override { return mesh.addTile(data, size, 0, last, ref); }
    dtStatus Remove(dtTileRef ref, unsigned char** data, int* size) override { return mesh.removeTile(ref, data, size); }
    dtMeshTile const* At(int x, int y, int layer) const override { return mesh.getTileAt(x, y, layer); }
    dtTileRef RefOf(dtMeshTile const* tile) const override { return mesh.getTileRef(tile); }
};
}

MeshSide* SIDE_CAT(Make, SIDE)() { return new Side; }
