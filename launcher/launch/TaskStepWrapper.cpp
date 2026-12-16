/* Copyright 2013-2021 MultiMC Contributors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "TaskStepWrapper.h"
#include "net/NetJob.h"
#include "tasks/Task.h"

void TaskStepWrapper::executeTask()
{
    if (m_state == Task::State::AbortedByUser) {
        m_abortedByUser = true;
        emitFailed(tr("Task aborted."));
        return;
    }
    connect(m_task.get(), &Task::finished, this, &TaskStepWrapper::updateFinished);
    propagateFromOther(m_task.get());
    emit progressReportingRequest();
}

void TaskStepWrapper::proceed()
{
    m_connectivityFailuresBefore = NetJob::connectivityFailureCount();
    m_declinedRetriesBefore = NetJob::declinedRetryCount();
    m_task->start();
}

void TaskStepWrapper::updateFinished()
{
    if (m_task->wasSuccessful()) {
        m_task.reset();
        emitSucceeded();
    } else {
        if (m_task->getState() == State::AbortedByUser) {
            m_abortedByUser = true;
        }
        // The counters also include unrelated downloads, so a declined retry means that connectivity is not (the only) problem here
        m_failedDueToConnectivity = !m_abortedByUser && NetJob::connectivityFailureCount() != m_connectivityFailuresBefore &&
                                    NetJob::declinedRetryCount() == m_declinedRetriesBefore;
        QString reason = tr("Failed to prepare instance:\n%1\n\n").arg(m_task->failReason());
        m_task.reset();
        emit logLine(reason, MessageLevel::Fatal);
        emitFailed(reason);
    }
}

bool TaskStepWrapper::canAbort() const
{
    if (m_task) {
        return m_task->canAbort();
    }
    return true;
}

bool TaskStepWrapper::abort()
{
    m_abortedByUser = true;
    if (m_task && m_task->canAbort()) {
        if (m_task->abort()) {
            return true;
        }
        m_abortedByUser = false;
        return false;
    }
    if (Task::abort()) {
        return true;
    }
    m_abortedByUser = false;
    return false;
}
