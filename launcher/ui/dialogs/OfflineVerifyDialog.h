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

#include <QDialog>
#include <QList>
#include <QPair>
#include <QPointer>
#include <QString>
#include <atomic>
#include <memory>

#include "minecraft/OfflineVerifyTask.h"
#include "tasks/Task.h"

class MinecraftInstance;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QTreeWidget;

class OfflineVerifyDialog : public QDialog {
    Q_OBJECT

   public:
    explicit OfflineVerifyDialog(MinecraftInstance* selectedInstance = nullptr, QWidget* parent = nullptr);
    ~OfflineVerifyDialog() override;

   public slots:
    void onOfflineModeChanged(bool offline);
    void reject() override;

   protected:
    void closeEvent(QCloseEvent* event) override;

   private slots:
    void startVerify();
    void abortActiveTask();
    void runOfflineRepair();
    void runForgeProcessors();
    void runOnlineRepair();
    void copyReport();
    void saveReport();
    void populateTable();
    void updateButtonStates();

   private:
    enum class Scope {
        SelectedInstance,
        CachedArchive,
        AllInstances,
        AllInstancesAndArchive,
    };

    struct QuarantinedItem {
        QString path;
        QString backupPath;
        qint64 expectedSize = -1;
        QString expectedSha1;
        bool checkZip = false;
    };

    void gatherTargets(QList<MinecraftInstance*>& instancesOut, QList<OfflineCacheUtils::CachedMarker>& markersOut) const;
    void setBusy(bool busy, const QString& statusText = {});
    void runSequentialTasks(const QList<Task::Ptr>& tasks,
                            const QString& label,
                            std::function<void(bool ok, const QString& error)> onDone);
    void finalizeQuarantinedBackups(const QList<QuarantinedItem>& backups, std::function<void(const QStringList& errors)> onDone);
    void runNextProcessorInstance();
    MinecraftInstance* findInstanceById(const QString& id) const;

    QPointer<MinecraftInstance> m_selectedInstance;
    OfflineVerify::OfflineVerifyReport m_report;
    Task::Ptr m_activeTask;
    std::shared_ptr<std::atomic_bool> m_offlineRepairCancelled;
    bool m_busy = false;
    bool m_aborted = false;

    QList<QPointer<MinecraftInstance>> m_processorQueue;
    QStringList m_processorErrors;

    QComboBox* m_scopeCombo = nullptr;
    QCheckBox* m_deepCheck = nullptr;
    QCheckBox* m_showInfoCheck = nullptr;
    QLineEdit* m_filterEdit = nullptr;
    QLabel* m_summaryLabel = nullptr;
    QProgressBar* m_progressBar = nullptr;
    QTreeWidget* m_resultsTree = nullptr;

    QPushButton* m_verifyBtn = nullptr;
    QPushButton* m_abortBtn = nullptr;
    QPushButton* m_repairOfflineBtn = nullptr;
    QPushButton* m_runProcessorsBtn = nullptr;
    QPushButton* m_repairOnlineBtn = nullptr;
    QPushButton* m_copyReportBtn = nullptr;
    QPushButton* m_saveReportBtn = nullptr;
    QPushButton* m_closeBtn = nullptr;
};
