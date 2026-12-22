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

#include "OfflineReadiness.h"

#include <QFileInfo>

#include "FileSystem.h"
#include "minecraft/AssetsUtils.h"
#include "minecraft/LaunchProfile.h"
#include "minecraft/MinecraftInstance.h"
#include "minecraft/PackProfile.h"

namespace OfflineReadiness {

QStringList missingLibraryFiles(MinecraftInstance* instance)
{
    const auto profile = instance->getPackProfile()->getProfile();
    const auto context = instance->runtimeContext();
    const QString localPath = instance->getLocalLibraryPath();

    QStringList files;
    QStringList natives;
    profile->getLibraryFiles(context, files, natives, localPath, instance->binRoot(), false);
    files += natives;

    auto addFiles = [&](const LibraryPtr& library, const QString& path) {
        QStringList native32;
        QStringList native64;
        library->getApplicableFiles(context, files, files, native32, native64, path);
        files += context.javaArchitecture == "32" ? native32 : native64;
    };
    for (const auto& library : profile->getMavenFiles()) {
        addFiles(library, localPath);
    }
    for (const auto& agent : profile->getAgents()) {
        addFiles(agent.library, localPath);
    }
    for (const auto& library : profile->getJarMods()) {
        addFiles(library, instance->jarModsDir());
    }

    files.removeDuplicates();
    // local libraries and jar mods can be folders
    files.removeIf([](const QString& file) {
        const QFileInfo info(file);
        return info.exists() && (!info.isFile() || info.size() > 0);
    });
    return files;
}

AssetsState checkAssets(MinecraftInstance* instance)
{
    const auto assets = instance->getPackProfile()->getProfile()->getMinecraftAssets();
    AssetsState state;
    state.indexPath = QFileInfo("assets/indexes/" + assets->id + ".json").absoluteFilePath();

    AssetsIndex index;
    state.indexUsable = QFileInfo::exists(state.indexPath) && AssetsUtils::loadAssetsIndexJson(assets->id, state.indexPath, index);
    if (!state.indexUsable) {
        return state;
    }
    state.total = index.objects.size();

    // old versions do not use the objects themselves, but copies of them which only get created when they are missing
    QString copies;
    if (index.isVirtual || index.mapToResources) {
        copies = AssetsUtils::getAssetsDir(assets->id, instance->resourcesDir()).absolutePath();
    }
    for (auto object = index.objects.cbegin(); object != index.objects.cend(); ++object) {
        if (!copies.isEmpty()) {
            const QFileInfo copy(FS::PathCombine(copies, object.key()));
            if (index.isVirtual && copy.exists()) {
                // launch only creates missing copies, it does not replace bad ones
                if (!copy.isFile() || copy.size() != object->size) {
                    state.missing.append(object.key());
                }
                continue;
            }
            if (!index.isVirtual && copy.isFile()) {
                // mapToResources copies live in the instance's resources folder and may be edited by the user
                continue;
            }
        }
        const QFileInfo file(object->getLocalPath());
        if (!file.isFile() || file.size() != object->size) {
            state.missing.append(object.key());
        }
    }
    return state;
}

bool needsForgeProcessors(const LaunchProfile& profile)
{
    return profile.getMainClass() == "io.github.zekerzhayard.forgewrapper.installer.Main";
}

}  // namespace OfflineReadiness
