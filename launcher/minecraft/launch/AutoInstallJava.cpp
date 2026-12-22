// SPDX-License-Identifier: GPL-3.0-only
/*
 *  Prism Launcher - Minecraft Launcher
 *  Copyright (c) 2023-2024 Trial97 <alexandru.tripon97@gmail.com>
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
 *
 * This file incorporates work covered by the following copyright and
 * permission notice:
 *
 *      Copyright 2013-2021 MultiMC Contributors
 *
 *      Licensed under the Apache License, Version 2.0 (the "License");
 *      you may not use this file except in compliance with the License.
 *      You may obtain a copy of the License at
 *
 *          http://www.apache.org/licenses/LICENSE-2.0
 *
 *      Unless required by applicable law or agreed to in writing, software
 *      distributed under the License is distributed on an "AS IS" BASIS,
 *      WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *      See the License for the specific language governing permissions and
 *      limitations under the License.
 */

#include "AutoInstallJava.h"
#include <QDir>
#include <QFileInfo>
#include <memory>

#include "Application.h"
#include "FileSystem.h"
#include "Json.h"
#include "MessageLevel.h"
#include "QObjectPtr.h"
#include "SysInfo.h"
#include "java/JavaInstall.h"
#include "java/JavaInstallList.h"
#include "java/JavaUtils.h"
#include "java/JavaVersion.h"
#include "java/download/InstallRuntimeTask.h"
#include "launch/steps/CheckJava.h"
#include "meta/Index.h"
#include "minecraft/MinecraftInstance.h"
#include "minecraft/PackProfile.h"
#include "net/Mode.h"
namespace {
// Returns a path relative to the data dir when it sits inside the managed Java directory
// (and that directory itself sits inside the data dir). We avoid FS::NormalizePath because
// it does a plain prefix match without a path separator and ignores case on all platforms.
QString toPortableJavaPath(const QString& path)
{
    const QString absPath = QFileInfo(path).absoluteFilePath();
    const QString javaRoot = QDir(APPLICATION->javaPath()).absolutePath();
    const QString dataRoot = QDir::currentPath();
#ifdef Q_OS_WIN
    constexpr auto caseSensitivity = Qt::CaseInsensitive;
#else
    constexpr auto caseSensitivity = Qt::CaseSensitive;
#endif
    const QString javaPrefix = javaRoot.endsWith('/') ? javaRoot : javaRoot + '/';
    const QString dataPrefix = dataRoot.endsWith('/') ? dataRoot : dataRoot + '/';
    if (!absPath.startsWith(javaPrefix, caseSensitivity) || !absPath.startsWith(dataPrefix, caseSensitivity)) {
        return path;
    }
    QString relative = QDir::current().relativeFilePath(absPath);
    if (!relative.contains('/')) {
        // Ensure FS::ResolveExecutable treats it as a path rather than a PATH lookup.
        relative.prepend("./");
    }
    return relative;
}

bool isManagedJavaPath(const QString& javaPath)
{
    const QString absPath = QFileInfo(javaPath).absoluteFilePath();
    const QString javaRoot = QDir(APPLICATION->javaPath()).absolutePath();
    const QString javaPrefix = javaRoot.endsWith('/') ? javaRoot : javaRoot + '/';
#ifdef Q_OS_WIN
    return absPath.startsWith(javaPrefix, Qt::CaseInsensitive);
#else
    return absPath.startsWith(javaPrefix, Qt::CaseSensitive);
#endif
}
}  // namespace

AutoInstallJava::AutoInstallJava(LaunchTask* parent, Net::Mode mode)
    : LaunchStep(parent), m_instance(m_parent->instance()), m_supported_arch(SysInfo::getSupportedJavaArchitecture()), m_mode(mode) {};

void AutoInstallJava::executeTask()
{
    auto* settings = m_instance->settings();

    const auto autoSwitch = APPLICATION->settings()->get("AutomaticJavaSwitch").toBool();
    const auto autoDownload = m_mode == Net::Mode::Online && APPLICATION->settings()->get("AutomaticJavaDownload").toBool();
    const auto alreadyHasJava = settings->get("OverrideJavaLocation").toBool() && QFileInfo::exists(settings->get("JavaPath").toString());
    if (alreadyHasJava && settings->get("AutomaticJava").toBool()) {
        const auto javaPath = settings->get("JavaPath").toString();
        const auto portable = toPortableJavaPath(javaPath);
        if (portable != javaPath) {
            settings->set("JavaPath", portable);
        }
    }
    // Only auto-update if:
    const auto autoUpdate = APPLICATION->settings()->get("AutomaticJavaUpdate").toBool() &&  // It has been explicitly enabled
                            autoDownload &&                                                  // We are allowed to download Java
                            settings->get("AutomaticJava").toBool();  // This launch step has (probably) ran before and installed Java
    m_shouldCheckForUpdate = autoUpdate;
    if (!autoSwitch) {
        emitSucceeded();
        return;
    }
    if (alreadyHasJava && !autoUpdate) {
        const auto javaPath = settings->get("JavaPath").toString();
        // A runtime installed by us may have been left incomplete, or got damaged since. In that case pick another one, or reinstall it.
        const bool managed = settings->get("AutomaticJava").toBool() && isManagedJavaPath(javaPath);
        const auto signature = CheckJava::signature(javaPath);
        const bool verified = !signature.isEmpty() && signature == settings->get("JavaSignature").toString();
        if (!managed || (verified && Java::looksComplete(javaPath))) {
            emitSucceeded();
            return;
        }
        checkInstalledRuntime(javaPath, [this](bool works) {
            if (works) {
                emitSucceeded();
            } else {
                selectJava();
            }
        });
        return;
    }
    selectJava();
}

void AutoInstallJava::checkInstalledRuntime(const QString& javaPath, const std::function<void(bool)>& callback)
{
    Java::checkRuntime(javaPath, this, [this, javaPath, callback](bool works) {
        if (!isRunning()) {
            return;
        }
        if (!works) {
            emit logLine(tr("The automatically installed Java at %1 is damaged.").arg(javaPath), MessageLevel::Warning);
            m_damagedJavas.append(QFileInfo(javaPath));
        }
        callback(works);
    });
}

void AutoInstallJava::selectJava()
{
    const auto autoDownload = m_mode == Net::Mode::Online && APPLICATION->settings()->get("AutomaticJavaDownload").toBool();
    auto* packProfile = m_instance->getPackProfile();
    auto compatibleJavaMajors = packProfile->getProfile()->getCompatibleJavaMajors();
    auto pinnedJavas = Json::toMap(APPLICATION->settings()->get("PinnedJavaPaths").toString());

    // java installations the user pinned to a specific major in the global settings win over
    // both the detected installations and the Mojang downloads
    for (int major : compatibleJavaMajors) {
        auto pinned = pinnedJavas.value(QString::number(major)).toString();
        if (pinned.isEmpty()) {
            continue;
        }
        auto resolved = FS::ResolveExecutable(pinned);
        if (resolved.isNull()) {
            emit logLine(tr("The Java %1 path pinned in the settings does not exist: %2").arg(major).arg(pinned), MessageLevel::Warning);
            continue;
        }
        if (m_damagedJavas.contains(QFileInfo(resolved))) {
            continue;
        }
        setJavaPath(resolved);
        return;
    }
    if (!autoDownload) {
        useLocalJava();
        return;
    }
    if (m_supported_arch.isEmpty()) {
        emit logLine(tr("Your system (%1-%2) is not compatible with automatic Java installation. Using the default Java path.")
                         .arg(SysInfo::currentSystem(), SysInfo::useQTForArch()),
                     MessageLevel::Warning);
        useDefaultJava();
        return;
    }
    auto wantedJavaName = packProfile->getProfile()->getCompatibleJavaName();
    if (wantedJavaName.isEmpty()) {
        emit logLine(tr("Your meta information is out of date or doesn't have the information necessary to determine what installation of "
                        "Java should be used. "
                        "Using the default Java path."),
                     MessageLevel::Warning);
        useDefaultJava();
        return;
    }
    QDir javaDir(APPLICATION->javaPath());
    auto relativeBinary = FS::PathCombine(wantedJavaName, "bin", JavaUtils::javaExecutable);
    auto wantedJavaPath = javaDir.absoluteFilePath(relativeBinary);
    if (!QFileInfo::exists(wantedJavaPath)) {
        loadJavaMetadata();
        return;
    }
    checkInstalledRuntime(wantedJavaPath, [this](bool works) {
        m_hasWorkingRuntime = works;
        if (works && !m_shouldCheckForUpdate) {
            setJavaPathFromPartial();
            return;
        }
        if (works) {
            emit logLine(tr("Automatic Java updates are enabled"), MessageLevel::Launcher);
        }
        loadJavaMetadata();
    });
}

void AutoInstallJava::loadJavaMetadata()
{
    auto versionList = APPLICATION->metadataIndex()->get("net.minecraft.java");
    m_current_task = versionList->getLoadTask();
    connect(m_current_task.get(), &Task::succeeded, this, &AutoInstallJava::tryNextMajorJava);
    connect(m_current_task.get(), &Task::failed, this, [this](const QString& reason) {
        // Don't always hard-error when we're checking for an update or offline, since we can proceed with local Java
        if (m_hasWorkingRuntime) {
            emit logLine(tr("Unable to check for Java updates: %1").arg(reason), MessageLevel::Warning);
            setJavaPathFromPartial();
        } else {
            emit logLine(tr("Unable to download Java metadata (%1); falling back to local Java.").arg(reason), MessageLevel::Warning);
            useLocalJava();
        }
    });
    connect(m_current_task.get(), &Task::progress, this, &AutoInstallJava::setProgress);
    connect(m_current_task.get(), &Task::stepProgress, this, &AutoInstallJava::propagateStepProgress);
    connect(m_current_task.get(), &Task::status, this, &AutoInstallJava::setStatus);
    connect(m_current_task.get(), &Task::details, this, &AutoInstallJava::setDetails);
    if (!m_current_task->isRunning()) {
        m_current_task->start();
    }
    emit progressReportingRequest();
}

void AutoInstallJava::useLocalJava()
{
    auto* packProfile = m_instance->getPackProfile();
    auto* javas = APPLICATION->javalist();
    m_current_task = javas->getLoadTask();
    connect(m_current_task.get(), &Task::finished, this, [this, javas, packProfile] {
        for (auto i = 0; i < javas->count(); i++) {
            auto java = std::dynamic_pointer_cast<JavaInstall>(javas->at(i));
            if (java && packProfile->getProfile()->getCompatibleJavaMajors().contains(java->id.major()) &&
                !m_damagedJavas.contains(QFileInfo(java->path)) && Java::hasVirtualMachine(java->path)) {
                if (!java->is_64bit) {
                    emit logLine(tr("The automatic Java mechanism detected a 32-bit installation of Java."), MessageLevel::Launcher);
                }
                setJavaPath(java->path);
                return;
            }
        }
        emit logLine(tr("No compatible Java version was found. Using the default one."), MessageLevel::Warning);
        useDefaultJava();
    });
    connect(m_current_task.get(), &Task::progress, this, &AutoInstallJava::setProgress);
    connect(m_current_task.get(), &Task::stepProgress, this, &AutoInstallJava::propagateStepProgress);
    connect(m_current_task.get(), &Task::status, this, &AutoInstallJava::setStatus);
    connect(m_current_task.get(), &Task::details, this, &AutoInstallJava::setDetails);
    emit progressReportingRequest();
}

void AutoInstallJava::useDefaultJava()
{
    auto* settings = m_instance->settings();
    if (settings->get("AutomaticJava").toBool() && m_damagedJavas.contains(QFileInfo(settings->get("JavaPath").toString()))) {
        settings->set("OverrideJavaLocation", false);
    }
    emitSucceeded();
}

void AutoInstallJava::setJavaPath(QString path)
{
    path = toPortableJavaPath(path);
    auto* settings = m_instance->settings();
    settings->set("OverrideJavaLocation", true);
    settings->set("JavaPath", path);
    settings->set("AutomaticJava", true);
    emit logLine(tr("Compatible Java found at: %1.").arg(path), MessageLevel::Launcher);
    emitSucceeded();
}

void AutoInstallJava::setJavaPathFromPartial()
{
    auto* packProfile = m_instance->getPackProfile();
    auto javaName = packProfile->getProfile()->getCompatibleJavaName();
    QDir javaDir(APPLICATION->javaPath());
    // just checking if the executable is there should suffice, it has been verified before getting here
    // but if needed this can be achieved through refreshing the javalist
    // and retrieving the path that contains the java name
    auto relativeBinary = FS::PathCombine(javaName, "bin", JavaUtils::javaExecutable);
    auto finalPath = javaDir.absoluteFilePath(relativeBinary);
    if (QFileInfo::exists(finalPath)) {
        setJavaPath(finalPath);
    } else {
        emit logLine(tr("No compatible Java version was found (the binary file does not exist). Using the default one."),
                     MessageLevel::Warning);
        useDefaultJava();
    }
}

void AutoInstallJava::downloadJava(Meta::Version::Ptr version, QString javaName)
{
    auto runtimes = version->data()->runtimes;
    for (const auto& java : runtimes) {
        if (java->runtimeOS == m_supported_arch && java->name() == javaName) {
            QDir javaDir(APPLICATION->javaPath());
            auto finalPath = javaDir.absoluteFilePath(java->m_name);

            if (m_hasWorkingRuntime) {
                const auto hashes = Json::toMap(APPLICATION->settings()->get("AutomaticJavaHashes").toString());
                const auto hash = hashes.value(java->m_name).toString();
                // No update available
                if (hash == java->checksumHash) {
                    setJavaPathFromPartial();
                    return;
                }

                if (hash.isEmpty()) {
                    emit logLine(tr("Unable to determine hash of current Java installation. Updating to latest"), MessageLevel::Launcher);
                } else {
                    emit logLine(tr("Updating to the latest build of Java version %1").arg(java->version.toString()),
                                 MessageLevel::Launcher);
                }
            }

            auto install = makeShared<Java::InstallRuntimeTask>(java, finalPath);
            if (m_hasWorkingRuntime) {
                install->keepRuntimeInUse(m_instance);
            }
            m_current_task = install;
            connect(m_current_task.get(), &Task::failed, this, [this](const QString& reason) {
                emit logLine(tr("Failed to install Java: %1").arg(reason), MessageLevel::Warning);
                if (m_hasWorkingRuntime) {
                    // a failed update leaves the installed runtime alone
                    setJavaPathFromPartial();
                } else {
                    tryNextMajorJava();
                }
            });
            connect(m_current_task.get(), &Task::aborted, this, [this] {
                if (isRunning()) {
                    emitAborted();
                }
            });
            connect(m_current_task.get(), &Task::succeeded, this, &AutoInstallJava::setJavaPathFromPartial);
            connect(m_current_task.get(), &Task::progress, this, &AutoInstallJava::setProgress);
            connect(m_current_task.get(), &Task::stepProgress, this, &AutoInstallJava::propagateStepProgress);
            connect(m_current_task.get(), &Task::status, this, &AutoInstallJava::setStatus);
            connect(m_current_task.get(), &Task::details, this, &AutoInstallJava::setDetails);
            m_current_task->start();
            return;
        }
    }
    tryNextMajorJava();
}

void AutoInstallJava::tryNextMajorJava()
{
    if (!isRunning()) {
        return;
    }
    auto versionList = APPLICATION->metadataIndex()->get("net.minecraft.java");
    auto* packProfile = m_instance->getPackProfile();
    auto wantedJavaName = packProfile->getProfile()->getCompatibleJavaName();
    auto majorJavaVersions = packProfile->getProfile()->getCompatibleJavaMajors();
    if (m_majorJavaVersionIndex >= majorJavaVersions.length()) {
        emit logLine(
            tr("No versions of Java were found for your operating system: %1-%2").arg(SysInfo::currentSystem(), SysInfo::useQTForArch()),
            MessageLevel::Warning);
        useLocalJava();
        return;
    }
    auto majorJavaVersion = majorJavaVersions[m_majorJavaVersionIndex];
    m_majorJavaVersionIndex++;

    auto javaMajor = versionList->getVersion(QString("java%1").arg(majorJavaVersion));

    if (javaMajor->isLoaded()) {
        downloadJava(javaMajor, wantedJavaName);
    } else {
        m_current_task = APPLICATION->metadataIndex()->loadVersion("net.minecraft.java", javaMajor->version(), Net::Mode::Online);
        connect(m_current_task.get(), &Task::succeeded, this,
                [this, javaMajor, wantedJavaName] { downloadJava(javaMajor, wantedJavaName); });
        connect(m_current_task.get(), &Task::failed, this, &AutoInstallJava::tryNextMajorJava);
        connect(m_current_task.get(), &Task::progress, this, &AutoInstallJava::setProgress);
        connect(m_current_task.get(), &Task::stepProgress, this, &AutoInstallJava::propagateStepProgress);
        connect(m_current_task.get(), &Task::status, this, &AutoInstallJava::setStatus);
        connect(m_current_task.get(), &Task::details, this, &AutoInstallJava::setDetails);
        if (!m_current_task->isRunning()) {
            m_current_task->start();
        }
    }
}
bool AutoInstallJava::abort()
{
    if (m_current_task && m_current_task->canAbort()) {
        auto status = m_current_task->abort();
        // the aborted() handler of the task may already have finished this step
        if (isRunning()) {
            emitAborted();
        }
        return status;
    }
    return Task::abort();
}
