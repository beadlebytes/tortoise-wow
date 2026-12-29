// One version of Detour's navmesh behind a common face, so that several versions fit into one program.
#pragma once
#include "DetourNavMesh.h"

struct MeshSide
{
    virtual ~MeshSide() {}
    virtual dtStatus Init(dtNavMeshParams const& params) = 0;
    // The data stays with the caller.
    virtual dtStatus Add(unsigned char* data, int size, dtTileRef last, dtTileRef* ref) = 0;
    virtual dtStatus Remove(dtTileRef ref, unsigned char** data, int* size) = 0;
    virtual dtMeshTile const* At(int x, int y, int layer) const = 0;
    virtual dtTileRef RefOf(dtMeshTile const* tile) const = 0;
};

// Made by run_test.py: the version before the change, the present one, and ones spoiled on purpose.
MeshSide* MakeOld();
MeshSide* MakeNew();
MeshSide* MakeBadOrder();       // the border polygons in falling order
MeshSide* MakeBadFirstEdge();   // a polygon is left after its first border edge, matching or not
MeshSide* MakeBadNoBreak();     // a polygon is not left after its first match
MeshSide* MakeBadMissing();     // the last border polygon is left out
MeshSide* MakeBadLayers();      // layers of one square get the list of one side
