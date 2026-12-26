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

#ifndef VMAPEXPORT_H
#define VMAPEXPORT_H

#include <cstdio>
#include <string>
#include <set>
#include <vector>

typedef unsigned int uint32;
typedef std::set<std::string> StringSet;

enum ModelFlags
{
    MOD_M2 = 1,
    MOD_WORLDSPAWN = 1 << 1,
    MOD_HAS_BOUND = 1 << 2,
    MOD_NO_BREAK_LOS = 1 << 3,
};

class ModelLOSMgr
{
    public:
        class LosModificator
        {
            public:
            bool operator<(LosModificator const& b) const { return id < b.id; }
            bool enable;
            uint32 id;
            std::string filename;
        };
        static std::vector<LosModificator> modificators;
        static bool IsLOSEnabled(uint32 spawnId, std::string model);
        static bool Load();
};

extern const char* szWorkDirWmo;
extern const char* szRawVMAPMagic;                          // vmap magic string for extracted raw vmap data

// Prints the message and ends the program with exit code 1: no map data is better than half of it.
void Fatal(const char* format, ...);
// Ends the program if a part of the file was not written.
void CloseWritten(FILE* file, std::string const& name);

bool FileExists(const char* file);
void strToLower(char* str);

/* Writes the model unless that is done already, and stores the name of its server file in name.
 * @param path = full path of the model in the client
 * @param set = furniture set that the placement names; the file holds this one and the first one
 * @return false: nothing to place, name is empty; the client has no such model, or not a whole one, or it is not solid
 */
bool ExtractSingleWmo(std::string const& path, int set, std::string& name);

/* The same for a small object.
 * @param failedPaths = Set to collect errors
 */
bool ExtractSingleModel(std::string const& path, std::string& name, StringSet& failedPaths);

void ExtractGameobjectModels();

#endif
