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
#include <memory>

#include "java/JavaMetadata.h"
#include "meta/Version.h"
#include "tasks/Task.h"

class MinecraftInstance;

class EnsureJavaRuntimeTask : public Task {
    Q_OBJECT

   public:
    explicit EnsureJavaRuntimeTask(MinecraftInstance* inst, std::shared_ptr<QString> resolvedJavaOut = nullptr);
    ~EnsureJavaRuntimeTask() override = default;

    void executeTask() override;
    bool canAbort() const override { return true; }
    bool downloadedRuntime() const { return m_downloaded; }

   public slots:
    bool abort() override;

   private:
    void loadJavaMetadata();
    void tryNextMajorJava();
    void downloadJava(Meta::Version::Ptr version);
    void useRuntime(const Java::MetadataPtr& runtime);
    void useDetectedJava();
    void selectDetectedJava();
    void installJava(const Java::MetadataPtr& runtime, const QString& finalPath, const QString& finalJavaExe);
    void wireSubTask(Task* task);
    bool handleAborted();
    bool isDamaged(const QString& javaExe) const;
    void finishWithJava(const QString& javaExe);

    MinecraftInstance* m_inst = nullptr;
    std::shared_ptr<QString> m_resolvedJavaOut;
    QString m_supportedArch;
    QString m_wantedJavaName;
    QList<int> m_compatibleMajors;
    qsizetype m_majorIndex = 0;
    Task::Ptr m_currentTask;
    Java::MetadataPtr m_otherRuntime;
    QString m_lastError;
    QString m_damagedJava;
    bool m_downloaded = false;
    bool m_aborted = false;
};
