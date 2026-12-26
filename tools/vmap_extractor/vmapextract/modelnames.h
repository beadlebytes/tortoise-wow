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

#ifndef MODELNAMES_H
#define MODELNAMES_H

#include <string>

// Which server file holds which client model. A model is known by its full path in the client, because the client has
// different models with the same file name in different folders.
// The first model with a file name gets that plain name; a later one gets its folder and a code made from its path
// added ("Farm~Human_Farm~Cd7F91Cb.wmo"). A building placed with another furniture set than the first one has a file of its
// own for it ("Farm~Set2.wmo"), unless that set adds nothing solid. So the names depend on the order of extraction, which is always the same:
// buildings archive by archive, then small objects map by map, then the models of GameObjectDisplayInfo.dbc.

// Furniture set of a building. The client always shows the first one, and also the one that the placement names.
// Small objects and the models of GameObjectDisplayInfo.dbc have only this one.
int const DEFAULT_SET = 0;

// The path the client opens: backslashes, and .m2 for the .mdx or .mdl that the client files say.
std::string ModelPath(std::string const& path);

// False if this model did not come by yet. The name is empty if there is nothing to place: the client has no such model,
// or it is not solid. Such a model must never fall back to its plain file name, which may belong to a solid one.
bool FindModelName(std::string const& path, int set, std::string& name);

// A server file name that no other model has. It is taken once SetModelName is called with it.
// Of a building the default set must have its name first.
std::string FreeModelName(std::string const& path, int set);
void SetModelName(std::string const& path, int set, std::string const& name);
void SetNothingToPlace(std::string const& path, int set);
void SetSameAsDefault(std::string const& path, int set);    // this set adds nothing solid

void PrintModelNames();

#endif
