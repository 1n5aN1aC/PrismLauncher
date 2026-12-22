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

#include "OfflineVerifyDialog.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QComboBox>
#include <QFile>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMetaObject>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QSet>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>

#include "Application.h"
#include "FileSystem.h"
#include "InstanceList.h"
#include "minecraft/MinecraftInstance.h"
#include "minecraft/OfflineCacheTask.h"
#include "minecraft/OfflineCacheUtils.h"
#include "minecraft/auth/AccountList.h"
#include "minecraft/update/ForgeProcessorsTask.h"
#include "tasks/SequentialTask.h"
#include "ui/dialogs/CustomMessageBox.h"

OfflineVerifyDialog::OfflineVerifyDialog(MinecraftInstance* selectedInstance, QWidget* parent)
    : QDialog(parent), m_selectedInstance(selectedInstance)
{
    setWindowTitle(tr("Verify and Repair Offline Readiness"));
    resize(980, 620);

    auto* mainLayout = new QVBoxLayout(this);

    // Top controls row
    auto* controlsLayout = new QHBoxLayout();
    controlsLayout->addWidget(new QLabel(tr("Scope:"), this));

    m_scopeCombo = new QComboBox(this);
    if (m_selectedInstance) {
        m_scopeCombo->addItem(tr("Selected instance (%1)").arg(m_selectedInstance->name()), static_cast<int>(Scope::SelectedInstance));
    }
    m_scopeCombo->addItem(tr("Cached archive"), static_cast<int>(Scope::CachedArchive));
    m_scopeCombo->addItem(tr("All instances"), static_cast<int>(Scope::AllInstances));
    m_scopeCombo->addItem(tr("All instances + cached archive"), static_cast<int>(Scope::AllInstancesAndArchive));
    controlsLayout->addWidget(m_scopeCombo);

    m_deepCheck = new QCheckBox(tr("Deep verify (SHA-1 & Java executability)"), this);
    m_deepCheck->setToolTip(
        tr("Computes SHA-1 checksums for libraries and asset copies and executes JavaCheck on configured Java runtimes."));
    controlsLayout->addWidget(m_deepCheck);

    controlsLayout->addStretch(1);

    m_verifyBtn = new QPushButton(tr("Verify"), this);
    m_verifyBtn->setDefault(true);
    controlsLayout->addWidget(m_verifyBtn);

    m_abortBtn = new QPushButton(tr("Abort"), this);
    m_abortBtn->setEnabled(false);
    controlsLayout->addWidget(m_abortBtn);

    mainLayout->addLayout(controlsLayout);

    // Filter row
    auto* filterLayout = new QHBoxLayout();
    m_filterEdit = new QLineEdit(this);
    m_filterEdit->setPlaceholderText(tr("Filter by target, path, issue, or detail..."));
    filterLayout->addWidget(m_filterEdit, 1);

    m_showInfoCheck = new QCheckBox(tr("Show info / unverified notes"), this);
    m_showInfoCheck->setChecked(true);
    filterLayout->addWidget(m_showInfoCheck);
    mainLayout->addLayout(filterLayout);

    // Summary & progress
    m_summaryLabel = new QLabel(tr("Select a scope and click Verify to inspect offline readiness."), this);
    m_summaryLabel->setWordWrap(true);
    mainLayout->addWidget(m_summaryLabel);

    m_progressBar = new QProgressBar(this);
    m_progressBar->setRange(0, 100);
    m_progressBar->setValue(0);
    m_progressBar->setVisible(false);
    mainLayout->addWidget(m_progressBar);

    // Flat filterable results table
    m_resultsTree = new QTreeWidget(this);
    m_resultsTree->setRootIsDecorated(false);
    m_resultsTree->setUniformRowHeights(true);
    m_resultsTree->setAlternatingRowColors(true);
    m_resultsTree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_resultsTree->setHeaderLabels({
        tr("Severity"),
        tr("Target"),
        tr("Category"),
        tr("Issue"),
        tr("Launch"),
        tr("Repair"),
        tr("Path"),
        tr("Detail"),
    });
    m_resultsTree->header()->setStretchLastSection(true);
    m_resultsTree->header()->setSectionResizeMode(QHeaderView::Interactive);
    m_resultsTree->setColumnWidth(0, 75);
    m_resultsTree->setColumnWidth(1, 160);
    m_resultsTree->setColumnWidth(2, 105);
    m_resultsTree->setColumnWidth(3, 120);
    m_resultsTree->setColumnWidth(4, 70);
    m_resultsTree->setColumnWidth(5, 130);
    m_resultsTree->setColumnWidth(6, 220);
    mainLayout->addWidget(m_resultsTree, 1);

    // Action buttons row
    auto* btnLayout = new QHBoxLayout();
    m_repairOfflineBtn = new QPushButton(tr("Repair Offline"), this);
    m_runProcessorsBtn = new QPushButton(tr("Run Forge Processors"), this);
    m_repairOnlineBtn = new QPushButton(tr("Repair Online..."), this);
    m_copyReportBtn = new QPushButton(tr("Copy Report"), this);
    m_saveReportBtn = new QPushButton(tr("Save Report..."), this);
    m_closeBtn = new QPushButton(tr("Close"), this);

    btnLayout->addWidget(m_repairOfflineBtn);
    btnLayout->addWidget(m_runProcessorsBtn);
    btnLayout->addWidget(m_repairOnlineBtn);
    btnLayout->addStretch(1);
    btnLayout->addWidget(m_copyReportBtn);
    btnLayout->addWidget(m_saveReportBtn);
    btnLayout->addWidget(m_closeBtn);
    mainLayout->addLayout(btnLayout);

    connect(m_verifyBtn, &QPushButton::clicked, this, &OfflineVerifyDialog::startVerify);
    connect(m_abortBtn, &QPushButton::clicked, this, &OfflineVerifyDialog::abortActiveTask);
    connect(m_repairOfflineBtn, &QPushButton::clicked, this, &OfflineVerifyDialog::runOfflineRepair);
    connect(m_runProcessorsBtn, &QPushButton::clicked, this, &OfflineVerifyDialog::runForgeProcessors);
    connect(m_repairOnlineBtn, &QPushButton::clicked, this, &OfflineVerifyDialog::runOnlineRepair);
    connect(m_copyReportBtn, &QPushButton::clicked, this, &OfflineVerifyDialog::copyReport);
    connect(m_saveReportBtn, &QPushButton::clicked, this, &OfflineVerifyDialog::saveReport);
    connect(m_closeBtn, &QPushButton::clicked, this, &QDialog::reject);
    connect(m_filterEdit, &QLineEdit::textChanged, this, &OfflineVerifyDialog::populateTable);
    connect(m_showInfoCheck, &QCheckBox::toggled, this, &OfflineVerifyDialog::populateTable);
    connect(m_scopeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] {
        if (m_busy) {
            return;
        }
        m_report = {};
        populateTable();
        m_summaryLabel->setText(tr("Scope changed. Click Verify to inspect offline readiness."));
        updateButtonStates();
    });

    updateButtonStates();
}

OfflineVerifyDialog::~OfflineVerifyDialog()
{
    m_aborted = true;
    if (m_offlineRepairCancelled) {
        m_offlineRepairCancelled->store(true, std::memory_order_relaxed);
    }
    if (m_activeTask) {
        m_activeTask->disconnect(this);
        if (m_activeTask->isRunning() && m_activeTask->canAbort()) {
            m_activeTask->abort();
        }
    }
}

void OfflineVerifyDialog::reject()
{
    if (m_busy) {
        m_summaryLabel->setText(tr("An operation is in progress. Click Abort and wait for it to finish before closing."));
        return;
    }
    QDialog::reject();
}

void OfflineVerifyDialog::closeEvent(QCloseEvent* event)
{
    if (m_busy) {
        m_summaryLabel->setText(tr("An operation is in progress. Click Abort and wait for it to finish before closing."));
        event->ignore();
        return;
    }
    QDialog::closeEvent(event);
}

void OfflineVerifyDialog::onOfflineModeChanged(bool)
{
    updateButtonStates();
}

void OfflineVerifyDialog::gatherTargets(QList<MinecraftInstance*>& instancesOut,
                                        QList<OfflineCacheUtils::CachedMarker>& markersOut) const
{
    instancesOut.clear();
    markersOut.clear();

    const auto scope = static_cast<Scope>(m_scopeCombo->currentData().toInt());
    if (scope == Scope::SelectedInstance) {
        if (m_selectedInstance) {
            instancesOut.append(m_selectedInstance);
        }
    } else if (scope == Scope::AllInstances || scope == Scope::AllInstancesAndArchive) {
        if (auto* instList = APPLICATION->instances()) {
            for (int i = 0; i < instList->count(); ++i) {
                if (auto* mc = instList->at(i)) {
                    instancesOut.append(mc);
                }
            }
        }
    }

    if (scope == Scope::CachedArchive || scope == Scope::AllInstancesAndArchive) {
        markersOut = OfflineCacheUtils::listMarkers();
    }
}

MinecraftInstance* OfflineVerifyDialog::findInstanceById(const QString& id) const
{
    if (id.startsWith(QLatin1String("archive:"))) {
        return nullptr;
    }
    if (auto* instList = APPLICATION->instances()) {
        return instList->getInstanceById(id);
    }
    return nullptr;
}

void OfflineVerifyDialog::setBusy(bool busy, const QString& statusText)
{
    m_busy = busy;
    m_progressBar->setVisible(busy);
    if (busy) {
        m_progressBar->setRange(0, 100);
        m_progressBar->setValue(0);
    }
    if (!statusText.isEmpty()) {
        m_summaryLabel->setText(statusText);
    }
    updateButtonStates();
}

void OfflineVerifyDialog::updateButtonStates()
{
    const bool offlineMode = APPLICATION->settings()->get(QStringLiteral("OfflineMode")).toBool();
    const bool hasFindings = !m_report.findings.isEmpty();

    // Cache running and known instance IDs once to avoid O(findings * instances) scans.
    QSet<QString> runningIds;
    QSet<QString> instanceIds;
    if (auto* instList = APPLICATION->instances()) {
        for (int i = 0; i < instList->count(); ++i) {
            if (auto* mc = instList->at(i)) {
                instanceIds.insert(mc->id());
                if (mc->isRunning()) {
                    runningIds.insert(mc->id());
                }
            }
        }
    }

    bool hasOfflineRepair = false;
    bool hasProcessors = false;
    bool hasOnlineRepair = false;
    for (const auto& f : m_report.findings) {
        if (runningIds.contains(f.targetId)) {
            continue;
        }
        if (f.repair == OfflineVerify::RepairKind::ReconstructAssetCopy || f.repair == OfflineVerify::RepairKind::RestoreAssetObject
            || f.repair == OfflineVerify::RepairKind::CopyFmlFromCache) {
            hasOfflineRepair = true;
        } else if (f.repair == OfflineVerify::RepairKind::RunForgeProcessors && instanceIds.contains(f.targetId)) {
            hasProcessors = true;
        } else if (f.repair == OfflineVerify::RepairKind::RedownloadOnline || f.repair == OfflineVerify::RepairKind::ReinstallJavaOnline) {
            hasOnlineRepair = true;
        }
    }

    m_scopeCombo->setEnabled(!m_busy);
    m_deepCheck->setEnabled(!m_busy);
    m_verifyBtn->setEnabled(!m_busy);
    m_abortBtn->setEnabled(m_busy);
    m_repairOfflineBtn->setEnabled(!m_busy && hasOfflineRepair);
    m_runProcessorsBtn->setEnabled(!m_busy && hasProcessors);
    m_repairOnlineBtn->setEnabled(!m_busy && hasOnlineRepair && !offlineMode);
    m_repairOnlineBtn->setToolTip(
        offlineMode ? tr("Disable Offline Mode to download missing or corrupt files.") : tr("Download missing or corrupt files online."));
    m_copyReportBtn->setEnabled(hasFindings || m_report.targetsChecked > 0);
    m_saveReportBtn->setEnabled(hasFindings || m_report.targetsChecked > 0);
    m_closeBtn->setEnabled(!m_busy);
}

void OfflineVerifyDialog::startVerify()
{
    if (m_busy) {
        return;
    }

    QList<MinecraftInstance*> instances;
    QList<OfflineCacheUtils::CachedMarker> markers;
    gatherTargets(instances, markers);

    if (instances.isEmpty() && markers.isEmpty()) {
        m_report = {};
        populateTable();
        m_summaryLabel->setText(tr("No targets found for the selected scope."));
        updateButtonStates();
        return;
    }

    OfflineVerifyTask::Options opts;
    opts.deep = m_deepCheck->isChecked();
    opts.checkJavaRuntime = opts.deep;

    auto task = makeShared<OfflineVerifyTask>(instances, markers, opts);
    m_activeTask = task;
    m_aborted = false;
    setBusy(true, tr("Starting offline readiness verification..."));

    connect(task.get(), &Task::status, this, [this](const QString& status) { m_summaryLabel->setText(status); });
    connect(task.get(), &Task::progress, this, [this](qint64 current, qint64 total) {
        if (total > 0) {
            m_progressBar->setRange(0, 100);
            m_progressBar->setValue(static_cast<int>((current * 100) / total));
        } else {
            m_progressBar->setRange(0, 0);
        }
    });
    connect(task.get(), &Task::finished, this, [this, task] {
        m_report = task->report();
        m_activeTask.reset();
        populateTable();
        setBusy(false, m_report.summaryText());
    });

    task->start();
}

void OfflineVerifyDialog::abortActiveTask()
{
    m_aborted = true;
    if (m_offlineRepairCancelled) {
        m_offlineRepairCancelled->store(true, std::memory_order_relaxed);
    }
    m_abortBtn->setEnabled(false);
    m_summaryLabel->setText(tr("Aborting..."));
    if (m_activeTask && m_activeTask->isRunning() && m_activeTask->canAbort()) {
        m_activeTask->abort();
    }
}

void OfflineVerifyDialog::populateTable()
{
    m_resultsTree->clear();
    const QString filter = m_filterEdit->text().trimmed().toLower();
    const bool showInfo = m_showInfoCheck->isChecked();

    for (const auto& f : m_report.findings) {
        if (!showInfo && f.severity == OfflineVerify::IssueSeverity::Info) {
            continue;
        }
        const QString sevText = OfflineVerify::severityDisplayName(f.severity);
        const QString catText = OfflineVerify::categoryDisplayName(f.category);
        const QString kindText = OfflineVerify::issueKindDisplayName(f.kind);
        const QString launchText = f.launchBlocker ? tr("Blocker") : tr("OK / Gap");
        const QString repairText = OfflineVerify::repairKindDisplayName(f.repair);

        if (!filter.isEmpty()) {
            const QString hay =
                QStringList{ sevText, f.targetLabel, catText, kindText, repairText, f.path, f.message }.join(QLatin1Char(' ')).toLower();
            if (!hay.contains(filter)) {
                continue;
            }
        }

        auto* item = new QTreeWidgetItem(m_resultsTree, { sevText, f.targetLabel, catText, kindText, launchText, repairText, f.path, f.message });
        item->setToolTip(6, f.path);
        item->setToolTip(7, f.message);
        if (f.severity == OfflineVerify::IssueSeverity::Error) {
            item->setForeground(0, QColor(0xc0, 0x39, 0x2b));
        } else if (f.severity == OfflineVerify::IssueSeverity::Warning) {
            item->setForeground(0, QColor(0xd3, 0x54, 0x00));
        } else {
            item->setForeground(0, QColor(0x29, 0x80, 0xb9));
        }
    }
}

void OfflineVerifyDialog::runOfflineRepair()
{
    if (m_busy) {
        return;
    }

    struct CopyWorkItem {
        QString source;
        QString dest;
        qint64 expectedSize = -1;
        QString expectedSha1;
    };

    QList<CopyWorkItem> items;
    QSet<QString> seenDests;
    int skippedRunning = 0;

    QSet<QString> runningIds;
    if (auto* instList = APPLICATION->instances()) {
        for (int i = 0; i < instList->count(); ++i) {
            if (auto* mc = instList->at(i); mc && mc->isRunning()) {
                runningIds.insert(mc->id());
            }
        }
    }

    for (const auto& f : m_report.findings) {
        if (runningIds.contains(f.targetId)) {
            ++skippedRunning;
            continue;
        }
        if (f.altPath.isEmpty()) {
            continue;
        }
        const QString destKey = QDir::cleanPath(QFileInfo(f.path).absoluteFilePath());
        if (seenDests.contains(destKey)) {
            continue;
        }
        if (f.repair == OfflineVerify::RepairKind::ReconstructAssetCopy || f.repair == OfflineVerify::RepairKind::RestoreAssetObject) {
            seenDests.insert(destKey);
            items.append({ f.altPath, f.path, f.expectedSize, f.expectedSha1 });
        } else if (f.repair == OfflineVerify::RepairKind::CopyFmlFromCache) {
            seenDests.insert(destKey);
            items.append({ f.altPath, f.path, -1, f.expectedSha1 });
        }
    }

    if (items.isEmpty()) {
        return;
    }

    m_aborted = false;
    auto cancelled = std::make_shared<std::atomic_bool>(false);
    m_offlineRepairCancelled = cancelled;
    setBusy(true, tr("Repairing %1 file(s) offline...").arg(items.size()));
    m_progressBar->setRange(0, 100);
    QPointer<OfflineVerifyDialog> self(this);

    (void)QtConcurrent::run([self, items = std::move(items), skippedRunning, cancelled]() {
        int repaired = 0;
        bool wasAborted = false;
        QStringList errors;
        const int total = static_cast<int>(items.size());

        for (int i = 0; i < total; ++i) {
            if (cancelled->load(std::memory_order_relaxed)) {
                wasAborted = true;
                break;
            }
            const auto& it = items.at(i);
            QString err;
            if (OfflineVerify::atomicCopyVerified(it.source, it.dest, it.expectedSize, it.expectedSha1, &err)) {
                ++repaired;
            } else {
                errors.append(QStringLiteral("• %1: %2").arg(it.dest, err));
            }
            if ((i + 1) % 25 == 0 || i + 1 == total) {
                QMetaObject::invokeMethod(
                    self,
                    [self, done = i + 1, total] {
                        if (!self) {
                            return;
                        }
                        self->m_progressBar->setValue((done * 100) / std::max(1, total));
                    },
                    Qt::QueuedConnection);
            }
        }

        QMetaObject::invokeMethod(
            self,
            [self, repaired, skippedRunning, errors, wasAborted]() {
                if (!self) {
                    return;
                }
                self->m_offlineRepairCancelled.reset();
                OfflineCacheUtils::invalidateVerificationCache();
                QString summary = wasAborted
                                      ? tr("Offline repair aborted (%1 file(s) repaired before stopping).").arg(repaired)
                                      : tr("Offline repair completed: %1 file(s) repaired.").arg(repaired);
                if (skippedRunning > 0) {
                    summary += QLatin1Char(' ') + tr("%1 item(s) skipped because their instance is running.").arg(skippedRunning);
                }
                self->setBusy(false, summary);
                auto* box = CustomMessageBox::selectable(self, tr("Offline Repair"), summary,
                                                         (errors.isEmpty() && !wasAborted) ? QMessageBox::Information : QMessageBox::Warning);
                if (!errors.isEmpty()) {
                    box->setDetailedText(errors.join(QLatin1Char('\n')));
                }
                box->exec();
                // Always re-verify so the report stays accurate (including after abort).
                self->startVerify();
            },
            Qt::QueuedConnection);
    });
}

void OfflineVerifyDialog::runForgeProcessors()
{
    if (m_busy) {
        return;
    }

    QSet<QString> seenIds;
    m_processorQueue.clear();
    m_processorErrors.clear();
    for (const auto& f : m_report.findings) {
        if (f.repair != OfflineVerify::RepairKind::RunForgeProcessors) {
            continue;
        }
        if (seenIds.contains(f.targetId)) {
            continue;
        }
        if (auto* inst = findInstanceById(f.targetId); inst && !inst->isRunning()) {
            seenIds.insert(f.targetId);
            m_processorQueue.append(inst);
        }
    }

    if (m_processorQueue.isEmpty()) {
        return;
    }

    m_aborted = false;
    setBusy(true, tr("Running Forge/NeoForge processors offline..."));
    m_progressBar->setRange(0, 0);
    runNextProcessorInstance();
}

void OfflineVerifyDialog::runNextProcessorInstance()
{
    if (m_aborted || m_processorQueue.isEmpty()) {
        m_activeTask.reset();
        const bool ok = m_processorErrors.isEmpty() && !m_aborted;
        if (!m_aborted) {
            auto* box = CustomMessageBox::selectable(
                this, tr("Forge/NeoForge Processors"),
                ok ? tr("Forge/NeoForge processor check/regeneration finished.")
                   : tr("One or more Forge/NeoForge processor runs failed."),
                ok ? QMessageBox::Information : QMessageBox::Warning);
            if (!m_processorErrors.isEmpty()) {
                box->setDetailedText(m_processorErrors.join(QStringLiteral("\n\n")));
            }
            box->exec();
        }
        setBusy(false, m_aborted ? tr("Forge/NeoForge processors aborted.") : m_report.summaryText());
        return;
    }

    auto inst = m_processorQueue.takeFirst();
    if (!inst || inst->isRunning()) {
        runNextProcessorInstance();
        return;
    }

    m_summaryLabel->setText(tr("Running Forge/NeoForge processors for %1...").arg(inst->name()));
    auto task = makeShared<ForgeProcessorsTask>(inst);
    task->setOffline(true);
    const bool hasOverride = inst->settings()->get(QStringLiteral("OverrideJavaLocation")).toBool();
    const bool autoSwitch = APPLICATION->settings()->get(QStringLiteral("AutomaticJavaSwitch")).toBool();
    if (hasOverride || !autoSwitch) {
        const QString resolvedJava = FS::ResolveExecutable(inst->settings()->get(QStringLiteral("JavaPath")).toString());
        if (!resolvedJava.isEmpty()) {
            task->setJavaPath(resolvedJava);
        }
    }
    m_activeTask = task;

    connect(task.get(), &Task::finished, this, [this, task, id = inst->id(), name = inst->name()] {
        const bool succeeded = task->wasSuccessful();
        const bool userAborted = task->getState() == Task::State::AbortedByUser;
        if (!succeeded && !userAborted) {
            m_processorErrors.append(QStringLiteral("%1:\n%2").arg(name, task->failReason()));
        }
        if (!userAborted) {
            for (auto& f : m_report.findings) {
                if (f.targetId == id && f.category == OfflineVerify::CheckCategory::ForgeProcessors) {
                    if (succeeded) {
                        f.severity = OfflineVerify::IssueSeverity::Ok;
                        f.kind = OfflineVerify::IssueKind::Ok;
                        f.repair = OfflineVerify::RepairKind::None;
                        f.message = tr("Forge/NeoForge processors verified/regenerated successfully.");
                    } else {
                        f.severity = OfflineVerify::IssueSeverity::Error;
                        f.kind = OfflineVerify::IssueKind::ProcessorFailed;
                        f.message = task->failReason();
                        f.launchBlocker = true;
                    }
                }
            }
            populateTable();
        }
        runNextProcessorInstance();
    });
    task->start();
}

void OfflineVerifyDialog::finalizeQuarantinedBackups(const QList<QuarantinedItem>& backups,
                                                        std::function<void(const QStringList& errors)> onDone)
{
    if (backups.isEmpty()) {
        onDone({});
        return;
    }
    QPointer<OfflineVerifyDialog> self(this);
    (void)QtConcurrent::run([self, backups, onDone = std::move(onDone)]() {
        QStringList errors;
        for (const auto& item : backups) {
            QString err;
            if (!OfflineVerify::restoreQuarantinedFile(item.backupPath, item.path, &err, item.expectedSize, item.expectedSha1,
                                                       item.checkZip)) {
                errors.append(QStringLiteral("• %1: %2").arg(item.path, err));
            }
        }
        QMetaObject::invokeMethod(
            self,
            [self, errors, onDone]() {
                if (!self) {
                    return;
                }
                onDone(errors);
            },
            Qt::QueuedConnection);
    });
}

void OfflineVerifyDialog::runSequentialTasks(const QList<Task::Ptr>& tasks,
                                               const QString& label,
                                               std::function<void(bool ok, const QString& error)> onDone)
{
    if (tasks.isEmpty()) {
        onDone(true, {});
        return;
    }

    auto seq = makeShared<SequentialTask>(label);
    for (const auto& t : tasks) {
        seq->addTask(t);
    }
    m_activeTask = seq;
    connect(seq.get(), &Task::status, this, [this](const QString& st) { m_summaryLabel->setText(st); });
    connect(seq.get(), &Task::progress, this, [this](qint64 current, qint64 total) {
        if (total > 0) {
            m_progressBar->setRange(0, 100);
            m_progressBar->setValue(static_cast<int>((current * 100) / total));
        }
    });
    connect(seq.get(), &Task::finished, this, [this, seq, onDone] {
        m_activeTask.reset();
        onDone(seq->wasSuccessful(), seq->failReason());
    });
    seq->start();
}

void OfflineVerifyDialog::runOnlineRepair()
{
    if (m_busy) {
        return;
    }
    if (APPLICATION->settings()->get(QStringLiteral("OfflineMode")).toBool()) {
        CustomMessageBox::selectable(this, tr("Offline Mode"), tr("Cannot download files while Offline Mode is enabled."),
                                     QMessageBox::Warning)
            ->exec();
        updateButtonStates();
        return;
    }
    if (APPLICATION->accounts()->count() <= 0) {
        CustomMessageBox::selectable(this, tr("Error"),
                                     tr("Cannot download Minecraft or update instances unless you have at least "
                                        "one account added.\nPlease add an account."),
                                     QMessageBox::Warning)
            ->exec();
        return;
    }

    QList<QPointer<MinecraftInstance>> instancesToRepair;
    QSet<QString> seenInstIds;
    QSet<QString> seenArchiveIds;
    QList<OfflineCacheTask::ExactTarget> exactArchiveTargets;
    QSet<QString> scheduledTargetIds;
    QList<QuarantinedItem> quarantinedBackups;
    QStringList quarantineErrors;

    const auto existingMarkers = OfflineCacheUtils::listMarkers();

    // Pass 1: determine exactly which targets will actually be repaired.
    for (const auto& f : m_report.findings) {
        if (f.repair != OfflineVerify::RepairKind::RedownloadOnline && f.repair != OfflineVerify::RepairKind::ReinstallJavaOnline) {
            continue;
        }
        if (f.targetId.startsWith(QLatin1String("archive:"))) {
            if (seenArchiveIds.contains(f.targetId)) {
                continue;
            }
            for (const auto& m : existingMarkers) {
                const QString mid = QStringLiteral("archive:%1@%2/%3").arg(m.uid, m.mcVersion, m.version);
                if (mid == f.targetId) {
                    seenArchiveIds.insert(f.targetId);
                    scheduledTargetIds.insert(f.targetId);
                    const bool isVanilla = m.uid == QLatin1String("net.minecraft");
                    exactArchiveTargets.append(OfflineCacheTask::ExactTarget{
                        .mcVersion = isVanilla ? m.version : m.mcVersion,
                        .loaderUid = isVanilla ? QString() : m.uid,
                        .loaderVersion = isVanilla ? QString() : m.version,
                        .downloadJava = m.hasJava,
                    });
                    break;
                }
            }
        } else if (auto* inst = findInstanceById(f.targetId)) {
            if (!inst->isRunning() && !seenInstIds.contains(f.targetId)) {
                seenInstIds.insert(f.targetId);
                scheduledTargetIds.insert(f.targetId);
                instancesToRepair.append(inst);
            }
        }
    }

    if (instancesToRepair.isEmpty() && exactArchiveTargets.isEmpty()) {
        return;
    }

    // Pass 2: never quarantine shared files while any instance is running (since running instances are skipped during Verify).
    bool anyInstanceRunning = false;
    if (auto* instList = APPLICATION->instances()) {
        for (int i = 0; i < instList->count(); ++i) {
            if (auto* mc = instList->at(i); mc && mc->isRunning()) {
                anyInstanceRunning = true;
                break;
            }
        }
    }

    // Pass 3: quarantine confirmed-corrupt files ONLY for actually scheduled targets when no instance is running.
    // Skip AssetCopy paths because online downloads only fetch backing Asset objects, not virtual/resources copies.
    QSet<QString> quarantinedPaths;
    for (const auto& f : m_report.findings) {
        if (!scheduledTargetIds.contains(f.targetId) || f.repair != OfflineVerify::RepairKind::RedownloadOnline) {
            continue;
        }
        if (f.category == OfflineVerify::CheckCategory::AssetCopy) {
            continue;
        }
        if (f.path.isEmpty() || quarantinedPaths.contains(f.path) || !QFileInfo(f.path).isFile()) {
            continue;
        }
        if (f.kind == OfflineVerify::IssueKind::ZeroByte || f.kind == OfflineVerify::IssueKind::SizeMismatch
            || f.kind == OfflineVerify::IssueKind::Sha1Mismatch || f.kind == OfflineVerify::IssueKind::InvalidZip
            || f.kind == OfflineVerify::IssueKind::InvalidJson) {
            if (anyInstanceRunning) {
                quarantineErrors.append(QStringLiteral("• %1: %2").arg(f.path, tr("Skipped moving file aside while an instance is running.")));
                continue;
            }
            QString backup;
            QString err;
            if (OfflineVerify::quarantineFile(f.path, &backup, &err) && !backup.isEmpty()) {
                quarantinedPaths.insert(f.path);
                const bool checkZip = f.path.toLower().endsWith(QLatin1String(".jar")) || f.path.toLower().endsWith(QLatin1String(".zip"));
                quarantinedBackups.append(QuarantinedItem{
                    .path = f.path,
                    .backupPath = backup,
                    .expectedSize = f.expectedSize,
                    .expectedSha1 = f.expectedSha1,
                    .checkZip = checkZip,
                });
            } else if (!err.isEmpty()) {
                quarantineErrors.append(QStringLiteral("• %1: %2").arg(f.path, err));
            }
        }
    }

    if (!quarantineErrors.isEmpty()) {
        auto* warnBox = CustomMessageBox::selectable(
            this, tr("Online Repair Warning"),
            tr("Some corrupt files could not be moved aside and may not be re-downloaded."),
            QMessageBox::Warning);
        warnBox->setDetailedText(quarantineErrors.join(QLatin1Char('\n')));
        warnBox->exec();
    }

    QList<Task::Ptr> repairTasks;
    for (const auto& inst : instancesToRepair) {
        if (!inst) {
            continue;
        }
        for (const auto& t : inst->createDownloadTasks()) {
            repairTasks.append(t);
        }
    }
    shared_qobject_ptr<OfflineCacheTask> archiveCacheTask;
    if (!exactArchiveTargets.isEmpty()) {
        archiveCacheTask = makeShared<OfflineCacheTask>(exactArchiveTargets);
        repairTasks.append(archiveCacheTask);
    }

    m_aborted = false;
    setBusy(true, tr("Repairing missing/corrupt files online..."));
    runSequentialTasks(
        repairTasks, tr("Online Offline-Readiness Repair"), [this, quarantinedBackups, archiveCacheTask](bool ok, const QString& error) {
            const bool aborted = m_aborted;
            const bool partialArchiveFailures = archiveCacheTask && archiveCacheTask->hasFailures();
            const QString archiveFailureDetails = partialArchiveFailures ? archiveCacheTask->failureDetails() : QString();
            const bool fullyOk = ok && !partialArchiveFailures;

            m_summaryLabel->setText(tr("Finalizing repaired files..."));
            finalizeQuarantinedBackups(
                quarantinedBackups, [this, fullyOk, ok, error, partialArchiveFailures, archiveFailureDetails, aborted](
                                        const QStringList& rollbackErrors) {
                    OfflineCacheUtils::invalidateVerificationCache();
                    setBusy(false, fullyOk ? tr("Online repair finished. Re-verifying...")
                                           : tr("Online repair finished with issues. Re-verifying..."));
                    if ((!fullyOk && !aborted) || !rollbackErrors.isEmpty()) {
                        QString msg;
                        if (!ok) {
                            msg = tr("Online repair did not complete:\n%1").arg(error);
                        } else if (partialArchiveFailures) {
                            msg = tr("Some archived targets failed to repair.");
                        } else {
                            msg = tr("Online repair finished, but some backups could not be restored.");
                        }
                        QStringList details;
                        if (!archiveFailureDetails.isEmpty()) {
                            details.append(archiveFailureDetails);
                        }
                        if (!rollbackErrors.isEmpty()) {
                            details.append(rollbackErrors);
                        }
                        auto* box = CustomMessageBox::selectable(this, tr("Online Repair"), msg, QMessageBox::Warning);
                        if (!details.isEmpty()) {
                            box->setDetailedText(details.join(QStringLiteral("\n\n")));
                        }
                        box->exec();
                    }
                    if (!aborted) {
                        startVerify();
                    }
                });
        });
}

void OfflineVerifyDialog::copyReport()
{
    QApplication::clipboard()->setText(m_report.toPlainText());
    m_summaryLabel->setText(tr("Report copied to clipboard."));
}

void OfflineVerifyDialog::saveReport()
{
    const QString path = QFileDialog::getSaveFileName(this, tr("Save Offline Verification Report"),
                                                      QStringLiteral("offline-readiness-report.txt"),
                                                      tr("Text Files (*.txt);;All Files (*)"));
    if (path.isEmpty()) {
        return;
    }
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        CustomMessageBox::selectable(this, tr("Save Failed"), tr("Could not write report: %1").arg(file.errorString()),
                                     QMessageBox::Warning)
            ->exec();
        return;
    }
    file.write(m_report.toPlainText().toUtf8());
    file.close();
    m_summaryLabel->setText(tr("Report saved to %1").arg(path));
}
