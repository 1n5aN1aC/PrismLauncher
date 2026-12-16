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

#include "PrepareJavaTask.h"

#include <QStandardPaths>

#include "FileSystem.h"
#include "launch/steps/CheckJava.h"
#include "minecraft/MinecraftInstance.h"
#include "minecraft/launch/AutoInstallJava.h"
#include "minecraft/launch/VerifyJavaInstall.h"
#include "net/Mode.h"

PrepareJavaTask::PrepareJavaTask(MinecraftInstance* instance, std::shared_ptr<PreparedJava> result)
    : LaunchTask(instance), m_result(std::move(result))
{
    auto install = makeShared<AutoInstallJava>(this, Net::Mode::Online);
    connect(install.get(), &Task::progress, this, &PrepareJavaTask::setProgress);
    connect(install.get(), &Task::stepProgress, this, &PrepareJavaTask::propagateStepProgress);
    connect(install.get(), &Task::status, this, &PrepareJavaTask::setStatus);
    connect(install.get(), &Task::details, this, &PrepareJavaTask::setDetails);
    appendStep(install);
    appendStep(makeShared<CheckJava>(this));
    appendStep(makeShared<VerifyJavaInstall>(this));
}

void PrepareJavaTask::executeTask()
{
    setStatus(tr("Looking for a compatible Java..."));
    const bool crashed = m_instance->hasCrashed();
    LaunchTask::executeTask();
    m_instance->setCrashed(crashed);
}

void PrepareJavaTask::emitSucceeded()
{
    m_result->path = QStandardPaths::findExecutable(FS::ResolveExecutable(m_instance->settings()->get("JavaPath").toString()));
    Task::emitSucceeded();
}

void PrepareJavaTask::emitFailed(QString reason)
{
    if (wasAbortedByUser()) {
        Task::emitAborted();
        return;
    }
    qWarning() << "No usable Java for" << m_instance->name() << ':' << reason;
    m_result->problem = reason;
    Task::emitSucceeded();
}

void RequireJavaTask::executeTask()
{
    if (m_java->problem.isEmpty()) {
        emitSucceeded();
    } else {
        emitFailed(m_java->problem);
    }
}
