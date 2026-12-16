// SPDX-License-Identifier: GPL-3.0-only
/*
 *  Prism Launcher - Minecraft Launcher
 *  Copyright (C) 2026 Octol1ttle <l1ttleofficial@outlook.com>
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

#include "EnsureOfflineLibraries.h"

#include "minecraft/PackProfile.h"

EnsureOfflineLibraries::EnsureOfflineLibraries(LaunchTask* parent, MinecraftInstance* instance) : LaunchStep(parent), m_instance(instance)
{}

void EnsureOfflineLibraries::executeTask()
{
    const auto profile = m_instance->getPackProfile()->getProfile();
    QStringList allJars;
    profile->getLibraryFiles(m_instance->runtimeContext(), allJars, allJars, m_instance->getLocalLibraryPath(), m_instance->binRoot(),
                             false);

    QStringList missing;
    for (const auto& jar : allJars) {
        if (!QFileInfo::exists(jar)) {
            missing.append(jar);
        }
    }

    if (missing.isEmpty()) {
        emitSucceeded();
        return;
    }

    emit logLine(tr("Missing libraries:"), MessageLevel::Error);
    for (const auto& jar : missing) {
        emit logLine("  " + jar, MessageLevel::Error);
    }
    const QString message =
        tr("Cannot launch in Offline Mode because %n required library file(s) are missing.\n"
           "Disable Offline Mode and launch once with an Internet connection to download them.",
           nullptr, static_cast<int>(missing.size()));
    emit logLine("\n" + message, MessageLevel::Fatal);
    emitFailed(message);
}
