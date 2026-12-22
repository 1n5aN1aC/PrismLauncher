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

#include "OfflineCacheTask.h"

#include <algorithm>

#include "Application.h"
#include "FileSystem.h"
#include "java/JavaInstallList.h"
#include "meta/Index.h"
#include "meta/VersionList.h"
#include "minecraft/LoaderVersionResolver.h"
#include "minecraft/MinecraftLoadAndCheck.h"
#include "minecraft/OfflineCacheUtils.h"
#include "minecraft/PackProfile.h"
#include "minecraft/update/AssetUpdateTask.h"
#include "minecraft/update/EnsureJavaRuntimeTask.h"
#include "minecraft/update/FoldersTask.h"
#include "minecraft/update/ForgeProcessorsTask.h"
#include "minecraft/update/LegacyFMLLibrariesTask.h"
#include "minecraft/update/LibrariesTask.h"
#include "net/HttpMetaCache.h"
#include "settings/INISettingsObject.h"
#include "tasks/ConcurrentTask.h"
#include "tasks/SequentialTask.h"

OfflineCacheTask::OfflineCacheTask(QStringList mcVersions, bool includeLoaders, bool downloadJava)
    : m_mcVersions(std::move(mcVersions)), m_includeLoaders(includeLoaders), m_downloadJava(downloadJava)
{}

OfflineCacheTask::OfflineCacheTask(QList<ExactTarget> exactTargets)
    : m_exactTargets(std::move(exactTargets)), m_useExactTargets(true), m_includeLoaders(false), m_downloadJava(false)
{}

void OfflineCacheTask::executeTask()
{
    if (!m_useExactTargets && m_mcVersions.isEmpty()) {
        emitFailed(tr("No Minecraft versions selected."));
        return;
    }
    if (m_useExactTargets && m_exactTargets.isEmpty()) {
        emitFailed(tr("No exact targets specified."));
        return;
    }

    m_stagingDir = std::make_unique<QTemporaryDir>();
    if (!m_stagingDir->isValid()) {
        emitFailed(tr("Failed to create temporary staging directory."));
        return;
    }

    startMetadataLoad();
}

bool OfflineCacheTask::abort()
{
    m_aborted = true;
    if (m_currentSubTask) {
        m_currentSubTask->abort();
    }
    return isRunning() ? Task::abort() : true;
}

void OfflineCacheTask::startMetadataLoad()
{
    setStatus(tr("Loading metadata indexes..."));

    m_metaLoaded = false;
    m_javaLoaded = true;
    if (auto javalist = APPLICATION->javalist(); javalist && !javalist->isLoaded()) {
        if (auto javaTask = javalist->getLoadTask()) {
            m_javaLoaded = false;
            connect(javaTask.get(), &Task::finished, this, [this] {
                m_javaLoaded = true;
                if (m_aborted) {
                    return;
                }
                checkMetadataAndJavaReady();
            });
        }
    }

    auto index = APPLICATION->metadataIndex();
    if (auto indexTask = index->loadTask(Net::Mode::Online)) {
        m_currentSubTask = indexTask;
        auto* indexTaskPtr = indexTask.get();
        connect(indexTaskPtr, &Task::finished, this, [this, indexTaskPtr] {
            if (m_aborted) {
                emitAborted();
                return;
            }
            if (!indexTaskPtr->wasSuccessful()) {
                m_results.append(OfflineCacheEntryResult{
                    tr("Metadata index"),
                    false,
                    indexTaskPtr->failReason(),
                });
            }
            startVersionListsLoad();
        });
        connect(indexTaskPtr, &Task::progress, this, &Task::setProgress);
        connect(indexTaskPtr, &Task::status, this, &Task::setStatus);
        if (!indexTask->isRunning()) {
            indexTask->start();
        }
        return;
    }

    startVersionListsLoad();
}

void OfflineCacheTask::startVersionListsLoad()
{
    auto index = APPLICATION->metadataIndex();
    auto listBatch = makeShared<ConcurrentTask>(tr("Load version lists"), 4);
    QStringList uids = {
        QStringLiteral("net.minecraft"),
        QStringLiteral("org.lwjgl"),
        QStringLiteral("org.lwjgl3"),
        QStringLiteral("net.minecraft.java"),
        QStringLiteral("net.fabricmc.intermediary"),
        QStringLiteral("org.quiltmc.hashed"),
    };
    if (m_includeLoaders || m_useExactTargets) {
        for (const auto& loader : LoaderVersionResolver::installableLoaders()) {
            uids.append(*loader.componentId());
        }
    }

    int added = 0;
    for (const QString& uid : uids) {
        if (!index->hasUid(uid)) {
            continue;
        }
        auto vlist = index->get(uid);
        listBatch->addTask(vlist->getLoadTask(false));
        ++added;
    }

    if (added == 0) {
        m_metaLoaded = true;
        checkMetadataAndJavaReady();
        return;
    }

    m_currentSubTask = listBatch;
    auto* batchPtr = listBatch.get();
    connect(batchPtr, &Task::finished, this, [this, batchPtr] {
        m_metaLoaded = true;
        if (m_aborted) {
            emitAborted();
            return;
        }
        if (!batchPtr->wasSuccessful()) {
            m_results.append(OfflineCacheEntryResult{
                tr("Version metadata"),
                false,
                batchPtr->failReason(),
            });
        }
        checkMetadataAndJavaReady();
    });
    connect(batchPtr, &Task::progress, this, &Task::setProgress);
    connect(batchPtr, &Task::status, this, &Task::setStatus);
    listBatch->start();
}

void OfflineCacheTask::checkMetadataAndJavaReady()
{
    if (m_metaLoaded && m_javaLoaded) {
        onMetadataLoaded();
    }
}

void OfflineCacheTask::onMetadataLoaded()
{
    buildTargets();
    runNextTarget();
}

void OfflineCacheTask::buildTargets()
{
    m_targets.clear();

    if (m_useExactTargets) {
        for (const auto& exact : m_exactTargets) {
            const bool isVanilla = exact.loaderUid.isEmpty() || exact.loaderUid == QLatin1String("net.minecraft");
            const QString mcVer = isVanilla ? (exact.mcVersion.isEmpty() ? exact.loaderVersion : exact.mcVersion) : exact.mcVersion;
            const QString label = isVanilla ? tr("Minecraft %1 (Vanilla)").arg(mcVer)
                                            : tr("Minecraft %1 + %2 %3").arg(mcVer, exact.loaderUid, exact.loaderVersion);
            m_targets.append(CacheTarget{
                .mcVersion = mcVer,
                .loaderUid = isVanilla ? QString() : exact.loaderUid,
                .loaderName = isVanilla ? QString() : exact.loaderUid,
                .loaderVersion = isVanilla ? QString() : exact.loaderVersion,
                .label = label,
                .downloadJava = exact.downloadJava,
            });
        }
        return;
    }

    auto index = APPLICATION->metadataIndex();

    for (const QString& mcVer : m_mcVersions) {
        m_targets.append(CacheTarget{
            .mcVersion = mcVer,
            .label = tr("Minecraft %1 (Vanilla)").arg(mcVer),
            .downloadJava = m_downloadJava,
        });

        if (m_includeLoaders) {
            const auto loaders = LoaderVersionResolver::resolveAllForVersion(index, mcVer);
            for (const auto& resolved : loaders) {
                m_targets.append(CacheTarget{
                    .mcVersion = mcVer,
                    .loaderUid = resolved.uid,
                    .loaderName = resolved.loader.displayName(),
                    .loaderVersion = resolved.version,
                    .label = tr("Minecraft %1 + %2 %3").arg(mcVer, resolved.loader.displayName(), resolved.version),
                    .downloadJava = m_downloadJava,
                });
            }
        }
    }
}

void OfflineCacheTask::runNextTarget()
{
    if (m_aborted) {
        emitAborted();
        return;
    }
    if (m_currentIndex >= m_targets.size()) {
        finishAll();
        return;
    }

    const auto target = m_targets.at(m_currentIndex);
    setProgress(m_currentIndex * 100, m_targets.size() * 100);
    const QString secondLine =
        target.loaderUid.isEmpty() ? tr("Vanilla") : QStringLiteral("%1 %2").arg(target.loaderName, target.loaderVersion);
    setStatus(tr("Caching Minecraft %1 (%2/%3)...\n%4")
                  .arg(target.mcVersion)
                  .arg(m_currentIndex + 1)
                  .arg(m_targets.size())
                  .arg(secondLine));

    const QString instDir = FS::PathCombine(m_stagingDir->path(), QStringLiteral("inst_%1").arg(m_currentIndex));
    FS::ensureFolderPathExists(instDir);

    auto settings = std::make_unique<INISettingsObject>(FS::PathCombine(instDir, QStringLiteral("instance.cfg")));
    m_currentInstance = std::make_shared<MinecraftInstance>(APPLICATION->settings(), std::move(settings), instDir);
    m_currentInstance->setName(target.label);
    m_currentInstance->updateRuntimeContext();

    auto components = m_currentInstance->getPackProfile();
    components->buildingFromScratch();
    components->setComponentVersion(QStringLiteral("net.minecraft"), target.mcVersion, true);
    if (!target.loaderUid.isEmpty() && !target.loaderVersion.isEmpty()) {
        components->setComponentVersion(target.loaderUid, target.loaderVersion, true);
    }
    components->saveNow();

    auto seq = makeShared<SequentialTask>(target.label);
    seq->addTask(makeShared<MinecraftLoadAndCheck>(m_currentInstance.get(), Net::Mode::Online));
    seq->addTask(makeShared<FoldersTask>(m_currentInstance.get()));

    auto libsTask = makeShared<LibrariesTask>(m_currentInstance.get());
    libsTask->setAskRetry(false);
    seq->addTask(libsTask);

    auto fmlTask = makeShared<LegacyFMLLibrariesTask>(m_currentInstance.get());
    fmlTask->setAskRetry(false);
    seq->addTask(fmlTask);

    // Skipped for loader targets when the Vanilla target already downloaded assets for this MC version
    if (!m_vanillaAssetsOk.contains(target.mcVersion)) {
        auto assetTask = makeShared<AssetUpdateTask>(m_currentInstance.get());
        assetTask->setAskRetry(false);
        assetTask->setAllowOfflineIndex(false);
        const QString mcVer = target.mcVersion;
        connect(assetTask.get(), &Task::succeeded, this, [this, mcVer] { m_vanillaAssetsOk.insert(mcVer); });
        seq->addTask(assetTask);
    }

    auto resolvedJavaPath = std::make_shared<QString>();
    if (target.downloadJava) {
        auto javaTask = makeShared<EnsureJavaRuntimeTask>(m_currentInstance.get(), resolvedJavaPath);
        auto* javaTaskPtr = javaTask.get();
        connect(javaTaskPtr, &Task::succeeded, this, [this, javaTaskPtr] {
            if (javaTaskPtr->downloadedRuntime()) {
                m_anyJavaDownloaded = true;
            }
        });
        seq->addTask(javaTask);
    }

    // Run Forge/NeoForge processors if this target uses ForgeWrapper (Java resolved after MinecraftLoadAndCheck)
    if (!target.loaderUid.isEmpty()) {
        seq->addTask(makeShared<ForgeProcessorsTask>(m_currentInstance.get(), resolvedJavaPath));
    }

    m_currentSubTask = seq;
    auto* seqPtr = seq.get();
    // Keep m_currentInstance alive until seq and all of its children are destroyed
    connect(seqPtr, &QObject::destroyed, this, [inst = m_currentInstance] {});
    connect(seqPtr, &Task::finished, this, [this, seqPtr, target] {
        OfflineCacheEntryResult res;
        res.label = target.label;
        res.succeeded = seqPtr->wasSuccessful();
        if (res.succeeded) {
            if (target.loaderUid.isEmpty()) {
                OfflineCacheUtils::markVersionCached(QStringLiteral("net.minecraft"), target.mcVersion, {}, target.downloadJava);
            } else {
                OfflineCacheUtils::markVersionCached(target.loaderUid, target.loaderVersion, target.mcVersion, target.downloadJava);
            }
        } else {
            res.error = seqPtr->failReason();
        }
        m_results.append(res);

        m_currentSubTask.reset();
        m_currentInstance.reset();

        if (m_aborted) {
            emitAborted();
            return;
        }
        ++m_currentIndex;
        runNextTarget();
    });
    connect(seqPtr, &Task::status, this, &OfflineCacheTask::setDetails);
    connect(seqPtr, &Task::details, this, [this](const QString& det) {
        if (!det.isEmpty()) {
            setDetails(det);
        }
    });
    connect(seqPtr, &Task::progress, this, [this](qint64 current, qint64 total) {
        if (total > 0) {
            const qint64 subPct = std::clamp<qint64>((current * 100) / total, 0, 100);
            setProgress(m_currentIndex * 100 + subPct, m_targets.size() * 100);
        }
    });
    connect(seqPtr, &Task::stepProgress, this, &OfflineCacheTask::propagateStepProgress);

    seqPtr->start();
}

void OfflineCacheTask::finishAll()
{
    APPLICATION->metacache()->SaveNow();
    if (m_anyJavaDownloaded) {
        if (auto javalist = APPLICATION->javalist()) {
            javalist->getLoadTask(true);
        }
    }
    setProgress(m_targets.size() * 100, m_targets.size() * 100);

    const bool anySuccess = std::ranges::any_of(m_results, [](const auto& r) { return r.succeeded; });
    if (anySuccess) {
        emitSucceeded();
    } else {
        emitFailed(summaryText());
    }
}

bool OfflineCacheTask::hasFailures() const
{
    return std::ranges::any_of(m_results, [](const auto& r) { return !r.succeeded; });
}

QString OfflineCacheTask::summaryText() const
{
    if (m_results.isEmpty() && !failReason().isEmpty()) {
        return failReason();
    }

    int okCount = 0;
    for (const auto& r : m_results) {
        if (r.succeeded) {
            ++okCount;
        }
    }

    QString out = tr("Cached %1 of %2 target(s).").arg(okCount).arg(m_results.size());
    if (okCount < m_results.size()) {
        out += QStringLiteral("\n") + tr("Click \"Show Details...\" to view failure logs.");
    }
    return out;
}

QString OfflineCacheTask::failureDetails() const
{
    QStringList failedLines;
    for (const auto& r : m_results) {
        if (!r.succeeded) {
            failedLines.append(QStringLiteral("• %1: %2").arg(r.label, r.error));
        }
    }
    return failedLines.join('\n');
}
