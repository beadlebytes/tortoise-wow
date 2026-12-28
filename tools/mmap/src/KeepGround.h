/*
 * This file is part of the CMaNGOS Project. See AUTHORS file for Copyright information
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

#ifndef _MMAP_KEEP_GROUND_H
#define _MMAP_KEEP_GROUND_H

#include <algorithm>
#include <cctype>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "WorldModel.h"

// --keepGroundUnder: building models that keep the ground under them.
namespace MMAP
{
    // The builder looks up from this far above the ground.
    float const kGroundLookHeight = 0.2f;

    // Model name -> yards. 0: all ground under the model stays. More: only ground whose lowest building part is more than this far above it.
    typedef std::map<std::string, float> KeepGroundList;

    // Lower case, without a "~Set<number>" ending: "Dsnightelfsmallhouse2~Set1.wmo" -> "dsnightelfsmallhouse2.wmo".
    // Any other "~" belongs to the name: Farm~Human_Farm~Cd7F91Cb.wmo is not Farm.wmo.
    inline std::string KeepGroundName(std::string name)
    {
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        size_t const set = name.rfind("~set");
        size_t const ext = name.rfind('.');
        if (set != std::string::npos && ext != std::string::npos && ext > set + 4 && name.find_first_not_of("0123456789", set + 4) == ext)
            name.erase(set, ext - set);
        return name;
    }

    // One line of the list, "Trolltent.wmo" or "1000Needlesbridge.wmo 10". False: not such a line, or the model is listed already with another height.
    inline bool AddKeepGroundLine(std::string const& line, KeepGroundList& list)
    {
        std::string lower = line;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        size_t const ext = lower.rfind(".wmo");
        size_t const first = lower.find_first_not_of(" \t\r");
        if (ext == std::string::npos || first >= ext)
            return false;
        // the name on its own: the dot in "10.5" is no file ending
        std::string const name = KeepGroundName(lower.substr(first, ext + 4 - first));
        std::string const rest = lower.substr(ext + 4);
        float yards = 0.0f;
        if (rest.find_first_not_of(" \t\r") != std::string::npos)
        {
            if (rest[0] != ' ' && rest[0] != '\t')
                return false;
            std::istringstream fields(rest);
            std::string more;
            // not over 0: a 0 written by mistake would keep all ground
            if (!(fields >> yards) || !(yards > 0.0f && yards <= 500.0f) || fields >> more)
                return false;
        }
        return list.insert(std::make_pair(name, yards)).first->second == yards;
    }

    // Is every part of the building above this spot more than `yards` over the ground? True as well with no part above it.
    // spot: in the model's own space, kGroundLookHeight over the ground, as for IsUnderObject.
    inline bool BuildingIsHigher(std::vector<VMAP::GroupModel> const& parts, G3D::Vector3 const& spot, G3D::Vector3 const& up, float scale, float yards)
    {
        for (std::vector<VMAP::GroupModel>::const_iterator it = parts.begin(); it != parts.end(); ++it)
        {
            float distances[2] = { -1.0f, -1.0f }; // nearest surface seen from its front, and from its back; -1: none
            it->IsUnderObject(spot, up, false, &distances[0], &distances[1]);
            for (float distance : distances)
                if (distance >= 0.0f && distance * scale + kGroundLookHeight <= yards)
                    return false;
        }
        return true;
    }
}

#endif
