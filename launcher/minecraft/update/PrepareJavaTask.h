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

#include <memory>

#include "launch/LaunchTask.h"

/// What is known about the Java of an instance after PrepareJavaTask
struct PreparedJava {
    /// Empty if there is no usable Java
    QString path;
    QString problem;
};

/**
 * Selects (and downloads, if that is enabled) and checks the Java of an instance, in exactly the way launching it does.
 * The architecture of that Java decides which libraries the instance needs, so this has to happen before downloading them.
 *
 * Not having a usable Java is not a failure, since everything else can still be downloaded.
 */
class PrepareJavaTask : public LaunchTask {
    Q_OBJECT

   public:
    PrepareJavaTask(MinecraftInstance* instance, std::shared_ptr<PreparedJava> result);
    ~PrepareJavaTask() override = default;

    void executeTask() override;

   protected:
    // the game is not being launched, so the instance does not count as running, nor as crashed
    void emitSucceeded() override;
    void emitFailed(QString reason) override;

   private:
    std::shared_ptr<PreparedJava> m_result;
};

/// Fails if PrepareJavaTask did not find a usable Java, after everything else has been downloaded
class RequireJavaTask : public Task {
    Q_OBJECT

   public:
    explicit RequireJavaTask(std::shared_ptr<PreparedJava> java) : m_java(std::move(java)) {}
    ~RequireJavaTask() override = default;

    void executeTask() override;

   private:
    std::shared_ptr<PreparedJava> m_java;
};
