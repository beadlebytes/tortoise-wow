#include "model.h"
#include "dbcfile.h"
#include "adtfile.h"
#include "modelnames.h"
#include "vmapexport.h"

#include <algorithm>
#include <stdio.h>

bool ExtractSingleModel(std::string const& path, std::string& name, StringSet& failedPaths)
{
    if (FindModelName(path, DEFAULT_SET, name))
        return !name.empty();

    std::string clientPath = ModelPath(path);
    Model mdl(clientPath);
    if (!mdl.open(failedPaths))
    {
        SetNothingToPlace(path, DEFAULT_SET);
        return false;
    }

    name = FreeModelName(path, DEFAULT_SET);
    mdl.ConvertToVMAPModel((std::string(szWorkDirWmo) + "/" + name).c_str());
    SetModelName(path, DEFAULT_SET, name);
    return true;
}

void ExtractGameobjectModels()
{
    printf("\n");
    printf("Extracting GameObject models...\n");
    DBCFile dbc("DBFilesClient\\GameObjectDisplayInfo.dbc");
    if (!dbc.open())
    {
        printf("Fatal error: Invalid GameObjectDisplayInfo.dbc file format!\n");
        exit(1);
    }

    std::string basepath = szWorkDirWmo;
    basepath += "/";
    std::string path;
    StringSet failedPaths;

    FILE* model_list = fopen((basepath + "temp_gameobject_models").c_str(), "wb");
    if (!model_list)
        Fatal("could not open %stemp_gameobject_models for writing", basepath.c_str());

    for (DBCFile::Iterator it = dbc.begin(); it != dbc.end(); ++it)
    {
        path = it->getString(1);

        if (path.length() < 4)
            continue;

        // only the extension is cleaned: the client has files with a space in the name
        char const* dot = GetExtension(GetPlainName(path.c_str()));
        if (!dot)
            continue;

        std::string extension(dot);
        strToLower(&extension[0]);

        std::string fixedName;
        bool result = false;
        if (extension == ".wmo")
        {
            result = ExtractSingleWmo(path, DEFAULT_SET, fixedName);
        }
        else // .mdx, .mdl or .m2
        {
            result = ExtractSingleModel(path, fixedName, failedPaths);
        }

        if (result)
        {
            uint32 displayId = it->getUInt(0);
            uint32 path_length = fixedName.length();
            fwrite(&displayId, sizeof(uint32), 1, model_list);
            fwrite(&path_length, sizeof(uint32), 1, model_list);
            fwrite(fixedName.c_str(), sizeof(char), path_length, model_list);
        }
    }

    CloseWritten(model_list, basepath + "temp_gameobject_models");

    if (!failedPaths.empty())
    {
        printf("Warning: Some models could not be extracted, see below\n");
        for (StringSet::const_iterator itr = failedPaths.begin(); itr != failedPaths.end(); ++itr)
            printf("Could not find file of model %s\n", itr->c_str());
        printf("A few of these warnings are expected to happen, so be not alarmed!\n");
    }

    printf("Done!\n");
}
