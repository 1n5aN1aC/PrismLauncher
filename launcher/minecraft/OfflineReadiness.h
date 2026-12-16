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

#include <QString>
#include <QStringList>

class LaunchProfile;
class MinecraftInstance;

/// Checks whether everything needed to launch an instance without an Internet connection is present
namespace OfflineReadiness {

struct AssetsState {
    QString indexPath;
    bool indexUsable = false;
    qsizetype total = 0;
    QStringList missing;  //!< names of the objects which are missing, or incomplete

    bool isComplete() const { return indexUsable && missing.isEmpty(); }
};

/// Paths of missing libraries, natives, the game itself, Java agents, jar mods, and files needed by installers
QStringList missingLibraryFiles(MinecraftInstance* instance);

AssetsState checkAssets(MinecraftInstance* instance);

/// Forge and NeoForge generate parts of the game when they are installed. Only ForgeProcessorsTask can tell whether that has been done.
bool needsForgeProcessors(const LaunchProfile& profile);

}  // namespace OfflineReadiness
