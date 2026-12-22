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

#include "FileSystem.h"
#include "minecraft/OfflineReadiness.h"
#include "minecraft/PackProfile.h"
#include "minecraft/update/ForgeProcessorsTask.h"
#include "ui/dialogs/CustomMessageBox.h"

EnsureOfflineLibraries::EnsureOfflineLibraries(LaunchTask* parent, MinecraftInstance* instance) : LaunchStep(parent), m_instance(instance)
{}

void EnsureOfflineLibraries::executeTask()
{
    const QStringList missing = OfflineReadiness::missingLibraryFiles(m_instance);
    if (missing.isEmpty()) {
        checkAssets();
        return;
    }

    emit logLine(tr("Missing or empty libraries:"), MessageLevel::Error);
    for (const auto& jar : missing) {
        emit logLine("  " + jar, MessageLevel::Error);
    }
    const QString message =
        tr("Cannot launch in Offline Mode because %n required library file(s) are missing or empty.\n"
           "Run \"Verify and repair offline readiness...\" to check and repair files, or disable Offline Mode and launch once with an "
           "Internet connection to download them.",
           nullptr, static_cast<int>(missing.size()));
    emit logLine("\n" + message, MessageLevel::Fatal);
    emitFailed(message);
}

bool EnsureOfflineLibraries::confirmProblem(const QString& title, const QString& problem, const QString& details)
{
    const QString message =
        problem + '\n'
        + tr("Run \"Verify and repair offline readiness...\" to check and repair files, or disable Offline Mode and launch once with an "
             "Internet connection to download missing ones.");
    emit logLine(message, MessageLevel::Error);

    auto* dialog = CustomMessageBox::selectable(nullptr, title, message + "\n\n" + tr("Launch anyway?"), QMessageBox::Warning,
                                                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (!details.isEmpty()) {
        dialog->setDetailedText(details);
    }
    const bool launchAnyway = dialog->exec() == QMessageBox::Yes;
    if (!isRunning()) {
        return false;
    }
    if (!launchAnyway) {
        emitFailed(message);
    }
    return launchAnyway;
}

void EnsureOfflineLibraries::checkAssets()
{
    const auto assets = OfflineReadiness::checkAssets(m_instance);
    if (!assets.isComplete()) {
        QString problem;
        if (!assets.indexUsable) {
            emit logLine(tr("Missing or damaged asset index:\n  %1").arg(assets.indexPath), MessageLevel::Error);
            problem = tr("The list of game assets (sounds, languages, etc.) is missing. The game may not start, or run without them.");
        } else {
            constexpr qsizetype maxListed = 20;
            emit logLine(tr("Missing assets:"), MessageLevel::Error);
            for (const auto& name : assets.missing.first(std::min(assets.missing.size(), maxListed))) {
                emit logLine("  " + name, MessageLevel::Error);
            }
            if (assets.missing.size() > maxListed) {
                emit logLine("  ...", MessageLevel::Error);
            }
            problem = tr("%1 of %2 game assets (sounds, languages, etc.) are missing. The game will run without them.")
                          .arg(assets.missing.size())
                          .arg(assets.total);
        }
        if (!confirmProblem(tr("Missing game assets"), problem)) {
            return;
        }
    }
    checkForgeProcessors();
}

void EnsureOfflineLibraries::checkForgeProcessors()
{
    if (!OfflineReadiness::needsForgeProcessors(*m_instance->getPackProfile()->getProfile())) {
        emitSucceeded();
        return;
    }

    // The same happens when the game starts, but there missing files cause an error which does not help anyone. It is done quickly if
    // there is nothing left to do, and nothing is downloaded.
    emit logLine(tr("Checking the Forge/NeoForge installation..."), MessageLevel::Launcher);
    auto processors = makeShared<ForgeProcessorsTask>(m_instance);
    processors->setOffline(true);
    processors->setJavaPath(FS::ResolveExecutable(m_instance->settings()->get("JavaPath").toString()));
    connect(processors.get(), &Task::succeeded, this, &EnsureOfflineLibraries::emitSucceeded);
    connect(processors.get(), &Task::aborted, this, &EnsureOfflineLibraries::emitAborted);
    connect(processors.get(), &Task::failed, this, [this](const QString& reason) {
        emit logLine(reason, MessageLevel::Error);
        if (confirmProblem(tr("Incomplete Forge/NeoForge installation"),
                           tr("The Forge/NeoForge installation is incomplete, or could not be checked. The game will probably not start."),
                           reason)) {
            emitSucceeded();
        }
    });
    m_processors = processors;
    m_processors->start();
}

bool EnsureOfflineLibraries::abort()
{
    return m_processors && m_processors->abort();
}
