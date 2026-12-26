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

#include "TileAssembler.h"
#include "MapTree.h"
#include "BIH.h"
#include "VMapDefinitions.h"

#include <cmath>
#include <set>
#include <iomanip>
#include <sstream>

using G3D::Vector3;
using G3D::AABox;
using G3D::inf;
using std::pair;

template<> struct BoundsTrait<VMAP::ModelSpawn*>
{
    static void getBounds(const VMAP::ModelSpawn* const& obj, G3D::AABox& out)
    {
        out = obj->getBounds();
    }
};

namespace VMAP
{
bool readChunk(FILE* rf, char* dest, const char* compare, uint32 len)
{
    if (fread(dest, sizeof(char), len, rf) != len) return false;
    return memcmp(dest, compare, len) == 0;
}

Vector3 ModelPosition::transform(const Vector3& pIn) const
{
    Vector3 out = pIn * iScale;
    out = iRotation * out;
    return out;
}

//=================================================================

TileAssembler::TileAssembler(std::string const& pSrcDirName, std::string const& pDestDirName) : iDestDir(pDestDirName), iSrcDir(pSrcDirName)
{
}

TileAssembler::~TileAssembler()
{
    // delete iCoordModelMapping;
}

// A thing with a wrong box is in the map tree but never found there
static bool isGoodBox(AABox const& box)
{
    for (int i = 0; i < 3; ++i)
        if (!std::isfinite(box.low()[i]) || !std::isfinite(box.high()[i]) || box.low()[i] > box.high()[i])
            return false;
    return true;
}

static bool closeWritten(FILE* file, std::string const& name, bool success)
{
    if (ferror(file))
        success = false;
    if (fclose(file) != 0)
        success = false;
    if (!success)
        printf("ERROR: could not write all of %s\n", name.c_str());
    return success;
}

bool TileAssembler::convertWorld2()
{
    bool success = readMapSpawns();
    if (!success)
        return false;

    // export Map data
    for (MapData::iterator map_iter = mapData.begin(); map_iter != mapData.end() && success; ++map_iter)
    {
        // build global map tree
        std::vector<ModelSpawn*> mapSpawns;
        UniqueEntryMap::iterator entry;
        printf("Calculating model bounds for map %u...\n", map_iter->first);
        for (entry = map_iter->second->UniqueEntries.begin(); entry != map_iter->second->UniqueEntries.end(); ++entry)
        {
            // M2 models don't have a bound set in WDT/ADT placement data, i still think they're not used for LoS at all on retail
            if (!(entry->second.flags & MOD_M2 ? calculateTransformedBound(entry->second) : calculateBuildingBound(entry->second)))
            {
                printf("ERROR: map %u, number %u: the model %s could not be used\n", map_iter->first, entry->first, entry->second.name.c_str());
                return false;
            }

            Vector3 const& lo = entry->second.iBound.low();
            Vector3 const& hi = entry->second.iBound.high();
            if (lo == hi || !isGoodBox(entry->second.iBound))
            {
                printf("ERROR: map %u, number %u: the box of %s is empty, upside down or not a number: %f %f %f to %f %f %f\n",
                    map_iter->first, entry->first, entry->second.name.c_str(), lo.x, lo.y, lo.z, hi.x, hi.y, hi.z);
                return false;
            }

            mapSpawns.push_back(&(entry->second));
            spawnedModelFiles.insert(entry->second.name);
        }

        printf("Creating map tree...\n");
        BIH pTree;
        pTree.build(mapSpawns, BoundsTrait<ModelSpawn*>::getBounds);

        // ===> possibly move this code to StaticMapTree class
        std::map<uint32, uint32> modelNodeIdx;
        for (uint32 i = 0; i < mapSpawns.size(); ++i)
            modelNodeIdx.insert(pair<uint32, uint32>(mapSpawns[i]->ID, i));

        // write map tree file
        std::stringstream mapfilename;
        mapfilename << iDestDir << "/" << std::setfill('0') << std::setw(3) << map_iter->first << ".vmtree";
        FILE* mapfile = fopen(mapfilename.str().c_str(), "wb");
        if (!mapfile)
        {
            printf("ERROR: cannot open %s\n", mapfilename.str().c_str());
            return false;
        }

        // general info
        if (success && fwrite(VMAP_MAGIC, 1, 8, mapfile) != 8)
            success = false;

        uint32 globalTileID = StaticMapTree::packTileID(65, 65);
        pair<TileMap::iterator, TileMap::iterator> globalRange = map_iter->second->TileEntries.equal_range(globalTileID);
        char isTiled = globalRange.first == globalRange.second; // only maps without terrain (tiles) have global WMO
    
        if (success && fwrite(&isTiled, sizeof(char), 1, mapfile) != 1)
            success = false;
        // Nodes
        if (success && fwrite("NODE", 4, 1, mapfile) != 1)
            success = false;

        if (success)
            success = pTree.writeToFile(mapfile);
        // global map spawns (WDT), if any (most instances)
        if (success && fwrite("GOBJ", 4, 1, mapfile) != 1) success = false;

        for (TileMap::iterator glob = globalRange.first; glob != globalRange.second && success; ++glob)
            success = ModelSpawn::writeToFile(mapfile, map_iter->second->UniqueEntries[glob->second]);

        if (!closeWritten(mapfile, mapfilename.str(), success))
            return false;

        // <====

        // write map tile files, similar to ADT files, only with extra BSP tree node info
        TileMap& tileEntries = map_iter->second->TileEntries;
        TileMap::iterator tile;
        for (tile = tileEntries.begin(); tile != tileEntries.end(); ++tile)
        {
            const ModelSpawn& spawn = map_iter->second->UniqueEntries[tile->second];
            if (spawn.flags & MOD_WORLDSPAWN)           // WDT spawn, saved as tile 65/65 currently...
                continue;

            uint32 nSpawns = tileEntries.count(tile->first);
            std::stringstream tilefilename;
            tilefilename.fill('0');
            tilefilename << iDestDir << "/" << std::setw(3) << map_iter->first << "_";
            uint32 x, y;
            StaticMapTree::unpackTileID(tile->first, x, y);
            tilefilename << std::setw(2) << x << "_" << std::setw(2) << y << ".vmtile";
            FILE* tilefile = fopen(tilefilename.str().c_str(), "wb");
            if (!tilefile)
            {
                printf("ERROR: cannot open %s\n", tilefilename.str().c_str());
                return false;
            }
            // file header
            if (success && fwrite(VMAP_MAGIC, 1, 8, tilefile) != 8) success = false;
            // write number of tile spawns
            if (success && fwrite(&nSpawns, sizeof(uint32), 1, tilefile) != 1) success = false;
            // write tile spawns
            for (uint32 s = 0; s < nSpawns; ++s)
            {
                if (s)
                    ++tile;

                if (tile == tileEntries.end())
                    break;

                const ModelSpawn& spawn2 = map_iter->second->UniqueEntries[tile->second];
                success = success && ModelSpawn::writeToFile(tilefile, spawn2);
                // MapTree nodes to update when loading tile:
                std::map<uint32, uint32>::iterator nIdx = modelNodeIdx.find(spawn2.ID);
                if (success && fwrite(&nIdx->second, sizeof(uint32), 1, tilefile) != 1) success = false;
            }

            if (!closeWritten(tilefile, tilefilename.str(), success))
                return false;
        }
        // break; // test, extract only first map; TODO: remvoe this line
    }

    // add an object models, listed in temp_gameobject_models file
    if (!exportGameobjectModels())
        return false;

    // export objects
    std::cout << "\nConverting Model Files" << std::endl;
    for (const auto& spawnedModelFile : spawnedModelFiles)
    {
        std::cout << "Converting " << spawnedModelFile << std::endl;
        if (!convertRawFile(spawnedModelFile))
        {
            printf("ERROR: could not convert the model %s\n", spawnedModelFile.c_str());
            return false;
        }
    }

    // cleanup:
    for (auto& map_iter : mapData)
        delete map_iter.second;

    return success;
}

// Neighbour tiles list the same thing twice, with small rounding differences, and in a few places a yard or three apart.
// The client shows one of the two, so they are one thing here as well.
static float const SAME_THING_YARDS = 5.0f;

static bool isSameThing(ModelSpawn const& a, ModelSpawn const& b)
{
    return a.name == b.name && (a.iPos - b.iPos).squaredLength() < SAME_THING_YARDS * SAME_THING_YARDS;
}

bool TileAssembler::readMapSpawns()
{
    std::string fname = iSrcDir + "/dir_bin";
    FILE* dirf = fopen(fname.c_str(), "rb");
    if (!dirf)
    {
        printf("Could not read dir_bin file!\n");
        return false;
    }

    printf("Read coordinate mapping...\n");
    uint32 mapID = 0, tileX = 0, tileY = 0;
    ModelSpawn spawn;

    // Turtle's new zones use placement numbers that old zones have already. Those things wait here until all numbers of the
    // map are known, then they get a free one. Nothing but these files uses the number.
    struct Renamed
    {
        ModelSpawn spawn;
        std::set<uint32> tiles;
    };
    std::map<uint32, std::map<uint32, std::vector<Renamed>>> numberTaken;   // map, old number

    while (!feof(dirf))
    {
        // read mapID, tileX, tileY, Flags, adtID, ID, Pos, Rot, Scale, Bound_lo, Bound_hi, name
        size_t check = fread(&mapID, 1, sizeof(uint32), dirf);
        if (check == 0) // EoF...
            break;

        check += fread(&tileX, 1, sizeof(uint32), dirf);
        check += fread(&tileY, 1, sizeof(uint32), dirf);
        if (check != 3 * sizeof(uint32) || !ModelSpawn::readFromFile(dirf, spawn))
        {
            printf("ERROR: %s ends in the middle of a placement\n", fname.c_str());
            fclose(dirf);
            return false;
        }

        MapSpawns* current;
        MapData::iterator map_iter = mapData.find(mapID);
        if (map_iter == mapData.end())
        {
            printf("spawning Map %u\n", mapID);
            mapData[mapID] = current = new MapSpawns();
        }
        else
            current = (*map_iter).second;

        uint32 const tileID = StaticMapTree::packTileID(tileX, tileY);
        UniqueEntryMap::iterator first = current->UniqueEntries.insert(pair<uint32, ModelSpawn>(spawn.ID, spawn)).first;
        if (isSameThing(first->second, spawn))
        {
            current->TileEntries.insert(pair<uint32, uint32>(tileID, spawn.ID));
            continue;
        }

        std::vector<Renamed>& others = numberTaken[mapID][spawn.ID];
        size_t i = 0;
        while (i < others.size() && !isSameThing(others[i].spawn, spawn))
            ++i;
        if (i == others.size())
        {
            others.push_back(Renamed());
            others[i].spawn = spawn;
        }
        others[i].tiles.insert(tileID);
    }

    bool success = (ferror(dirf) == 0);
    fclose(dirf);

    if (mapData.empty())
    {
        printf("ERROR: %s has no placements\n", fname.c_str());
        return false;
    }

    for (auto& perMap : numberTaken)
    {
        MapSpawns* current = mapData[perMap.first];
        uint32 freeNumber = 1, count = 0;
        for (auto& perNumber : perMap.second)
        {
            for (Renamed& other : perNumber.second)
            {
                while (current->UniqueEntries.count(freeNumber))
                    ++freeNumber;
                other.spawn.ID = freeNumber;
                current->UniqueEntries.insert(pair<uint32, ModelSpawn>(freeNumber, other.spawn));
                for (uint32 tileID : other.tiles)
                    current->TileEntries.insert(pair<uint32, uint32>(tileID, freeNumber));
                ++count;
            }
        }
        printf("Map %u: %u things had a placement number that was taken, they got a new one\n", perMap.first, count);
    }

    return success;
}

bool TileAssembler::calculateTransformedBound(ModelSpawn& spawn)
{
    std::string modelFilename = iSrcDir + "/" + spawn.name;
    ModelPosition modelPosition;
    modelPosition.iDir = spawn.iRot;
    modelPosition.iScale = spawn.iScale;
    modelPosition.init();

    WorldModel_Raw raw_model;
    if (!raw_model.Read(modelFilename.c_str()))
        return false;

    uint32 groups = raw_model.groupsArray.size();
    if (groups != 1)
    {
        printf("ERROR: %s does not seem to be a M2 model\n", modelFilename.c_str());
        return false;
    }

    AABox modelBound;
    bool boundEmpty = true;
    for (uint32 g = 0; g < groups; ++g) // should be only one for M2 files...
    {
        std::vector<Vector3>& vertices = raw_model.groupsArray[g].vertexArray;

        if (vertices.empty())
        {
            printf("ERROR: %s has nothing solid in it\n", modelFilename.c_str());
            return false;
        }

        uint32 nvectors = vertices.size();
        for (uint32 i = 0; i < nvectors; ++i)
        {
            Vector3 v = modelPosition.transform(vertices[i]);
            if (boundEmpty)
                modelBound = AABox(v, v), boundEmpty = false;
            else
                modelBound.merge(v);
        }
    }

    spawn.iBound = modelBound + spawn.iPos;
    spawn.flags |= MOD_HAS_BOUND;
    return true;
}

// The box in the client's map file only tells the client when to load the building: a few have no size there and others leave
// walls out. The client then works out the box that it tests against from the model's own box, and so do we.
bool TileAssembler::calculateBuildingBound(ModelSpawn& spawn)
{
    std::map<std::string, AABox>::iterator known = buildingBounds.find(spawn.name);
    if (known == buildingBounds.end())
    {
        WorldModel_Raw raw_model;
        if (!raw_model.Read((iSrcDir + "/" + spawn.name).c_str()))
            return false;
        // the corners below would turn an upside down box into a good one
        if (!isGoodBox(raw_model.bounds))
        {
            printf("ERROR: the box in the model %s is upside down or not a number\n", spawn.name.c_str());
            return false;
        }
        known = buildingBounds.insert(pair<std::string, AABox>(spawn.name, raw_model.bounds)).first;
    }

    ModelPosition modelPosition;
    modelPosition.iDir = spawn.iRot;
    modelPosition.iScale = spawn.iScale;
    modelPosition.init();

    AABox const& box = known->second;
    AABox placed;
    for (int i = 0; i < 8; ++i)
    {
        Vector3 const corner = modelPosition.transform(Vector3(i & 1 ? box.high().x : box.low().x,
            i & 2 ? box.high().y : box.low().y, i & 4 ? box.high().z : box.low().z));
        if (i)
            placed.merge(corner);
        else
            placed = AABox(corner, corner);
    }

    spawn.iBound = placed + spawn.iPos;
    spawn.flags |= MOD_HAS_BOUND;
    return true;
}

struct WMOLiquidHeader
{
    int xverts, yverts, xtiles, ytiles;
    float pos_x;
    float pos_y;
    float pos_z;
    short type;
};
//=================================================================
bool TileAssembler::convertRawFile(std::string const& pModelFilename)
{
    std::string filename = iSrcDir;
    if (filename.length() > 0)
        filename.append("/");

    filename.append(pModelFilename);

    WorldModel_Raw raw_model;
    if (!raw_model.Read(filename.c_str()))
        return false;

    // write WorldModel
    WorldModel model;
    model.setRootWmoID(raw_model.RootWMOID);
    if (!raw_model.groupsArray.empty())
    {
        std::vector<GroupModel> groupsArray;

        uint32 groups = raw_model.groupsArray.size();
        for (uint32 g = 0; g < groups; ++g)
        {
            GroupModel_Raw& raw_group = raw_model.groupsArray[g];
            groupsArray.push_back(GroupModel(raw_group.mogpflags, raw_group.GroupWMOID, raw_group.bounds));
            groupsArray.back().setMeshData(raw_group.vertexArray, raw_group.triangles);
            groupsArray.back().setLiquidData(raw_group.liquid);
        }

        model.setGroupModels(groupsArray);
    }

    // read back, so that a file cut short by a full disk does not go unnoticed
    std::string const written = iDestDir + "/" + pModelFilename + ".vmo";
    WorldModel readBack;
    if (model.writeFile(written) && readBack.readFile(written))
        return true;

    printf("ERROR: could not write all of %s\n", written.c_str());
    return false;
}

bool TileAssembler::exportGameobjectModels()
{
    std::string const listName = iSrcDir + "/" + GAMEOBJECT_MODELS;
    FILE* model_list = fopen(listName.c_str(), "rb");
    if (!model_list)
    {
        printf("ERROR: cannot open %s\n", listName.c_str());
        return false;
    }

    std::string const copyName = iDestDir + "/" + GAMEOBJECT_MODELS;
    FILE* model_list_copy = fopen(copyName.c_str(), "wb");
    if (!model_list_copy)
    {
        printf("ERROR: cannot open %s\n", copyName.c_str());
        fclose(model_list);
        return false;
    }

    uint32 name_length, displayId;
    char buff[500];
    bool success = true;
    while (fread(&displayId, sizeof(uint32), 1, model_list) == 1)
    {
        if (fread(&name_length, sizeof(uint32), 1, model_list) != 1 || name_length >= sizeof(buff) ||
            fread(&buff, sizeof(char), name_length, model_list) != name_length)
        {
            printf("ERROR: %s does not add up\n", listName.c_str());
            success = false;
            break;
        }

        std::string model_name(buff, name_length);

        WorldModel_Raw raw_model;
        if (!raw_model.Read((iSrcDir + "/" + model_name).c_str()))
        {
            printf("ERROR: display %u: the model %s could not be read\n", displayId, model_name.c_str());
            success = false;
            break;
        }

        spawnedModelFiles.insert(model_name);

        AABox bounds;
        bool boundEmpty = true;
        for (auto& g : raw_model.groupsArray)
        {
            std::vector<Vector3>& vertices = g.vertexArray;

            uint32 nvectors = vertices.size();
            for (uint32 i = 0; i < nvectors; ++i)
            {
                Vector3& v = vertices[i];
                if (boundEmpty)
                    bounds = AABox(v, v), boundEmpty = false;
                else
                    bounds.merge(v);
            }
        }

        fwrite(&displayId, sizeof(uint32), 1, model_list_copy);
        fwrite(&name_length, sizeof(uint32), 1, model_list_copy);
        fwrite(&buff, sizeof(char), name_length, model_list_copy);
        fwrite(&bounds.low(), sizeof(Vector3), 1, model_list_copy);
        fwrite(&bounds.high(), sizeof(Vector3), 1, model_list_copy);
    }

    fclose(model_list);
    return closeWritten(model_list_copy, copyName, true) && success;
}

// temporary use defines to simplify read/check code (close file and return at fail)
#define READ_OR_RETURN(V,S) if(fread((V), (S), 1, rf) != 1) { \
                                    fclose(rf); printf("readfail, op = %i\n", readOperation); return(false); }
#define CMP_OR_RETURN(V,S)  if(strcmp((V),(S)) != 0)        { \
                                    fclose(rf); printf("cmpfail, %s!=%s\n", V, S);return(false); }

bool GroupModel_Raw::Read(FILE* rf)
{
    char blockId[5];
    blockId[4] = 0;
    int blocksize;
    int readOperation = 0;

    READ_OR_RETURN(&mogpflags, sizeof(uint32));
    READ_OR_RETURN(&GroupWMOID, sizeof(uint32));

    Vector3 vec1, vec2;
    READ_OR_RETURN(&vec1, sizeof(Vector3));
    READ_OR_RETURN(&vec2, sizeof(Vector3));
    bounds.set(vec1, vec2);

    READ_OR_RETURN(&liquidflags, sizeof(uint32));

    // will this ever be used? what is it good for anyway??
    uint32 branches;
    READ_OR_RETURN(&blockId, 4);
    CMP_OR_RETURN(blockId, "GRP ");
    READ_OR_RETURN(&blocksize, sizeof(int));
    READ_OR_RETURN(&branches, sizeof(uint32));
    for (uint32 b = 0; b < branches; ++b)
    {
        uint32 indexes;
        // indexes for each branch (not used jet)
        READ_OR_RETURN(&indexes, sizeof(uint32));
    }

    // ---- indexes
    READ_OR_RETURN(&blockId, 4);
    CMP_OR_RETURN(blockId, "INDX");
    READ_OR_RETURN(&blocksize, sizeof(int));
    uint32 nindexes;
    READ_OR_RETURN(&nindexes, sizeof(uint32));

    if (nindexes > 0)
    {
        uint16* indexarray = new uint16[nindexes];
        if (fread(indexarray, nindexes * sizeof(uint16), 1, rf) != 1)
        {
            fclose(rf);
            delete[] indexarray;
            printf("readfail, op = %i\n", readOperation);
            return false;
        }
    
        triangles.reserve(nindexes / 3);
    
        for (uint32 i = 0; i < nindexes; i += 3)
            triangles.push_back(MeshTriangle(indexarray[i], indexarray[i + 1], indexarray[i + 2]));

        delete[] indexarray;
    }

    // ---- vectors
    READ_OR_RETURN(&blockId, 4);
    CMP_OR_RETURN(blockId, "VERT");
    READ_OR_RETURN(&blocksize, sizeof(int));
    uint32 nvectors;
    READ_OR_RETURN(&nvectors, sizeof(uint32));

    if (nvectors > 0)
    {
        float* vectorarray = new float[nvectors * 3];
        if (fread(vectorarray, nvectors * sizeof(float) * 3, 1, rf) != 1)
        {
            fclose(rf);
            delete[] vectorarray;
            printf("readfail, op = %i\n", readOperation);
            return false;
        }

        for (uint32 i = 0; i < nvectors; ++i)
            vertexArray.push_back(Vector3(vectorarray + 3 * i));

        delete[] vectorarray;
    }

    // ----- liquid
    liquid = nullptr;
    if (liquidflags & 1)
    {
        WMOLiquidHeader hlq;
        READ_OR_RETURN(&blockId, 4);
        CMP_OR_RETURN(blockId, "LIQU");
        READ_OR_RETURN(&blocksize, sizeof(int));
        READ_OR_RETURN(&hlq, sizeof(WMOLiquidHeader));
        liquid = new WmoLiquid(hlq.xtiles, hlq.ytiles, Vector3(hlq.pos_x, hlq.pos_y, hlq.pos_z), hlq.type);
        uint32 size = hlq.xverts * hlq.yverts;
        READ_OR_RETURN(liquid->GetHeightStorage(), size * sizeof(float));
        size = hlq.xtiles * hlq.ytiles;
        READ_OR_RETURN(liquid->GetFlagsStorage(), size);
    }

    return true;
}

GroupModel_Raw::~GroupModel_Raw()
{
    delete liquid;
}

bool WorldModel_Raw::Read(const char* path)
{
    FILE* rf = fopen(path, "rb");
    if (!rf)
    {
        printf("ERROR: Can't open raw model file: %s\n", path);
        return false;
    }

    char ident[8];
    int readOperation = 0;

    READ_OR_RETURN(&ident, 8);
    CMP_OR_RETURN(ident, RAW_VMAP_MAGIC);

    // we have to read one int. This is needed during the export and we have to skip it here
    uint32 tempNVectors;
    READ_OR_RETURN(&tempNVectors, sizeof(tempNVectors));

    uint32 groups;
    READ_OR_RETURN(&groups, sizeof(uint32));
    READ_OR_RETURN(&RootWMOID, sizeof(uint32));

    Vector3 low, high;
    READ_OR_RETURN(&low, sizeof(Vector3));
    READ_OR_RETURN(&high, sizeof(Vector3));
    bounds = AABox(low, high);

    groupsArray.resize(groups);

    bool succeed = true;
    for (uint32 g = 0; g < groups && succeed; ++g)
        succeed = groupsArray[g].Read(rf);

    if (succeed)
        fclose(rf);
    return succeed;
}
// drop of temporary use defines
#undef READ_OR_RETURN
#undef CMP_OR_RETURN
}
