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

#include <QProcess>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>
#include <memory>

#include "tasks/Task.h"

class MinecraftInstance;

class ForgeProcessorsTask : public Task {
    Q_OBJECT

   public:
    ForgeProcessorsTask(MinecraftInstance* inst, std::shared_ptr<QString> sharedJavaPath = nullptr);
    ~ForgeProcessorsTask() override;

    /// Only use this Java, instead of looking for a compatible one
    void setJavaPath(const QString& path) { m_javaPath = path; }

    /// Fail if anything would have to be downloaded
    void setOffline(bool offline) { m_offline = offline; }

    void executeTask() override;
    bool canAbort() const override { return true; }

   public slots:
    bool abort() override;

   private slots:
    void onReadyRead();
    void onFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void onError(QProcess::ProcessError error);
    void onTimeout();

   private:
    void killProcess();
    void findJava();
    void runProcessors();

    MinecraftInstance* m_inst = nullptr;
    QString m_javaPath;
    bool m_offline = false;
    std::shared_ptr<QString> m_sharedJavaPath;
    std::unique_ptr<QTemporaryDir> m_tempDir;
    QProcess* m_process = nullptr;
    QTimer* m_timeoutTimer = nullptr;
    QStringList m_outputTail;
};
