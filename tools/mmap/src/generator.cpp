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

#include "MMapCommon.h"
#include "MapBuilder.h"
#include "KeepGround.h"

#include <fstream>
#include <set>
#include <sstream>

#ifdef WIN32
#include <direct.h>
#endif

extern bool gForceOutput;
extern float gFloorUnderEdge;
extern float gDetailDistance;
extern std::vector<MMAP::DetailArea> gDetailAreas;
extern bool gDetailAreasGiven;
extern bool gDetailCorners;
extern bool gDoNotFilterDeepWater;
extern std::string gMapSettingsFilename;
extern MMAP::KeepGroundList gKeepGroundUnder;

using namespace MMAP;

// one building model per line, such as Trolltent.wmo, or with a height, 1000Needlesbridge.wmo 10; empty lines and lines starting with # are left out
bool loadKeepGroundUnder(char const* path)
{
    std::ifstream file(path);
    std::string line;
    while (std::getline(file, line))
    {
        if (line.compare(0, 3, "\xEF\xBB\xBF") == 0) // written with a byte order mark
            line.erase(0, 3);
        size_t const first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line[first] == '#')
            continue;
        if (!AddKeepGroundLine(line, gKeepGroundUnder))
        {
            printf("--keepGroundUnder: '%s' is not a building model (.wmo), alone or with a height over 0 up to 500, or it is listed twice with different heights\n", line.c_str());
            return false;
        }
    }
    if (gKeepGroundUnder.empty())
    {
        printf("--keepGroundUnder: no building models in '%s'\n", path);
        return false;
    }
    printf("Ground stays under %u building models\n", uint32(gKeepGroundUnder.size()));
    return true;
}

bool validDetailDistance(float yards)
{
    return yards >= 0.25f && yards <= 2.0f;
}

// one place per line: map x1 y1 x2 y2 distance, then anything; empty lines and lines starting with # are left out
bool loadDetailAreas(char const* path)
{
    std::ifstream file(path);
    if (!file)
    {
        printf("--detailAreas: can't open '%s'\n", path);
        return false;
    }
    std::string line;
    while (std::getline(file, line))
    {
        if (line.compare(0, 3, "\xEF\xBB\xBF") == 0) // written with a byte order mark
            line.erase(0, 3);
        size_t const first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line[first] == '#')
            continue;
        std::istringstream fields(line);
        DetailArea area;
        float x1, y1, x2, y2;
        if (!(fields >> area.map >> x1 >> y1 >> x2 >> y2 >> area.distance) || x1 == x2 || y1 == y2 || !validDetailDistance(area.distance))
        {
            printf("--detailAreas: '%s' is not 'map x1 y1 x2 y2 distance' with a distance from 0.25 to 2\n", line.c_str());
            return false;
        }
        area.minX = rcMin(x1, x2);
        area.maxX = rcMax(x1, x2);
        area.minY = rcMin(y1, y2);
        area.maxY = rcMax(y1, y2);
        gDetailAreas.push_back(area);
    }
    gDetailAreasGiven = true;
    printf("%u places with their own height distance\n", uint32(gDetailAreas.size()));
    return true;
}

bool checkDirectories(bool debugOutput)
{
    vector<string> dirFiles;

    if (getDirContents(dirFiles, "maps") == LISTFILE_DIRECTORY_NOT_FOUND || !dirFiles.size())
    {
        printf("'maps' directory is empty or does not exist\n");
        return false;
    }

    dirFiles.clear();
    if (getDirContents(dirFiles, "vmaps", "*.vmtree") == LISTFILE_DIRECTORY_NOT_FOUND || !dirFiles.size())
    {
        printf("'vmaps' directory is empty or does not exist\n");
        return false;
    }

    dirFiles.clear();
    if (getDirContents(dirFiles, "mmaps") == LISTFILE_DIRECTORY_NOT_FOUND)
    {
        printf("'mmaps' directory does not exist\n");
#ifndef WIN32
		mkdir("mmaps", 0777);
#else
		_mkdir("mmaps");
#endif
    }

    dirFiles.clear();
    if (debugOutput)
    {
        if (getDirContents(dirFiles, "meshes") == LISTFILE_DIRECTORY_NOT_FOUND)
        {
            printf("'meshes' directory does not exist (no place to put debugOutput files)\n");
            return false;
        }
    }

    return true;
}

void printUsage()
{
    printf("Generator command line args\n\n");
    printf("-? or /? or -h : This help\n");
    printf("[#] : Build only the map specified by #.\n");
    printf("--maxAngle [#] : Max walkable inclination angle\n");
    printf("--tile [#,#] : Build the specified tile\n");
    printf("--skipLiquid [true|false] : liquid data for maps\n");
    printf("--skipContinents [true|false] : skip continents\n");
    printf("--skipJunkMaps [true|false] : junk maps include some unused\n");
    printf("--skipBattlegrounds [true|false] : does not include PVP arenas\n");
    printf("--debugOutput [true|false] : create debugging files for use with RecastDemo\n");
    printf("--bigBaseUnit [true|false] : Generate tile/map using bigger basic unit.\n");
    printf("--quick : Does not remove undermap positions ... But generates way more quickly.\n");
    printf("--silent : Make script friendly. No wait for user input, error, completion.\n");
    printf("--force : Generate mmtiles even if it's already exist.\n");
    printf("--doNotFilterDeepWater : Generate navmesh on deep water.\n");
    printf("--floorUnderEdge [#] : Keep floor walkable under an edge at most this many yards above it, 0 to 1 (default 0 = off). Rounded down to height steps: 0.25 yards on maps 0 and 1, 0.1 elsewhere; under one step it is off.\n");
    printf("--keepGroundUnder [file.*] : List of building models (.wmo), one per line, that keep the ground under them: tents, bridges, platforms. A ~Set1, ~Set2 ending doesn't count. With a number behind the model, only ground more than that many yards below the lowest part of the building over it stays. Without this option, ground under any building is removed.\n");
    printf("--detailDistance [#] : Yards between the points where the floor height is measured, 0.25 to 2 (default 2). Floor narrower than twice this gets no height points inside. Changes heights only, not where bots can walk.\n");
    printf("--detailAreas [file.*] : Places with their own --detailDistance, one per line: map x1 y1 x2 y2 distance (a box in game coordinates). It counts for every 21 yard block that the box reaches into, if it is smaller than --detailDistance.\n");
    printf("--detailCorners : Check the heights along an edge of a piece of floor against its corners as they are in the finished map, and add height points where they differ. With --detailAreas only in the blocks of the listed places.\n");
    printf("--offMeshInput [file.*] : Path to file containing off mesh connections data.\n\n");
    printf("Example:\nmovemapgen (generate all mmap with default arg\n"
           "movemapgen 0 (generate map 0)\n"
           "movemapgen 0 --tile 34,46 (builds only tile 34,46 of map 0)\n\n");
    printf("Please read readme file for more information and examples.\n");
}

bool handleArgs(int argc, char** argv,
                int& mapnum,
                int& tileX,
                int& tileY,
                float& maxAngle,
                bool& skipLiquid,
                bool& skipContinents,
                bool& skipJunkMaps,
                bool& skipBattlegrounds,
                bool& debugOutput,
                bool& silent,
                bool& bigBaseUnit,
                bool &quick,
                char*& offMeshInputPath)
{
    char* param = nullptr;
    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "--maxAngle") == 0)
        {
            param = argv[++i];
            if (!param)
                return false;

            float maxangle = atof(param);
            if (maxangle <= 90.f && maxangle >= 45.f)
                maxAngle = maxangle;
            else
                printf("invalid option for '--maxAngle', using default\n");
        }
        else if (strcmp(argv[i], "--tile") == 0)
        {
            param = argv[++i];
            if (!param)
                return false;

            char* stileX = strtok(param, ",");
            char* stileY = strtok(nullptr, ",");
            int tilex = atoi(stileX);
            int tiley = atoi(stileY);

            if ((tilex > 0 && tilex < 64) || (tilex == 0 && strcmp(stileX, "0") == 0))
                tileX = tilex;
            if ((tiley > 0 && tiley < 64) || (tiley == 0 && strcmp(stileY, "0") == 0))
                tileY = tiley;

            if (tileX < 0 || tileY < 0)
            {
                printf("invalid tile coords.\n");
                return false;
            }
        }
        else if (strcmp(argv[i], "--skipLiquid") == 0)
        {
            param = argv[++i];
            if (!param)
                return false;

            if (strcmp(param, "true") == 0)
                skipLiquid = true;
            else if (strcmp(param, "false") == 0)
                skipLiquid = false;
            else
                printf("invalid option for '--skipLiquid', using default\n");
        }
        else if (strcmp(argv[i], "--skipContinents") == 0)
        {
            param = argv[++i];
            if (!param)
                return false;

            if (strcmp(param, "true") == 0)
                skipContinents = true;
            else if (strcmp(param, "false") == 0)
                skipContinents = false;
            else
                printf("invalid option for '--skipContinents', using default\n");
        }
        else if (strcmp(argv[i], "--skipJunkMaps") == 0)
        {
            param = argv[++i];
            if (!param)
                return false;

            if (strcmp(param, "true") == 0)
                skipJunkMaps = true;
            else if (strcmp(param, "false") == 0)
                skipJunkMaps = false;
            else
                printf("invalid option for '--skipJunkMaps', using default\n");
        }
        else if (strcmp(argv[i], "--skipBattlegrounds") == 0)
        {
            param = argv[++i];
            if (!param)
                return false;

            if (strcmp(param, "true") == 0)
                skipBattlegrounds = true;
            else if (strcmp(param, "false") == 0)
                skipBattlegrounds = false;
            else
                printf("invalid option for '--skipBattlegrounds', using default\n");
        }
        else if (strcmp(argv[i], "--debugOutput") == 0)
        {
            param = argv[++i];
            if (!param)
                return false;

            if (strcmp(param, "true") == 0)
                debugOutput = true;
            else if (strcmp(param, "false") == 0)
                debugOutput = false;
            else
                printf("invalid option for '--debugOutput', using default true\n");
        }
        else if (strcmp(argv[i], "--silent") == 0)
        {
            silent = true;
        }
		else if (strcmp(argv[i], "--force") == 0)
		{
			gForceOutput = true;
		}
		else if (strcmp(argv[i], "--doNotFilterDeepWater") == 0)
		{
            gDoNotFilterDeepWater = true;
		}
        else if (strcmp(argv[i], "--quick") == 0)
        {
            quick = true;
        }
        else if (strcmp(argv[i], "--bigBaseUnit") == 0)
        {
            param = argv[++i];
            if (!param)
                return false;

            if (strcmp(param, "true") == 0)
                bigBaseUnit = true;
            else if (strcmp(param, "false") == 0)
                bigBaseUnit = false;
            else
                printf("invalid option for '--bigBaseUnit', using default false\n");
        }
        else if (strcmp(argv[i], "--floorUnderEdge") == 0)
        {
            param = argv[++i];
            if (!param)
                return false;

            char* end = nullptr;
            float yards = strtof(param, &end);
            if (end == param || *end || !(yards >= 0.f && yards <= 1.f))
            {
                printf("invalid option for '--floorUnderEdge'\n");
                return false;
            }
            gFloorUnderEdge = yards;
        }
        else if (strcmp(argv[i], "--detailDistance") == 0)
        {
            param = argv[++i];
            if (!param)
                return false;

            char* end = nullptr;
            float yards = strtof(param, &end);
            if (end == param || *end || !validDetailDistance(yards))
            {
                printf("invalid option for '--detailDistance'\n");
                return false;
            }
            gDetailDistance = yards;
        }
        else if (strcmp(argv[i], "--detailCorners") == 0)
            gDetailCorners = true;
        else if (strcmp(argv[i], "--detailAreas") == 0)
        {
            param = argv[++i];
            if (!param || !loadDetailAreas(param))
                return false;
        }
        else if (strcmp(argv[i], "--keepGroundUnder") == 0)
        {
            param = argv[++i];
            if (!param || !loadKeepGroundUnder(param))
                return false;
        }
        else if (strcmp(argv[i], "--offMeshInput") == 0)
        {
            param = argv[++i];
            if (!param)
                return false;

            offMeshInputPath = param;
        }
		else if (strcmp(argv[i], "--settingsInput") == 0)
		{
		    param = argv[++i];
		    if (!param)
			    return false;

            gMapSettingsFilename = param;
		}
        else if ((strcmp(argv[i], "-?") == 0) || (strcmp(argv[i], "/?") == 0) || (strcmp(argv[i], "-h") == 0))
        {
            printUsage();
            exit(1);
        }
        else
        {
            int map = atoi(argv[i]);
            if (map > 0 || (map == 0 && (strcmp(argv[i], "0") == 0)))
                mapnum = map;
            else
            {
                printf("invalid map id\n");
                return false;
            }
        }
    }

    return true;
}

int finish(const char* message, int returnValue)
{
    printf("%s", message);
    getchar();
    return returnValue;
}

int main(int argc, char** argv)
{
    int mapnum = -1;
    float maxAngle = 60.0f;
    int tileX = -1, tileY = -1;
    bool skipLiquid = false,
         skipContinents = false,
         skipJunkMaps = true,
         skipBattlegrounds = false,
         debugOutput = false,
         silent = false,
         bigBaseUnit = false,
         quick = false;
    char* offMeshInputPath = nullptr;

    bool validParam = handleArgs(argc, argv, mapnum,
                                 tileX, tileY, maxAngle,
                                 skipLiquid, skipContinents, skipJunkMaps, skipBattlegrounds,
                                 debugOutput, silent, bigBaseUnit, quick, offMeshInputPath);

    if (!validParam)
        return silent ? -1 : finish("You have specified invalid parameters (use -? for more help)", -1);

    if (mapnum == -1 && debugOutput)
    {
        if (silent)
            return -2;

        printf("You have specified debug output, but didn't specify a map to generate.\n");
        printf("This will generate debug output for ALL maps.\n");
        printf("Are you sure you want to continue? (y/n) ");
        if (getchar() != 'y')
            return 0;
    }

    if (!checkDirectories(debugOutput))
        return silent ? -3 : finish("Press any key to close...", -3);

    MMAP::gMMapBuilderConfig.LoadConfigIfExist();

    MapBuilder builder(skipLiquid, skipContinents, skipJunkMaps, skipBattlegrounds, debugOutput, bigBaseUnit, quick, offMeshInputPath);

    if (tileX > -1 && tileY > -1 && mapnum >= 0)
    {
        builder.buildSingleTile(mapnum, tileX, tileY);
    }
    else if (mapnum >= 0)
    {
        builder.buildMap(uint32(mapnum));
		builder.StartupAsyncBuilders();
		builder.WaitForAllTilesToBeBuild();
		builder.ShutdownAsyncBuilders();
    }
    else
    {
        builder.buildAllMaps();
        builder.buildTransports();
    }

    while (builder.IsBusy())
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    }


    return silent ? 1 : finish("Movemap build is complete!", 1);
}
