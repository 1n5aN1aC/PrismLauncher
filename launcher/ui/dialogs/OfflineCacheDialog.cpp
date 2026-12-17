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

#include "OfflineCacheDialog.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTreeWidget>
#include <QVBoxLayout>

#include "Application.h"
#include "BuildConfig.h"
#include "meta/Index.h"
#include "meta/Version.h"
#include "minecraft/OfflineCacheUtils.h"
#include "ui/dialogs/CustomMessageBox.h"

OfflineCacheDialog::OfflineCacheDialog(QWidget* parent) : QDialog(parent)
{
    OfflineCacheUtils::invalidateVerificationCache();
    setWindowTitle(tr("Download Versions for Offline Use"));
    resize(620, 560);

    auto* mainLayout = new QVBoxLayout(this);

    auto* introLabel = new QLabel(
        tr("Select one or more Minecraft versions to cache locally. Assets, libraries, client JARs, and metadata will be "
           "downloaded so you can create and launch instances in Offline Mode."),
        this);
    introLabel->setWordWrap(true);
    mainLayout->addWidget(introLabel);

    // Search + type filter row
    auto* filterRow = new QHBoxLayout();
    m_searchEdit = new QLineEdit(this);
    m_searchEdit->setPlaceholderText(tr("Filter versions..."));
    m_searchEdit->setClearButtonEnabled(true);
    filterRow->addWidget(m_searchEdit, 1);

    m_releasesCheck = new QCheckBox(tr("Releases"), this);
    m_releasesCheck->setChecked(true);
    m_snapshotsCheck = new QCheckBox(tr("Snapshots"), this);
    m_betasCheck = new QCheckBox(tr("Betas"), this);
    m_alphasCheck = new QCheckBox(tr("Alphas"), this);

    filterRow->addWidget(m_releasesCheck);
    filterRow->addWidget(m_snapshotsCheck);
    filterRow->addWidget(m_betasCheck);
    filterRow->addWidget(m_alphasCheck);
    mainLayout->addLayout(filterRow);

    m_loadingBar = new QProgressBar(this);
    m_loadingBar->setRange(0, 0);
    mainLayout->addWidget(m_loadingBar);

    m_versionTree = new QTreeWidget(this);
    m_versionTree->setHeaderLabels({ tr("Version"), tr("Released"), tr("Type") });
    m_versionTree->setRootIsDecorated(false);
    m_versionTree->setAlternatingRowColors(true);
    m_versionTree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_versionTree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_versionTree->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    mainLayout->addWidget(m_versionTree, 1);

    // Options
    m_loadersCheck = new QCheckBox(
        tr("Also download latest recommended modloaders for each version (Forge, NeoForge, Fabric, Quilt, LiteLoader)"), this);
    m_loadersCheck->setChecked(true);
    mainLayout->addWidget(m_loadersCheck);

    m_javaCheck = new QCheckBox(tr("Also download compatible Java runtime(s), even if Java is installed on this computer"), this);
    m_javaCheck->setChecked(BuildConfig.JAVA_DOWNLOADER_ENABLED);
    m_javaCheck->setVisible(BuildConfig.JAVA_DOWNLOADER_ENABLED);
    mainLayout->addWidget(m_javaCheck);

    // Bottom bar
    auto* bottomRow = new QHBoxLayout();
    m_selectionLabel = new QLabel(this);
    bottomRow->addWidget(m_selectionLabel);
    bottomRow->addStretch();

    m_clearBtn = new QPushButton(tr("Clear Selection"), this);
    bottomRow->addWidget(m_clearBtn);

    m_buttonBox = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    for (auto* btn : m_buttonBox->buttons()) {
        if (auto* pushBtn = qobject_cast<QPushButton*>(btn)) {
            pushBtn->setAutoDefault(false);
            pushBtn->setDefault(false);
        }
    }
    bottomRow->addWidget(m_buttonBox);
    mainLayout->addLayout(bottomRow);

    connect(m_searchEdit, &QLineEdit::textChanged, this, &OfflineCacheDialog::populateVersions);
    connect(m_releasesCheck, &QCheckBox::toggled, this, &OfflineCacheDialog::populateVersions);
    connect(m_snapshotsCheck, &QCheckBox::toggled, this, &OfflineCacheDialog::populateVersions);
    connect(m_betasCheck, &QCheckBox::toggled, this, &OfflineCacheDialog::populateVersions);
    connect(m_alphasCheck, &QCheckBox::toggled, this, &OfflineCacheDialog::populateVersions);
    connect(m_versionTree, &QTreeWidget::itemChanged, this, &OfflineCacheDialog::onItemChanged);
    connect(m_clearBtn, &QPushButton::clicked, this, [this] {
        m_checkedVersions.clear();
        populateVersions();
        updateSelectionState();
    });
    connect(m_buttonBox, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(m_buttonBox, &QDialogButtonBox::rejected, this, &QDialog::reject);

    updateSelectionState();

    // Load net.minecraft version list
    m_mcList = APPLICATION->metadataIndex()->get(QStringLiteral("net.minecraft"));
    if (m_mcList->isLoaded()) {
        onVersionListLoaded();
    } else {
        m_loadTask = m_mcList->getLoadTask(false);
        connect(m_loadTask.get(), &Task::succeeded, this, &OfflineCacheDialog::onVersionListLoaded);
        connect(m_loadTask.get(), &Task::failed, this, &OfflineCacheDialog::onVersionListFailed);
        m_loadTask->start();
    }
}

QStringList OfflineCacheDialog::selectedVersions() const
{
    QStringList out;
    // Preserve version list ordering (newest first)
    for (const auto& ver : m_mcList->versions()) {
        if (ver && m_checkedVersions.contains(ver->version())) {
            out.append(ver->version());
        }
    }
    return out;
}

bool OfflineCacheDialog::includeLoaders() const
{
    return m_loadersCheck->isChecked();
}

bool OfflineCacheDialog::downloadJava() const
{
    return BuildConfig.JAVA_DOWNLOADER_ENABLED && m_javaCheck->isChecked();
}

void OfflineCacheDialog::onVersionListLoaded()
{
    OfflineCacheUtils::invalidateVerificationCache();
    m_loadingBar->hide();
    populateVersions();
}

void OfflineCacheDialog::onVersionListFailed(const QString& reason)
{
    m_loadingBar->hide();
    CustomMessageBox::selectable(this, tr("Error"), tr("Failed to load Minecraft version list:\n%1").arg(reason), QMessageBox::Warning)
        ->show();
}

void OfflineCacheDialog::populateVersions()
{
    QSignalBlocker blocker(m_versionTree);
    m_versionTree->clear();

    const QString search = m_searchEdit->text().trimmed();
    const bool showReleases = m_releasesCheck->isChecked();
    const bool showSnapshots = m_snapshotsCheck->isChecked();
    const bool showBetas = m_betasCheck->isChecked();
    const bool showAlphas = m_alphasCheck->isChecked();

    for (const auto& ver : m_mcList->versions()) {
        if (!ver) {
            continue;
        }
        const QString id = ver->version();
        const QString type = ver->type();

        bool typeAllowed = false;
        if (type == QStringLiteral("release")) {
            typeAllowed = showReleases;
        } else if (type == QStringLiteral("old_beta")) {
            typeAllowed = showBetas;
        } else if (type == QStringLiteral("old_alpha")) {
            typeAllowed = showAlphas;
        } else {
            // Snapshots, experiments, and unknown types share the Snapshots filter
            typeAllowed = showSnapshots;
        }

        if (!typeAllowed) {
            continue;
        }
        if (!search.isEmpty() && !id.contains(search, Qt::CaseInsensitive)) {
            continue;
        }

        const auto cacheStatus = OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), id);
        auto* item = new QTreeWidgetItem(m_versionTree);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(0, m_checkedVersions.contains(id) ? Qt::Checked : Qt::Unchecked);
        item->setData(0, Qt::UserRole, id);
        if (cacheStatus == OfflineCacheUtils::CacheStatus::Cached) {
            item->setText(0, tr("%1 (cached)").arg(id));
        } else if (cacheStatus == OfflineCacheUtils::CacheStatus::CachedNoJava) {
            item->setText(0, tr("%1 (cached, no Java)").arg(id));
        } else {
            item->setText(0, id);
        }
        item->setText(1, ver->time().date().toString(Qt::ISODate));
        item->setText(2, type);
    }
}

void OfflineCacheDialog::onItemChanged(QTreeWidgetItem* item, int column)
{
    if (!item || column != 0) {
        return;
    }
    const QString id = item->data(0, Qt::UserRole).toString();
    if (item->checkState(0) == Qt::Checked) {
        m_checkedVersions.insert(id);
    } else {
        m_checkedVersions.remove(id);
    }
    updateSelectionState();
}

void OfflineCacheDialog::updateSelectionState()
{
    const int count = m_checkedVersions.size();
    m_selectionLabel->setText(tr("%n version(s) selected", "", count));
    m_clearBtn->setEnabled(count > 0);
    m_buttonBox->button(QDialogButtonBox::Ok)->setEnabled(count > 0);
}
