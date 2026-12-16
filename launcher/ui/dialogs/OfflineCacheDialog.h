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
#include <QSet>
#include <QStringList>

#include "meta/VersionList.h"
#include "tasks/Task.h"

class QCheckBox;
class QDialogButtonBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QTreeWidget;
class QTreeWidgetItem;

class OfflineCacheDialog : public QDialog {
    Q_OBJECT

   public:
    explicit OfflineCacheDialog(QWidget* parent = nullptr);
    ~OfflineCacheDialog() override = default;

    QStringList selectedVersions() const;
    bool includeLoaders() const;
    bool downloadJava() const;

   private slots:
    void onVersionListLoaded();
    void onVersionListFailed(const QString& reason);
    void populateVersions();
    void onItemChanged(QTreeWidgetItem* item, int column);
    void updateSelectionState();

   private:
    Meta::VersionList::Ptr m_mcList;
    Task::Ptr m_loadTask;
    QSet<QString> m_checkedVersions;

    QLineEdit* m_searchEdit = nullptr;
    QCheckBox* m_releasesCheck = nullptr;
    QCheckBox* m_snapshotsCheck = nullptr;
    QCheckBox* m_betasCheck = nullptr;
    QCheckBox* m_alphasCheck = nullptr;
    QProgressBar* m_loadingBar = nullptr;
    QTreeWidget* m_versionTree = nullptr;
    QCheckBox* m_loadersCheck = nullptr;
    QCheckBox* m_javaCheck = nullptr;
    QLabel* m_selectionLabel = nullptr;
    QPushButton* m_clearBtn = nullptr;
    QDialogButtonBox* m_buttonBox = nullptr;
};
