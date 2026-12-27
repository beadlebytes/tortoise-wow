#ifndef MMAP_SQUARE_SEAMS_H
#define MMAP_SQUARE_SEAMS_H

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "Recast.h"
#include "RecastAlloc.h"

// --joinSquares: a map tile is built in small squares, and each square simplifies its outlines on its own.
// On the line two squares share, one side can then have a corner the other lacks. Their edges differ, and
// the floor stays apart there. Here each side gets the corners of the other, wherever it has floor too.
namespace MMAP
{
    // Corners this close in height become one corner in Recast's merge step (addVertex in RecastMesh.cpp).
    static int const kSeamHeightSteps = 2;

    struct SeamCorner
    {
        int along;  // cells along the shared line
        int height; // height steps
    };

    // Part of an outline as it was before it was simplified: from this raw point on, so many points.
    struct SeamStretch
    {
        int first;
        int count;
    };

    // The raw points an edge stands for. An outline can pass the same cells on two floors, so an edge may only
    // look at its own stretch. If a point is there twice, the shortest way from p to q counts.
    inline SeamStretch seamStretch(rcContour const& cont, int const* p, int const* q)
    {
        auto same = [&cont](int i, int const* v)
        {
            int const* raw = &cont.rverts[i * 4];
            return raw[0] == v[0] && raw[1] == v[1] && raw[2] == v[2];
        };
        SeamStretch best = { 0, 0 };
        for (int i = 0; i < cont.nrverts; ++i)
        {
            if (!same(i, p))
                continue;
            for (int n = 1; n < cont.nrverts && (!best.count || n + 1 < best.count); ++n)
                if (same((i + n) % cont.nrverts, q))
                {
                    best = { i, n + 1 };
                    break;
                }
        }
        return best;
    }

    // Does this stretch of the outline run over the corner? Every cell counts, not only the simplified corners.
    inline bool seamFloorAt(rcContour const& cont, SeamStretch const& stretch, int axis, int line, SeamCorner const& corner, int& height)
    {
        int best = kSeamHeightSteps + 1;
        for (int n = 0; n < stretch.count; ++n)
        {
            int const* v = &cont.rverts[(stretch.first + n) % cont.nrverts * 4];
            if (v[axis] != line || v[2 - axis] != corner.along)
                continue;
            int const gap = std::abs(v[1] - corner.height);
            if (gap < best)
            {
                best = gap;
                height = v[1];
            }
        }
        return best <= kSeamHeightSteps;
    }

    inline std::vector<SeamCorner> seamCorners(rcContourSet const& set, int axis, int line)
    {
        std::vector<SeamCorner> corners;
        for (int c = 0; c < set.nconts; ++c)
            for (int i = 0; i < set.conts[c].nverts; ++i)
            {
                int const* v = &set.conts[c].verts[i * 4];
                if (v[axis] == line)
                    corners.push_back({ v[2 - axis], v[1] });
            }
        return corners;
    }

    // Recast later removes corners marked as border vertex. One that both sides have must stay on both.
    inline void seamKeepCorners(rcContourSet& set, int axis, int line, rcContourSet const& other, int otherLine)
    {
        for (int c = 0; c < set.nconts; ++c)
            for (int i = 0; i < set.conts[c].nverts; ++i)
            {
                int* v = &set.conts[c].verts[i * 4];
                if (v[axis] != line || !(v[3] & RC_BORDER_VERTEX))
                    continue;
                int height = 0;
                for (int o = 0; o < other.nconts; ++o)
                    if (seamFloorAt(other.conts[o], { 0, other.conts[o].nrverts }, axis, otherLine, { v[2 - axis], v[1] }, height))
                    {
                        v[3] &= ~RC_BORDER_VERTEX;
                        break;
                    }
            }
    }

    inline bool seamAddCorners(rcContourSet& set, int axis, int line, std::vector<SeamCorner> const& corners)
    {
        for (int c = 0; c < set.nconts; ++c)
        {
            rcContour& cont = set.conts[c];
            std::vector<int> verts;
            for (int i = 0; i < cont.nverts; ++i)
            {
                int const* p = &cont.verts[i * 4];
                int const* q = &cont.verts[(i + 1) % cont.nverts * 4];
                verts.insert(verts.end(), p, p + 4);
                if (p[axis] != line || q[axis] != line)
                    continue;
                int const from = p[2 - axis], to = q[2 - axis];
                SeamStretch const stretch = seamStretch(cont, p, q);
                std::vector<SeamCorner> shared; // corners of the other side that this edge runs over
                for (SeamCorner const& corner : corners)
                {
                    int height = 0;
                    if (corner.along > std::min(from, to) && corner.along < std::max(from, to) && seamFloorAt(cont, stretch, axis, line, corner, height))
                        shared.push_back({ corner.along, height });
                }
                std::sort(shared.begin(), shared.end(), [from, to](SeamCorner const& a, SeamCorner const& b) { return from < to ? a.along < b.along : a.along > b.along; });
                shared.erase(std::unique(shared.begin(), shared.end(), [](SeamCorner const& a, SeamCorner const& b) { return a.along == b.along; }), shared.end());
                for (SeamCorner const& corner : shared)
                {
                    int added[4];
                    added[axis] = line;
                    added[1] = corner.height;
                    added[2 - axis] = corner.along;
                    added[3] = p[3] & ~RC_BORDER_VERTEX;
                    verts.insert(verts.end(), added, added + 4);
                }
            }
            if (int(verts.size()) == cont.nverts * 4)
                continue;

            int* grown = (int*)rcAlloc(sizeof(int) * verts.size(), RC_ALLOC_PERM);
            if (!grown)
                return false;
            memcpy(grown, verts.data(), sizeof(int) * verts.size());
            rcFree(cont.verts);
            cont.verts = grown;
            cont.nverts = int(verts.size() / 4);
        }
        return true;
    }

    // a lies before b on the axis (0 = x, 2 = z): a's far side is b's near side.
    inline bool joinSquares(rcContourSet& a, rcContourSet& b, int axis, int size)
    {
        std::vector<SeamCorner> const ofA = seamCorners(a, axis, size);
        std::vector<SeamCorner> const ofB = seamCorners(b, axis, 0);
        seamKeepCorners(a, axis, size, b, 0);
        seamKeepCorners(b, axis, 0, a, size);
        return seamAddCorners(a, axis, size, ofB) && seamAddCorners(b, axis, 0, ofA);
    }
}

#endif
