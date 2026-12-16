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

#include "InstallRuntimeTask.h"

#include <QDir>
#include <QFileInfo>
#include <QThread>
#include <QTimer>
#include <algorithm>

#include "Application.h"
#include "FileSystem.h"
#include "InstanceList.h"
#include "Json.h"
#include "java/JavaChecker.h"
#include "java/JavaUtils.h"
#include "java/download/ArchiveDownloadTask.h"
#include "java/download/ManifestDownloadTask.h"
#include "java/download/SymlinkTask.h"
#include "minecraft/MinecraftInstance.h"
#include "settings/SettingsObject.h"

namespace Java {

namespace {

// nested one level deeper than the runtimes, so that searching for Java installations never finds staged ones
const QString kStagingFolder = QStringLiteral(".staging");

const QString kPreviousSuffix = QStringLiteral(".previous");

// Everything inside of the staging folder may only be touched while holding this lock, other launchers may use the same Java folder
std::unique_ptr<QLockFile> makeLock(const QString& stagingRoot)
{
    auto lock = std::make_unique<QLockFile>(QDir(stagingRoot).filePath("install.lock"));
    lock->setStaleLockTime(0);  // a slow download is not stale, but the lock of a crashed process still is
    return lock;
}

// Antivirus software on Windows likes to hold on to new files for a moment
bool renameDir(const QString& from, const QString& to)
{
    constexpr int attempts = 5;
    for (int i = 0; i < attempts; i++) {
        if (QDir().rename(from, to)) {
            return true;
        }
        QThread::msleep(100);
    }
    return false;
}

void cleanUpStaging(const QDir& javaRoot)
{
    const QDir staging(javaRoot.filePath(kStagingFolder));
    for (const auto& entry : staging.entryInfoList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot)) {
        const QString name = entry.fileName();
        if (name.endsWith(kPreviousSuffix)) {
            const QString target = javaRoot.filePath(name.chopped(kPreviousSuffix.size()));
            if (!QFileInfo::exists(target)) {
                qWarning() << "Restoring the Java runtime at" << target << "after an interrupted installation";
                if (!renameDir(entry.absoluteFilePath(), target)) {
                    qCritical() << "Could not restore it from" << entry.absoluteFilePath();
                }
                continue;
            }
        }
        FS::deletePath(entry.absoluteFilePath());
    }
}

// Files of unfinished downloads stay open until their requests are destroyed, and Windows does not delete open files.
// Whatever is left after the last attempt goes away with the next installation.
void removeLeftovers(const QString& path, int attempts)
{
    if (attempts == 0 || !QFileInfo::exists(path) || FS::deletePath(path)) {
        return;
    }
    QTimer::singleShot(200, qApp, [path, attempts] { removeLeftovers(path, attempts - 1); });
}

QString findJavaExecutable(const QString& root)
{
    const auto executable = FS::PathCombine(root, "bin", JavaUtils::javaExecutable);
    if (QFileInfo::exists(executable)) {
        return executable;
    }
#if defined(Q_OS_MACOS)
    return findBinPath(root, FS::PathCombine("Contents", "Home", "bin", JavaUtils::javaExecutable));
#else
    return {};
#endif
}

}  // namespace

bool hasVirtualMachine([[maybe_unused]] const QString& javaExecutable)
{
#if defined(Q_OS_WIN)
    const QDir bin = QFileInfo(javaExecutable).dir();
    for (const QString& path : { bin.path(), bin.filePath("../jre/bin") }) {
        for (const auto& variant : QDir(path).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            if (QFileInfo::exists(FS::PathCombine(variant.filePath(), "jvm.dll"))) {
                return true;
            }
        }
    }
    return false;
#else
    return true;
#endif
}

bool looksComplete(const QString& javaExecutable)
{
    const QDir root(QFileInfo(javaExecutable).dir().filePath(".."));
    const bool hasClasses = std::ranges::any_of(QStringList{ "lib/modules", "lib/rt.jar", "jre/lib/rt.jar" },
                                                [&root](const QString& path) { return QFileInfo(root.filePath(path)).size() > 0; });
    return hasClasses && hasVirtualMachine(javaExecutable);
}

void cleanUpInterruptedInstalls(const QString& javaRoot)
{
    const QDir root(QDir().absoluteFilePath(javaRoot));
    if (!root.exists(kStagingFolder)) {
        return;
    }
    auto lock = makeLock(root.filePath(kStagingFolder));
    if (lock->tryLock(0)) {
        cleanUpStaging(root);
    }
}

void checkRuntime(const QString& javaExecutable, QObject* context, const std::function<void(bool works)>& callback)
{
    if (!hasVirtualMachine(javaExecutable)) {
        QMetaObject::invokeMethod(context, [callback] { callback(false); }, Qt::QueuedConnection);
        return;
    }
    if (JavaUtils::getJavaCheckPath().isEmpty()) {
        // a broken launcher installation says nothing about the runtime, launching reports this separately
        QMetaObject::invokeMethod(context, [callback] { callback(true); }, Qt::QueuedConnection);
        return;
    }
    auto checker = makeShared<JavaChecker>(javaExecutable, QString());
    QObject::connect(checker.get(), &JavaChecker::checkFinished, context,
                     [callback](const JavaChecker::Result& result) { callback(result.validity == JavaChecker::Result::Validity::Valid); });
    // keeps the checker alive until it is done
    QObject::connect(checker.get(), &Task::finished, checker.get(), [checker]() mutable { checker.reset(); });
    checker->start();
}

InstallRuntimeTask::InstallRuntimeTask(MetadataPtr runtime, QString finalPath)
    : m_runtime(std::move(runtime)), m_finalPath(QDir::cleanPath(QDir().absoluteFilePath(finalPath)))
{}

InstallRuntimeTask::~InstallRuntimeTask()
{
    releaseStaging();
}

void InstallRuntimeTask::releaseStaging()
{
    // its requests keep files in the staging folder open
    m_task.reset();
    if (m_staging) {
        const QString path = QFileInfo(m_staging->path()).absoluteFilePath();
        m_staging.reset();
        removeLeftovers(path, 10);
    }
    m_lock.reset();
}

QString InstallRuntimeTask::stagedPath() const
{
    return m_staging->filePath("runtime");
}

QString InstallRuntimeTask::previousPath() const
{
    const QFileInfo target(m_finalPath);
    return target.dir().filePath(kStagingFolder + "/" + target.fileName() + kPreviousSuffix);
}

void InstallRuntimeTask::executeTask()
{
    if (m_runtime->downloadType == DownloadType::Unknown) {
        emitFailed(tr("Could not determine Java download type!"));
        return;
    }

    // the folder gets replaced as a whole, so make sure that it can only ever be that of a single runtime
    const QString name = m_runtime->m_name;
    if (name.isEmpty() || name.startsWith('.') || name != FS::RemoveInvalidPathChars(name) || name.contains('/') || name.contains('\\') ||
        QFileInfo(m_finalPath).fileName() != name) {
        emitFailed(tr("The Java runtime has an invalid name: \"%1\"").arg(name));
        return;
    }
    if (JavaUtils::getJavaCheckPath().isEmpty()) {
        emitFailed(tr("Java checker library could not be found. Please check your installation."));
        return;
    }

    const QString stagingRoot = QFileInfo(m_finalPath).dir().absoluteFilePath(kStagingFolder);
    if (!FS::ensureFolderPathExists(stagingRoot)) {
        emitFailed(tr("Failed to create a temporary folder for the Java download."));
        return;
    }
    m_lock = makeLock(stagingRoot);
    acquireLock();
}

void InstallRuntimeTask::acquireLock()
{
    if (!isRunning()) {
        return;
    }
    if (!m_lock->tryLock(0)) {
        if (m_lock->error() != QLockFile::LockFailedError) {
            m_lock.reset();
            emitFailed(tr("Failed to create a temporary folder for the Java download."));
            return;
        }
        m_waitedForLock = true;
        QTimer::singleShot(250, this, &InstallRuntimeTask::acquireLock);
        setStatus(tr("Waiting for another Java installation to finish"));
        return;
    }
    cleanUpStaging(QFileInfo(m_finalPath).dir());

    const QString installed = findJavaExecutable(m_finalPath);
    if (m_waitedForLock && !installed.isEmpty()) {
        // it was most likely the same one
        checkRuntime(installed, this, [this](bool works) {
            if (!isRunning()) {
                return;
            }
            if (works) {
                releaseStaging();
                emitSucceeded();
            } else {
                download();
            }
        });
        return;
    }
    download();
}

bool InstallRuntimeTask::isInUse() const
{
    if (!m_keepRuntimeInUse) {
        return false;
    }
    const auto* instances = APPLICATION->instances();
    for (int i = 0; i < instances->count(); i++) {
        auto* instance = instances->at(i);
        if (instance != m_requestedBy && instance->isRunning() &&
            QFileInfo(instance->settings()->get("JavaPath").toString()).absoluteFilePath().startsWith(m_finalPath + '/')) {
            return true;
        }
    }
    return false;
}

void InstallRuntimeTask::download()
{
    if (isInUse()) {
        fail(tr("The Java runtime is used by a running instance."));
        return;
    }
    m_staging = std::make_unique<QTemporaryDir>(QFileInfo(m_finalPath).dir().filePath(kStagingFolder + "/XXXXXX"));
    if (!m_staging->isValid()) {
        fail(tr("Failed to create a temporary folder for the Java download."));
        return;
    }

    if (m_runtime->downloadType == DownloadType::Manifest) {
        auto download = makeShared<ManifestDownloadTask>(m_runtime->url, stagedPath(), m_runtime->checksumType, m_runtime->checksumHash);
        download->setAskRetry(m_askRetry);
        m_task = download;
    } else {
        auto download = makeShared<ArchiveDownloadTask>(m_runtime->url, stagedPath(), m_runtime->checksumType, m_runtime->checksumHash);
        download->setAskRetry(m_askRetry);
        m_task = download;
    }
    connect(m_task.get(), &Task::succeeded, this, &InstallRuntimeTask::verify);
    connect(m_task.get(), &Task::failed, this, &InstallRuntimeTask::fail);
    connect(m_task.get(), &Task::aborted, this, [this] {
        if (isRunning()) {
            releaseStaging();
            emitAborted();
        }
    });
    propagateFromOther(m_task.get());
    m_task->start();
}

void InstallRuntimeTask::verify()
{
    if (!isRunning()) {
        return;
    }
    setStatus(tr("Checking Java"));
    if (!isRunning()) {
        return;  // aborted by a receiver of the status
    }
    const QString executable = findJavaExecutable(stagedPath());
    if (executable.isEmpty()) {
        fail(tr("The downloaded Java runtime does not contain a Java executable."));
        return;
    }
    checkRuntime(executable, this, [this](bool works) {
        if (!isRunning()) {
            return;
        }
        if (!works) {
            fail(tr("The downloaded Java runtime does not work on this system."));
            return;
        }
        moveIntoPlace();
    });
}

void InstallRuntimeTask::moveIntoPlace()
{
    if (QFileInfo::exists(m_finalPath)) {
        if (isInUse()) {
            fail(tr("The Java runtime is used by a running instance."));
            return;
        }
        if (!renameDir(m_finalPath, previousPath())) {
            fail(tr("Could not replace the Java runtime at %1. It may be in use.").arg(m_finalPath));
            return;
        }
        m_replacedPrevious = true;
    }
    if (!renameDir(stagedPath(), m_finalPath)) {
        fail(tr("Could not move the downloaded Java runtime to %1.").arg(m_finalPath));
        return;
    }
#if defined(Q_OS_MACOS)
    // the links are absolute, so they can only be created once the runtime is in its final location
    auto link = makeShared<SymlinkTask>(m_finalPath);
    connect(link.get(), &Task::succeeded, this, &InstallRuntimeTask::finish);
    connect(link.get(), &Task::failed, this, [this](const QString& reason) {
        FS::deletePath(m_finalPath);
        fail(reason);
    });
    m_task = link;
    m_task->start();
#else
    finish();
#endif
}

void InstallRuntimeTask::finish()
{
    auto hashes = Json::toMap(APPLICATION->settings()->get("AutomaticJavaHashes").toString());
    hashes[m_runtime->m_name] = m_runtime->checksumHash;
    APPLICATION->settings()->set("AutomaticJavaHashes", Json::fromMap(hashes));
    if (m_replacedPrevious) {
        removeLeftovers(previousPath(), 1);
    }
    releaseStaging();
    emitSucceeded();
}

void InstallRuntimeTask::fail(const QString& reason)
{
    if (!isRunning()) {
        return;
    }
    if (m_replacedPrevious) {
        if (!renameDir(previousPath(), m_finalPath)) {
            // the next attempt is made when the launcher starts, or anything gets installed
            qCritical() << "Could not restore the previous Java runtime from" << previousPath();
        }
        m_replacedPrevious = false;
    }
    releaseStaging();
    emitFailed(reason);
}

bool InstallRuntimeTask::abort()
{
    if (!isRunning()) {
        return true;
    }
    // the download reports back through aborted(), while a running check is simply ignored
    if (m_task && m_task->isRunning() && !m_task->abort()) {
        return false;
    }
    if (isRunning()) {
        releaseStaging();
        emitAborted();
    }
    return true;
}

}  // namespace Java
