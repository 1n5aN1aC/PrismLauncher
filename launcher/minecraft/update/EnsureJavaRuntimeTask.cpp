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

#include "EnsureJavaRuntimeTask.h"

#include <QDir>
#include <QFileInfo>

#include "Application.h"
#include "FileSystem.h"
#include "Json.h"
#include "SysInfo.h"
#include "java/JavaInstall.h"
#include "java/JavaInstallList.h"
#include "java/JavaUtils.h"
#include "java/download/InstallRuntimeTask.h"
#include "meta/Index.h"
#include "meta/VersionList.h"
#include "minecraft/LaunchProfile.h"
#include "minecraft/MinecraftInstance.h"
#include "minecraft/PackProfile.h"
#include "net/Mode.h"

EnsureJavaRuntimeTask::EnsureJavaRuntimeTask(MinecraftInstance* inst, std::shared_ptr<QString> resolvedJavaOut)
    : m_inst(inst), m_resolvedJavaOut(std::move(resolvedJavaOut)), m_supportedArch(SysInfo::getSupportedJavaArchitecture())
{}

void EnsureJavaRuntimeTask::executeTask()
{
    if (!m_inst || !m_inst->getPackProfile()) {
        emitSucceeded();
        return;
    }

    auto profile = m_inst->getPackProfile()->getProfile();
    if (!profile) {
        emitSucceeded();
        return;
    }

    m_wantedJavaName = profile->getCompatibleJavaName();
    m_compatibleMajors = profile->getCompatibleJavaMajors();

    // 1. Check if the exact Mojang-managed runtime is already installed
    if (!m_wantedJavaName.isEmpty()) {
        QDir javaDir(APPLICATION->javaPath());
        const QString wantedJavaExe = javaDir.absoluteFilePath(FS::PathCombine(m_wantedJavaName, "bin", JavaUtils::javaExecutable));
        if (QFileInfo::exists(wantedJavaExe)) {
            // older versions could leave a partial runtime behind, which is of no use
            Java::checkRuntime(wantedJavaExe, this, [this, wantedJavaExe](bool works) {
                if (!isRunning() || handleAborted()) {
                    return;
                }
                if (works) {
                    finishWithJava(wantedJavaExe);
                } else {
                    qWarning() << "The installed Java runtime is damaged:" << wantedJavaExe;
                    m_damagedJava = wantedJavaExe;
                    loadJavaMetadata();
                }
            });
            return;
        }
    }

    loadJavaMetadata();
}

void EnsureJavaRuntimeTask::useDetectedJava()
{
    auto* javas = APPLICATION->javalist();
    if (!javas->isLoaded()) {
        setStatus(tr("Looking for a compatible Java..."));
        connect(javas->getLoadTask().get(), &Task::finished, this, &EnsureJavaRuntimeTask::selectDetectedJava);
        return;
    }
    selectDetectedJava();
}

void EnsureJavaRuntimeTask::selectDetectedJava()
{
    if (!isRunning() || handleAborted()) {
        return;
    }

    auto* javas = APPLICATION->javalist();
    for (int i = 0; i < javas->count(); ++i) {
        auto java = std::dynamic_pointer_cast<JavaInstall>(javas->at(i));
        if (java && QFileInfo::exists(java->path) && !isDamaged(java->path) && Java::hasVirtualMachine(java->path) &&
            (m_compatibleMajors.isEmpty() || m_compatibleMajors.contains(java->id.major()))) {
            finishWithJava(java->path);
            return;
        }
    }

    emitFailed(tr("No compatible Java runtime was found for %1-%2.").arg(SysInfo::currentSystem(), SysInfo::useQTForArch()));
}

void EnsureJavaRuntimeTask::loadJavaMetadata()
{
    // 2. Download a compatible Java runtime into APPLICATION->javaPath(). A Java that is installed on this system does not replace it: a
    // launch that may download Java would still do so, and the data folder may be moved to a system without Java.
    if (m_supportedArch.isEmpty() || m_compatibleMajors.isEmpty()) {
        useDetectedJava();
        return;
    }

    setStatus(tr("Downloading compatible Java runtime..."));
    auto versionList = APPLICATION->metadataIndex()->get(QStringLiteral("net.minecraft.java"));
    if (versionList->isLoaded()) {
        tryNextMajorJava();
        return;
    }

    m_currentTask = versionList->getLoadTask();
    connect(m_currentTask.get(), &Task::succeeded, this, &EnsureJavaRuntimeTask::tryNextMajorJava);
    connect(m_currentTask.get(), &Task::failed, this, [this](const QString& reason) {
        if (handleAborted()) {
            return;
        }
        emitFailed(tr("Failed to load Java metadata: %1").arg(reason));
    });
    connect(m_currentTask.get(), &Task::aborted, this, [this] {
        if (isRunning()) {
            emitAborted();
        }
    });
    wireSubTask(m_currentTask.get());
    m_currentTask->start();
}

void EnsureJavaRuntimeTask::wireSubTask(Task* task)
{
    connect(task, &Task::progress, this, &EnsureJavaRuntimeTask::setProgress);
    connect(task, &Task::stepProgress, this, &EnsureJavaRuntimeTask::propagateStepProgress);
    connect(task, &Task::status, this, &EnsureJavaRuntimeTask::setStatus);
    connect(task, &Task::details, this, &EnsureJavaRuntimeTask::setDetails);
}

bool EnsureJavaRuntimeTask::handleAborted()
{
    if (!m_aborted) {
        return false;
    }
    if (isRunning()) {
        emitAborted();
    }
    return true;
}

bool EnsureJavaRuntimeTask::isDamaged(const QString& javaExe) const
{
    return !m_damagedJava.isEmpty() && QFileInfo(javaExe) == QFileInfo(m_damagedJava);
}

void EnsureJavaRuntimeTask::finishWithJava(const QString& javaExe)
{
    if (m_resolvedJavaOut) {
        *m_resolvedJavaOut = javaExe;
    }
    emitSucceeded();
}

void EnsureJavaRuntimeTask::tryNextMajorJava()
{
    if (!isRunning() || m_aborted) {
        return;
    }

    if (m_majorIndex >= m_compatibleMajors.size()) {
        if (!m_lastError.isEmpty()) {
            emitFailed(tr("Failed to download compatible Java runtime: %1").arg(m_lastError));
        } else if (m_otherRuntime) {
            useRuntime(m_otherRuntime);
        } else {
            // 3. There is nothing to download for this system
            useDetectedJava();
        }
        return;
    }

    const int major = m_compatibleMajors.at(m_majorIndex++);
    auto versionList = APPLICATION->metadataIndex()->get(QStringLiteral("net.minecraft.java"));
    auto javaMajor = versionList->getVersion(QStringLiteral("java%1").arg(major));

    if (javaMajor->isLoaded()) {
        downloadJava(javaMajor);
        return;
    }

    m_currentTask = APPLICATION->metadataIndex()->loadVersion(QStringLiteral("net.minecraft.java"), javaMajor->version(), Net::Mode::Online);
    connect(m_currentTask.get(), &Task::succeeded, this, [this, javaMajor] { downloadJava(javaMajor); });
    connect(m_currentTask.get(), &Task::failed, this, [this](const QString& reason) {
        if (handleAborted()) {
            return;
        }
        m_lastError = reason;
        tryNextMajorJava();
    });
    connect(m_currentTask.get(), &Task::aborted, this, [this] {
        if (isRunning()) {
            emitAborted();
        }
    });
    wireSubTask(m_currentTask.get());
    m_currentTask->start();
}

void EnsureJavaRuntimeTask::downloadJava(Meta::Version::Ptr version)
{
    if (!isRunning() || m_aborted) {
        return;
    }

    if (!version || !version->data()) {
        tryNextMajorJava();
        return;
    }

    for (const auto& java : version->data()->runtimes) {
        if (!java || java->runtimeOS != m_supportedArch) {
            continue;
        }
        if (java->name() == m_wantedJavaName) {
            useRuntime(java);
            return;
        }
        // only used if the wanted one does not exist for any major
        if (!m_otherRuntime) {
            m_otherRuntime = java;
        }
    }
    tryNextMajorJava();
}

void EnsureJavaRuntimeTask::useRuntime(const Java::MetadataPtr& runtime)
{
    QDir javaDir(APPLICATION->javaPath());
    const QString finalPath = javaDir.absoluteFilePath(runtime->m_name);
    const QString finalJavaExe = FS::PathCombine(finalPath, "bin", JavaUtils::javaExecutable);

    if (QFileInfo::exists(finalJavaExe) && !isDamaged(finalJavaExe)) {
        Java::checkRuntime(finalJavaExe, this, [this, runtime, finalPath, finalJavaExe](bool works) {
            if (!isRunning() || handleAborted()) {
                return;
            }
            if (works) {
                finishWithJava(finalJavaExe);
            } else {
                installJava(runtime, finalPath, finalJavaExe);
            }
        });
        return;
    }
    installJava(runtime, finalPath, finalJavaExe);
}

void EnsureJavaRuntimeTask::installJava(const Java::MetadataPtr& runtime, const QString& finalPath, const QString& finalJavaExe)
{
    auto install = makeShared<Java::InstallRuntimeTask>(runtime, finalPath);
    install->setAskRetry(false);
    m_currentTask = install;

    setStatus(tr("Downloading Java %1 (%2)...").arg(runtime->version.toString(), runtime->m_name));
    // the status may have been answered with an abort
    if (!isRunning() || handleAborted()) {
        return;
    }

    connect(m_currentTask.get(), &Task::failed, this, [this](const QString& reason) {
        if (handleAborted()) {
            return;
        }
        m_lastError = reason;
        tryNextMajorJava();
    });
    connect(m_currentTask.get(), &Task::aborted, this, [this] {
        if (isRunning()) {
            emitAborted();
        }
    });
    connect(m_currentTask.get(), &Task::succeeded, this, [this, finalJavaExe] {
        if (!isRunning() || handleAborted()) {
            return;
        }
        m_downloaded = true;
        finishWithJava(finalJavaExe);
    });
    wireSubTask(m_currentTask.get());
    m_currentTask->start();
}

bool EnsureJavaRuntimeTask::abort()
{
    m_aborted = true;
    if (m_currentTask && m_currentTask->isRunning() && m_currentTask->canAbort()) {
        m_currentTask->abort();
        return true;
    }
    // nothing but a check of an installed runtime can be in progress, its result will be ignored
    if (isRunning()) {
        emitAborted();
    }
    return true;
}
