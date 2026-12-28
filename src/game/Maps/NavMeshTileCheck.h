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

#ifndef _NAV_MESH_TILE_CHECK_H
#define _NAV_MESH_TILE_CHECK_H

// Whether the bytes of a navmesh square can be handed to Detour. dtNavMesh::addTile checks the magic, the version and
// whether the place is free, and trusts everything else: a wrong count or index in the data is a crash, then or at the
// first path through it. At startup that means a server that does not start; in a running one it must be found before.
//
// Detour's headers and the standard library only: tools/navmesh_swap/test_navmesh_swap.cpp runs it without the game.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

#include "Detour/Include/DetourNavMesh.h"

namespace MMAP
{
    namespace TileCheck
    {
        inline bool Fail(std::string& why, char const* what, long long got, long long limit)
        {
            char text[160];
            std::snprintf(text, sizeof(text), "%s (%lld, limit %lld)", what, got, limit);
            why = text;
            return false;
        }

        inline bool AllFinite(float const* values, size_t count)
        {
            for (size_t i = 0; i < count; ++i)
                if (!std::isfinite(values[i]))
                    return false;
            return true;
        }

        // data/size: a square's Detour data, without the MmapTileHeader. tileX, tileY: where the navmesh has the square
        // (dtNavMesh::calcTileLoc). data must be aligned for a float. Not one byte is changed. why: set on false.
        inline bool Check(unsigned char const* data, size_t size, int tileX, int tileY, dtNavMeshParams const& params, std::string& why)
        {
            size_t const headerSize = sizeof(dtMeshHeader); // every block is a multiple of 4, as addTile rounds them
            if (!data || size < headerSize)
                return Fail(why, "too short for a square's header", static_cast<long long>(size), static_cast<long long>(headerSize));

            dtMeshHeader const& h = *reinterpret_cast<dtMeshHeader const*>(data);
            if (h.magic != DT_NAVMESH_MAGIC)
                return Fail(why, "not Detour data: wrong magic", h.magic, DT_NAVMESH_MAGIC);
            if (h.version != DT_NAVMESH_VERSION)
                return Fail(why, "wrong Detour version", h.version, DT_NAVMESH_VERSION);
            if (h.x != tileX || h.y != tileY)
            {
                char text[160];
                std::snprintf(text, sizeof(text), "the data is of another square (navmesh place %d,%d, this one is %d,%d)", h.x, h.y, tileX, tileY);
                why = text;
                return false;
            }
            if (h.layer != 0)
                return Fail(why, "not on layer 0", h.layer, 0);

            // The counts. 0x7fff: a polygon's neighbour is a number of 15 bits (the 16th means "border").
            if (h.polyCount <= 0 || h.polyCount > 0x7fff)
                return Fail(why, "polygon count", h.polyCount, 0x7fff);
            if (h.vertCount <= 0 || h.vertCount > 0xffff)
                return Fail(why, "vertex count", h.vertCount, 0xffff);
            // addTile writes to links[maxLinkCount - 1]
            if (h.maxLinkCount <= 0)
                return Fail(why, "no room for links", h.maxLinkCount, 1);
            if (h.detailMeshCount < 0 || h.detailVertCount < 0 || h.detailTriCount < 0 || h.bvNodeCount < 0 || h.offMeshConCount < 0)
                return Fail(why, "a negative count in the header", -1, 0);
            if (h.offMeshBase != h.polyCount - h.offMeshConCount || h.offMeshBase < 0)
                return Fail(why, "first off-mesh polygon", h.offMeshBase, h.polyCount - h.offMeshConCount);
            if (h.detailMeshCount != h.offMeshBase)
                return Fail(why, "height meshes against ground polygons", h.detailMeshCount, h.offMeshBase);

            // The blocks in addTile's order; 64 bits, so no count can wrap the sum.
            uint64_t const vertsAt = headerSize;
            uint64_t const polysAt = vertsAt + sizeof(float) * 3 * uint64_t(h.vertCount);
            uint64_t const linksAt = polysAt + sizeof(dtPoly) * uint64_t(h.polyCount);
            uint64_t const detailMeshesAt = linksAt + sizeof(dtLink) * uint64_t(h.maxLinkCount);
            uint64_t const detailVertsAt = detailMeshesAt + sizeof(dtPolyDetail) * uint64_t(h.detailMeshCount);
            uint64_t const detailTrisAt = detailVertsAt + sizeof(float) * 3 * uint64_t(h.detailVertCount);
            uint64_t const bvTreeAt = detailTrisAt + 4 * uint64_t(h.detailTriCount);
            uint64_t const offMeshAt = bvTreeAt + sizeof(dtBVNode) * uint64_t(h.bvNodeCount);
            uint64_t const endAt = offMeshAt + sizeof(dtOffMeshConnection) * uint64_t(h.offMeshConCount);
            if (endAt != size)
                return Fail(why, "the counts in the header do not add up to the size", static_cast<long long>(size), static_cast<long long>(endAt));

            float const* const verts = reinterpret_cast<float const*>(data + vertsAt);
            dtPoly const* const polys = reinterpret_cast<dtPoly const*>(data + polysAt);
            dtPolyDetail const* const detailMeshes = reinterpret_cast<dtPolyDetail const*>(data + detailMeshesAt);
            float const* const detailVerts = reinterpret_cast<float const*>(data + detailVertsAt);
            unsigned char const* const detailTris = data + detailTrisAt;
            dtBVNode const* const bvTree = reinterpret_cast<dtBVNode const*>(data + bvTreeAt);
            dtOffMeshConnection const* const offMeshCons = reinterpret_cast<dtOffMeshConnection const*>(data + offMeshAt);

            if (!AllFinite(verts, size_t(h.vertCount) * 3) || !AllFinite(detailVerts, size_t(h.detailVertCount) * 3) ||
                !AllFinite(h.bmin, 3) || !AllFinite(h.bmax, 3) || !std::isfinite(h.walkableHeight) ||
                !std::isfinite(h.walkableRadius) || !std::isfinite(h.walkableClimb) || !std::isfinite(h.bvQuantFactor))
                return Fail(why, "a coordinate that is not a number", 0, 0);

            // The box lies over its own square (60 live squares: 0.001 yd off at most).
            float const minX = params.orig[0] + tileX * params.tileWidth;
            float const minZ = params.orig[2] + tileY * params.tileHeight;
            if (std::fabs(h.bmin[0] - minX) > 1.0f || std::fabs(h.bmin[2] - minZ) > 1.0f ||
                std::fabs(h.bmax[0] - minX - params.tileWidth) > 1.0f || std::fabs(h.bmax[2] - minZ - params.tileHeight) > 1.0f)
                return Fail(why, "its box is not over its square", static_cast<long long>(h.bmin[0]), static_cast<long long>(minX));

            uint64_t edges = 0;
            for (int i = 0; i < h.polyCount; ++i)
            {
                dtPoly const& poly = polys[i];
                bool const offMesh = i >= h.offMeshBase;
                if (poly.getType() != (offMesh ? DT_POLYTYPE_OFFMESH_CONNECTION : DT_POLYTYPE_GROUND))
                    return Fail(why, "type of polygon", i, h.offMeshBase);
                if (offMesh ? poly.vertCount != 2 : (poly.vertCount < 3 || poly.vertCount > DT_VERTS_PER_POLYGON))
                    return Fail(why, "corners of a polygon", poly.vertCount, DT_VERTS_PER_POLYGON);
                for (int j = 0; j < poly.vertCount; ++j)
                {
                    if (poly.verts[j] >= h.vertCount)
                        return Fail(why, "a polygon's vertex", poly.verts[j], h.vertCount);
                    unsigned short const nei = poly.neis[j];
                    if (nei & DT_EXT_LINK)
                    {
                        if ((nei & 0x7fff) > 7)
                            return Fail(why, "a polygon's border side", nei & 0x7fff, 7);
                    }
                    else if (nei > h.polyCount)
                        return Fail(why, "a polygon's neighbour", nei, h.polyCount);
                    if (nei)
                        ++edges;
                }
            }
            // Detour drops a link without a word when the room is used up.
            if (edges > uint64_t(h.maxLinkCount))
                return Fail(why, "too little room for the links of its own polygons", static_cast<long long>(edges), h.maxLinkCount);

            for (int i = 0; i < h.detailMeshCount; ++i)
            {
                dtPolyDetail const& detail = detailMeshes[i];
                if (uint64_t(detail.vertBase) + detail.vertCount > uint64_t(h.detailVertCount))
                    return Fail(why, "a height mesh's vertices", detail.vertBase, h.detailVertCount);
                if (uint64_t(detail.triBase) + detail.triCount > uint64_t(h.detailTriCount))
                    return Fail(why, "a height mesh's triangles", detail.triBase, h.detailTriCount);
                // Detour looks for the nearest edge among these triangles, for a point beside the polygon only among
                // those with a border edge, and reads through a null pointer when there is none.
                bool border = false;
                for (unsigned int t = detail.triBase; t < detail.triBase + detail.triCount; ++t)
                    for (int k = 0; k < 3; ++k)
                        border = border || (dtGetDetailTriEdgeFlags(detailTris[size_t(t) * 4 + 3], k) & DT_DETAIL_EDGE_BOUNDARY) != 0;
                if (!border)
                    return Fail(why, "a polygon without a height triangle at its border", i, h.detailMeshCount);
                int const corners = polys[i].vertCount + detail.vertCount;
                for (unsigned int t = detail.triBase; t < detail.triBase + detail.triCount; ++t)
                    for (int k = 0; k < 3; ++k)
                        if (detailTris[size_t(t) * 4 + k] >= corners)
                            return Fail(why, "a height triangle's corner", detailTris[size_t(t) * 4 + k], corners);
            }

            // A search steps one node on, or by -i where the box does not match: at least one, never past the end.
            for (int i = 0; i < h.bvNodeCount; ++i)
            {
                long long const node = bvTree[i].i;
                if (node >= 0 ? node >= h.polyCount : i - node > h.bvNodeCount)
                    return Fail(why, "a node of the search tree", node, h.bvNodeCount);
            }

            for (int i = 0; i < h.offMeshConCount; ++i)
            {
                dtOffMeshConnection const& con = offMeshCons[i];
                if (con.poly < h.offMeshBase || con.poly >= h.polyCount)
                    return Fail(why, "an off-mesh link's polygon", con.poly, h.polyCount);
                if (!AllFinite(con.pos, 6) || !std::isfinite(con.rad))
                    return Fail(why, "an off-mesh link that is not a number", i, h.offMeshConCount);
            }
            return true;
        }
    }
}

#endif  // _NAV_MESH_TILE_CHECK_H
