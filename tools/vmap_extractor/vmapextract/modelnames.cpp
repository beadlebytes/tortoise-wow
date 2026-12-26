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

#include "modelnames.h"
#include "adtfile.h"
#include "vmapexport.h"

#include <cctype>
#include <cstdio>
#include <map>
#include <utility>

typedef std::pair<std::string, int> ModelKey;               // path in lower case, furniture set

static std::map<ModelKey, std::string> nameOfModel;
static std::map<std::string, ModelKey> modelOfName;         // name in lower case: Windows does not tell Farm.wmo from farm.wmo
static unsigned int doubleNames = 0;
static unsigned int otherSets = 0;

static std::string Lower(std::string s)
{
    for (size_t i = 0; i < s.length(); ++i)
        s[i] = char(tolower((unsigned char)s[i]));
    return s;
}

static ModelKey KeyOf(std::string const& path, int set)
{
    return ModelKey(Lower(ModelPath(path)), set);
}

std::string ModelPath(std::string const& path)
{
    std::string result(path);
    for (size_t i = 0; i < result.length(); ++i)
        if (result[i] == '/')
            result[i] = '\\';

    size_t const len = result.length();
    std::string const extension = len >= 4 ? Lower(result.substr(len - 4)) : "";
    if (extension == ".mdx" || extension == ".mdl")
        result.replace(len - 4, 4, ".m2");
    return result;
}

// The spelling the server files always had: Capital_First, no spaces
static std::string CleanName(std::string name)
{
    if (name.length() > 3)
    {
        fixnamen(&name[0], name.length());
        fixname2(&name[0], name.length());
    }
    return name;
}

bool FindModelName(std::string const& path, int set, std::string& name)
{
    std::map<ModelKey, std::string>::const_iterator itr = nameOfModel.find(KeyOf(path, set));
    if (itr == nameOfModel.end())
        return false;
    name = itr->second;
    return true;
}

std::string FreeModelName(std::string const& path, int set)
{
    ModelKey const key = KeyOf(path, set);
    if (set != DEFAULT_SET)
    {
        std::string name;
        if (!FindModelName(path, DEFAULT_SET, name) || name.empty())
            Fatal("%s has no file for its first furniture set, but one is asked for set %d", key.first.c_str(), set);
        size_t const dot = name.rfind('.');
        return name.substr(0, dot) + "~Set" + std::to_string(set) + (dot == std::string::npos ? "" : name.substr(dot));
    }

    size_t const slash = key.first.rfind('\\');
    std::string const file = slash == std::string::npos ? key.first : key.first.substr(slash + 1);
    std::string const plain = CleanName(file);
    if (modelOfName.find(Lower(plain)) == modelOfName.end())
        return plain;

    std::string folder = slash == std::string::npos ? "" : key.first.substr(0, slash);
    folder = folder.substr(folder.rfind('\\') + 1);        // npos + 1 is 0: the path has one folder
    unsigned int code = 2166136261u;                        // FNV-1a
    for (size_t i = 0; i < key.first.length(); ++i)
        code = (code ^ (unsigned char)key.first[i]) * 16777619u;
    char codeText[16];
    sprintf(codeText, "~%08x", code);
    size_t const dot = file.rfind('.');
    return CleanName(file.substr(0, dot) + "~" + folder + codeText + (dot == std::string::npos ? "" : file.substr(dot)));
}

void SetModelName(std::string const& path, int set, std::string const& name)
{
    ModelKey const key = KeyOf(path, set);
    if (!modelOfName.insert(std::make_pair(Lower(name), key)).second)
        Fatal("two models would share the file %s:\n  %s\n  %s", name.c_str(), modelOfName[Lower(name)].first.c_str(), key.first.c_str());
    nameOfModel[key] = name;
    if (set != DEFAULT_SET)
        ++otherSets;
    else if (name.find('~') != std::string::npos)
    {
        ++doubleNames;
        printf("\nFile name used twice: %s is written as %s\n", key.first.c_str(), name.c_str());
    }
}

void SetNothingToPlace(std::string const& path, int set)
{
    nameOfModel[KeyOf(path, set)].clear();
}

void SetSameAsDefault(std::string const& path, int set)
{
    nameOfModel[KeyOf(path, set)] = nameOfModel[KeyOf(path, DEFAULT_SET)];
}

void PrintModelNames()
{
    printf("%u models written, %u of them under a longer name because another model has the same file name\n", (unsigned int)modelOfName.size(), doubleNames);
    printf("%u of them are buildings with another furniture set\n", otherSets);
    unsigned int nothing = 0;
    for (std::map<ModelKey, std::string>::const_iterator itr = nameOfModel.begin(); itr != nameOfModel.end(); ++itr)
        nothing += itr->second.empty();
    printf("%u models have nothing to place: not solid, or not in the client\n", nothing);
}
