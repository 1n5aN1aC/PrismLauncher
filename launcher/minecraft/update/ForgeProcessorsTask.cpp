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

#include "ForgeProcessorsTask.h"

#include <QDir>
#include <QFileInfo>

#include "Application.h"
#include "FileSystem.h"
#include "java/JavaInstall.h"
#include "java/JavaInstallList.h"
#include "java/JavaUtils.h"
#include "minecraft/LaunchProfile.h"
#include "minecraft/Library.h"
#include "minecraft/MinecraftInstance.h"
#include "minecraft/OfflineReadiness.h"
#include "minecraft/PackProfile.h"

namespace {
constexpr int kMaxTailLines = 25;
constexpr int kTimeoutMs = 10 * 60 * 1000;  // 10 minutes

QString resolveFirstJar(const LibraryPtr& lib, const RuntimeContext& ctx, const QString& localPath)
{
    if (!lib) {
        return {};
    }
    QStringList jars, native, native32, native64;
    lib->getApplicableFiles(ctx, jars, native, native32, native64, localPath);
    return jars.isEmpty() ? QString() : jars.first();
}
}  // namespace

ForgeProcessorsTask::ForgeProcessorsTask(MinecraftInstance* inst, std::shared_ptr<QString> sharedJavaPath)
    : m_inst(inst), m_sharedJavaPath(std::move(sharedJavaPath))
{}

ForgeProcessorsTask::~ForgeProcessorsTask()
{
    killProcess();
}

void ForgeProcessorsTask::killProcess()
{
    if (m_timeoutTimer) {
        m_timeoutTimer->stop();
    }
    if (m_process) {
        m_process->disconnect(this);
        if (m_process->state() != QProcess::NotRunning) {
            m_process->kill();
            m_process->waitForFinished(3000);
        }
    }
}

void ForgeProcessorsTask::executeTask()
{
    if (!m_inst || !m_inst->getPackProfile()) {
        emitSucceeded();
        return;
    }

    auto profile = m_inst->getPackProfile()->getProfile();
    if (!profile || !OfflineReadiness::needsForgeProcessors(*profile)) {
        emitSucceeded();
        return;
    }

    if (m_sharedJavaPath && !m_sharedJavaPath->isEmpty() && QFileInfo::exists(*m_sharedJavaPath)) {
        m_javaPath = *m_sharedJavaPath;
    }

    auto* javas = APPLICATION->javalist();
    if (m_javaPath.isEmpty() && !javas->isLoaded()) {
        setStatus(tr("Looking for a compatible Java..."));
        connect(javas->getLoadTask().get(), &Task::finished, this, &ForgeProcessorsTask::findJava);
        return;
    }
    findJava();
}

void ForgeProcessorsTask::findJava()
{
    if (!isRunning()) {
        return;
    }

    auto profile = m_inst->getPackProfile()->getProfile();
    const auto compatibleMajors = profile->getCompatibleJavaMajors();

    if (m_javaPath.isEmpty()) {
        // 1. Check Mojang-managed Java runtime matching profile's compatibleJavaName
        const QString wantedName = profile->getCompatibleJavaName();
        if (!wantedName.isEmpty()) {
            QDir javaDir(APPLICATION->javaPath());
            const QString managedJava = javaDir.absoluteFilePath(FS::PathCombine(wantedName, "bin", JavaUtils::javaExecutable));
            if (QFileInfo::exists(managedJava)) {
                m_javaPath = managedJava;
            }
        }
        // 2. Check detected Java installations matching compatibleJavaMajors
        if (m_javaPath.isEmpty()) {
            if (auto javalist = APPLICATION->javalist()) {
                for (int i = 0; i < javalist->count(); ++i) {
                    auto java = std::dynamic_pointer_cast<JavaInstall>(javalist->at(i));
                    if (!java || !QFileInfo::exists(java->path)) {
                        continue;
                    }
                    if (compatibleMajors.isEmpty() || compatibleMajors.contains(java->id.major())) {
                        m_javaPath = java->path;
                        break;
                    }
                }
            }
        }
        // 3. Only fall back to global JavaPath if profile specifies no compatibleJavaMajors
        if (m_javaPath.isEmpty() && compatibleMajors.isEmpty()) {
            const QString globalJava = APPLICATION->settings()->get("JavaPath").toString();
            if (!globalJava.isEmpty() && QFileInfo::exists(globalJava)) {
                m_javaPath = globalJava;
            }
        }
    }

    if (m_javaPath.isEmpty()) {
        if (!compatibleMajors.isEmpty()) {
            QStringList majorStrs;
            for (int m : compatibleMajors) {
                majorStrs.append(QString::number(m));
            }
            emitFailed(tr("No compatible Java runtime (Java %1) found to run Forge/NeoForge processors.").arg(majorStrs.join(QStringLiteral("/"))));
        } else {
            emitFailed(tr("No compatible Java runtime found to run Forge/NeoForge processors."));
        }
        return;
    }

    runProcessors();
}

void ForgeProcessorsTask::runProcessors()
{
    auto profile = m_inst->getPackProfile()->getProfile();

    const QString helperJar = APPLICATION->getJarPath(QStringLiteral("ForgeProcessors.jar"));
    if (helperJar.isEmpty()) {
        emitFailed(tr("ForgeProcessors.jar helper is missing from the launcher installation."));
        return;
    }

    const auto ctx = m_inst->runtimeContext();
    const QString localLibPath = m_inst->getLocalLibraryPath();

    QString forgeWrapperJar;
    for (const auto& lib : profile->getLibraries()) {
        if (lib && lib->rawName().artifactId() == QStringLiteral("ForgeWrapper")) {
            forgeWrapperJar = resolveFirstJar(lib, ctx, localLibPath);
            if (!forgeWrapperJar.isEmpty()) {
                break;
            }
        }
    }

    QString installerJar;
    for (const auto& lib : profile->getMavenFiles()) {
        if (lib && lib->rawName().classifier() == QStringLiteral("installer")) {
            installerJar = resolveFirstJar(lib, ctx, localLibPath);
            if (!installerJar.isEmpty()) {
                break;
            }
        }
    }

    const QString minecraftJar = resolveFirstJar(profile->getMainJar(), ctx, localLibPath);

    if (forgeWrapperJar.isEmpty() || installerJar.isEmpty() || minecraftJar.isEmpty()) {
        emitFailed(tr("Could not locate ForgeWrapper, installer, or Minecraft JAR for processor execution."));
        return;
    }

    m_tempDir = std::make_unique<QTemporaryDir>();
    if (!m_tempDir->isValid()) {
        emitFailed(tr("Failed to create temporary directory for Forge/NeoForge processors."));
        return;
    }

    const QString librariesDir = QDir(QStringLiteral("libraries")).absolutePath();
    const QString cp = QStringList{ helperJar, forgeWrapperJar, installerJar }.join(QDir::listSeparator());

    QStringList args;
    args << QStringLiteral("-Djava.awt.headless=true");
    args << QStringLiteral("-Djava.io.tmpdir=%1").arg(m_tempDir->path());
    if (m_offline) {
        args << QStringLiteral("-Dforgeprocessors.offline=true");
    }
    args << QStringLiteral("-cp") << cp;
    args << QStringLiteral("ForgeProcessors");
    args << librariesDir << minecraftJar << installerJar;

    setStatus(tr("Running Forge/NeoForge install processors..."));

    m_process = new QProcess(this);
    m_process->setProcessEnvironment(CleanEnviroment());
    m_process->setProcessChannelMode(QProcess::MergedChannels);

    connect(m_process, &QProcess::readyReadStandardOutput, this, &ForgeProcessorsTask::onReadyRead);
    connect(m_process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this, &ForgeProcessorsTask::onFinished);
    connect(m_process, &QProcess::errorOccurred, this, &ForgeProcessorsTask::onError);

    m_timeoutTimer = new QTimer(this);
    m_timeoutTimer->setSingleShot(true);
    connect(m_timeoutTimer, &QTimer::timeout, this, &ForgeProcessorsTask::onTimeout);
    m_timeoutTimer->start(kTimeoutMs);

    m_process->start(m_javaPath, args);
}

bool ForgeProcessorsTask::abort()
{
    killProcess();
    return Task::abort();
}

void ForgeProcessorsTask::onReadyRead()
{
    const QString chunk = QString::fromLocal8Bit(m_process->readAllStandardOutput());
    const QStringList lines = chunk.split('\n', Qt::SkipEmptyParts);
    for (const QString& raw : lines) {
        const QString line = raw.trimmed();
        if (line.isEmpty()) {
            continue;
        }
        m_outputTail.append(line);
        while (m_outputTail.size() > kMaxTailLines) {
            m_outputTail.removeFirst();
        }
    }
}

void ForgeProcessorsTask::onFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    if (!isRunning()) {
        return;
    }
    m_timeoutTimer->stop();
    onReadyRead();

    if (exitStatus == QProcess::NormalExit && exitCode == 0) {
        emitSucceeded();
    } else {
        const QString tail = m_outputTail.join('\n');
        emitFailed(tr("Forge/NeoForge processors failed (exit code %1).\n%2").arg(exitCode).arg(tail));
    }
}

void ForgeProcessorsTask::onError(QProcess::ProcessError error)
{
    if (!isRunning()) {
        return;
    }
    if (error == QProcess::FailedToStart) {
        killProcess();
        emitFailed(tr("Failed to start Java process for Forge/NeoForge processors: %1").arg(m_javaPath));
    }
}

void ForgeProcessorsTask::onTimeout()
{
    if (!isRunning()) {
        return;
    }
    killProcess();
    emitFailed(tr("Forge/NeoForge processors timed out."));
}
