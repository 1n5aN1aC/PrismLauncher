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

#include <QLockFile>
#include <QTemporaryDir>
#include <functional>
#include <memory>

#include "java/JavaMetadata.h"
#include "tasks/Task.h"

class BaseInstance;

namespace Java {

/**
 * Downloads a Java runtime into a staging folder, checks that it runs, and only then moves it to its final location.
 *
 * The final folder therefore never contains a partial runtime, and an already installed runtime stays untouched until its
 * replacement is known to work.
 */
class InstallRuntimeTask : public Task {
    Q_OBJECT

   public:
    InstallRuntimeTask(MetadataPtr runtime, QString finalPath);
    ~InstallRuntimeTask() override;

    void setAskRetry(bool askRetry) { m_askRetry = askRetry; }
    /// Fail instead of replacing a runtime that a running instance uses. The given instance is the one the installation is for.
    void keepRuntimeInUse(const BaseInstance* exceptBy = nullptr)
    {
        m_keepRuntimeInUse = true;
        m_requestedBy = exceptBy;
    }
    bool canAbort() const override { return true; }

   public slots:
    bool abort() override;

   protected:
    void executeTask() override;

   private:
    void acquireLock();
    void download();
    void verify();
    void moveIntoPlace();
    void finish();
    void fail(const QString& reason);
    void releaseStaging();
    QString stagedPath() const;
    QString previousPath() const;
    bool isInUse() const;

    MetadataPtr m_runtime;
    QString m_finalPath;
    bool m_askRetry = true;
    bool m_replacedPrevious = false;
    bool m_waitedForLock = false;
    bool m_keepRuntimeInUse = false;
    const BaseInstance* m_requestedBy = nullptr;
    std::unique_ptr<QLockFile> m_lock;
    std::unique_ptr<QTemporaryDir> m_staging;
    Task::Ptr m_task;
};

/// Restores runtimes whose replacement was interrupted by a crash, and removes unfinished downloads. Does nothing while something is
/// being installed.
void cleanUpInterruptedInstalls(const QString& javaRoot);

/// Cheap check for the presence of the files no runtime works without. Anything unusual has to be verified with checkRuntime.
bool looksComplete(const QString& javaExecutable);

/// Runs the Java checker on the executable and reports whether the runtime works. The callback is dropped if context dies first.
void checkRuntime(const QString& javaExecutable, QObject* context, const std::function<void(bool works)>& callback);

/// Whether the executable belongs to a runtime with its own virtual machine. On Windows one without silently uses any other Java it finds
/// in the registry, and looks fine to the Java checker.
bool hasVirtualMachine(const QString& javaExecutable);

}  // namespace Java
