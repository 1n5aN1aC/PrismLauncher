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
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <memory>

#include "minecraft/MinecraftInstance.h"
#include "tasks/Task.h"

struct OfflineCacheEntryResult {
    QString label;
    bool succeeded = false;
    QString error;
};

class OfflineCacheTask : public Task {
    Q_OBJECT

   public:
    struct ExactTarget {
        QString mcVersion;
        QString loaderUid;      //!< Empty for vanilla Minecraft
        QString loaderVersion;
        bool downloadJava = false;
    };

    OfflineCacheTask(QStringList mcVersions, bool includeLoaders, bool downloadJava);
    explicit OfflineCacheTask(QList<ExactTarget> exactTargets);
    ~OfflineCacheTask() override = default;

    void executeTask() override;
    bool canAbort() const override { return true; }

    bool hasFailures() const;
    QString summaryText() const;
    QString failureDetails() const;

   public slots:
    bool abort() override;

   private:
    struct CacheTarget {
        QString mcVersion;
        QString loaderUid;
        QString loaderName;
        QString loaderVersion;
        QString label;
        bool downloadJava = false;
    };

    void startMetadataLoad();
    void startVersionListsLoad();
    void checkMetadataAndJavaReady();
    void onMetadataLoaded();
    void buildTargets();
    void runNextTarget();
    void finishAll();

    QList<ExactTarget> m_exactTargets;
    bool m_useExactTargets = false;
    QStringList m_mcVersions;
    bool m_includeLoaders = true;
    bool m_downloadJava = true;
    bool m_anyJavaDownloaded = false;

    QList<CacheTarget> m_targets;
    int m_currentIndex = 0;
    QList<OfflineCacheEntryResult> m_results;

    std::unique_ptr<QTemporaryDir> m_stagingDir;
    std::shared_ptr<MinecraftInstance> m_currentInstance;
    Task::Ptr m_currentSubTask;
    QSet<QString> m_vanillaAssetsOk;
    bool m_metaLoaded = false;
    bool m_javaLoaded = false;
    bool m_aborted = false;
};
