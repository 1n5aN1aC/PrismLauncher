// SPDX-License-Identifier: GPL-3.0-only
/*
 *  Prism Launcher - Minecraft Launcher
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, version 3.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#pragma once

#include <QList>
#include <QString>

#include "meta/Index.h"
#include "minecraft/ModLoaderType.h"

struct ResolvedLoaderVersion {
    ModLoaderType loader;
    QString uid;
    QString version;
};

namespace LoaderVersionResolver {

//! Returns the installable modloader types (those with a metadata componentId).
QList<ModLoaderType> installableLoaders();

//! Resolves the latest recommended version of every installable modloader for the given Minecraft version.
QList<ResolvedLoaderVersion> resolveAllForVersion(Meta::Index* index, const QString& mcVersion);

}  // namespace LoaderVersionResolver
