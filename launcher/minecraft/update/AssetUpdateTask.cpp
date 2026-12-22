#include "AssetUpdateTask.h"

#include "BuildConfig.h"
#include "FileSystem.h"
#include "launch/LaunchStep.h"
#include "minecraft/AssetsUtils.h"
#include "minecraft/MinecraftInstance.h"
#include "minecraft/PackProfile.h"
#include "net/ChecksumValidator.h"

#include "Application.h"

#include "net/ApiRequest.h"
#include <QCryptographicHash>
#include <QFile>

AssetUpdateTask::AssetUpdateTask(MinecraftInstance* inst)
{
    m_inst = inst;
}

void AssetUpdateTask::executeTask()
{
    if (m_state == State::AbortedByUser) {
        return;
    }

    downloadJob.reset();
    m_stagedIndexPtr = nullptr;
    m_pendingIndexBytes.clear();
    m_commitPendingIndex = false;
    m_liveIndex = {};
    m_liveUsable = false;
    m_aborting = false;

    setStatus(tr("Updating assets index..."));
    if (m_aborting || m_state == State::AbortedByUser) {
        return;
    }
    auto components = m_inst->getPackProfile();
    auto profile = components->getProfile();
    auto assets = profile->getMinecraftAssets();
    m_assetsId = assets->id;
    m_expectedSha1 = assets->sha1;
    const QUrl indexUrl = assets->url;
    const QString localPath = m_assetsId + ".json";

    auto metacache = APPLICATION->metacache();
    m_indexPath = FS::PathCombine(metacache->getBasePath("asset_indexes"), localPath);

    QByteArray liveBytes;
    bool liveReadOk = false;
    QFile liveFile(m_indexPath);
    if (liveFile.open(QIODevice::ReadOnly)) {
        liveBytes = liveFile.readAll();
        liveReadOk = liveFile.error() == QFileDevice::NoError;
        liveFile.close();
    }
    if (liveReadOk) {
        m_liveUsable = AssetsUtils::parseAssetsIndexJson(m_assetsId, liveBytes, m_liveIndex, m_indexPath);
    }

    if (liveReadOk && !m_expectedSha1.isEmpty()) {
        const QString actualSha1 = QString::fromLatin1(QCryptographicHash::hash(liveBytes, QCryptographicHash::Sha1).toHex());
        if (actualSha1.compare(m_expectedSha1, Qt::CaseInsensitive) == 0) {
            if (m_liveUsable) {
                qDebug() << "Asset index" << m_assetsId << "already matches expected SHA1; skipping download.";
                startObjectDownload(m_liveIndex);
            } else {
                emitFailed(tr("Failed to read the assets index (%1).").arg(m_assetsId));
            }
            return;
        }
    }

    auto job = makeShared<NetJob>(tr("Asset index for %1").arg(m_inst->name()), APPLICATION->network());
    job->setAskRetry(m_askRetry && !(m_allowOfflineIndex && m_liveUsable));

    qDebug() << "Asset index SHA1:" << m_expectedSha1.toLatin1();
    auto [dl, response] = Net::ApiRequest::makeByteArray(indexUrl);
    m_stagedIndexPtr = response;
    dl->addValidator(new Net::ChecksumValidator(QCryptographicHash::Sha1, m_expectedSha1));
    job->addNetAction(dl);

    downloadJob.reset(job);

    connect(downloadJob.get(), &NetJob::succeeded, this, &AssetUpdateTask::assetIndexFinished);
    connect(downloadJob.get(), &NetJob::failed, this, &AssetUpdateTask::assetIndexFailed);
    connect(downloadJob.get(), &NetJob::aborted, this, &AssetUpdateTask::emitAborted);
    connect(downloadJob.get(), &NetJob::progress, this, &AssetUpdateTask::progress);
    connect(downloadJob.get(), &NetJob::stepProgress, this, &AssetUpdateTask::propagateStepProgress);

    qDebug() << "Starting asset index download for" << m_inst->name();
    downloadJob->start();
}

bool AssetUpdateTask::canAbort() const
{
    return true;
}

Result<> AssetUpdateTask::commitStagedIndex()
{
    auto res = FS::write(m_indexPath, m_pendingIndexBytes);
    if (!res) {
        return res;
    }
    m_pendingIndexBytes.clear();
    m_commitPendingIndex = false;

    auto metacache = APPLICATION->metacache();
    if (auto entry = metacache->getEntry("asset_indexes", m_assetsId + ".json")) {
        entry->setETag({});
        entry->setRemoteChangedTimestamp({});
        metacache->evictEntry(entry);
    }
    return {};
}

void AssetUpdateTask::startObjectDownload(const AssetsIndex& index)
{
    auto job = index.getDownloadJob();
    if (job) {
        QString resourceURL = resourceUrl();
        QString source = tr("Mojang");
        if (resourceURL != BuildConfig.DEFAULT_RESOURCE_BASE) {
            source = QUrl(resourceURL).host();
        }
        setStatus(tr("Getting the asset files from %1...").arg(source));
        if (m_aborting || m_state == State::AbortedByUser) {
            return;
        }
        job->setAskRetry(m_askRetry);
        downloadJob = job;
        connect(downloadJob.get(), &NetJob::succeeded, this, &AssetUpdateTask::assetsFinished);
        connect(downloadJob.get(), &NetJob::failed, this, &AssetUpdateTask::assetsFailed);
        connect(downloadJob.get(), &NetJob::aborted, this, &AssetUpdateTask::emitAborted);
        connect(downloadJob.get(), &NetJob::progress, this, &AssetUpdateTask::progress);
        connect(downloadJob.get(), &NetJob::stepProgress, this, &AssetUpdateTask::propagateStepProgress);
        downloadJob->start();
        return;
    }
    assetsFinished();
}

void AssetUpdateTask::fallbackToLiveOrFail(const QString& reason)
{
    if (m_allowOfflineIndex && m_liveUsable) {
        if (!m_expectedSha1.isEmpty()) {
            qWarning() << "Asset index" << m_assetsId << "download failed or invalid (expected SHA1" << m_expectedSha1
                       << "); using existing cached index.";
        } else {
            qWarning() << "Asset index" << m_assetsId << "download failed or invalid; using existing cached index.";
        }
        downloadJob.reset();
        startObjectDownload(m_liveIndex);
        return;
    }
    emitFailed(reason);
}

void AssetUpdateTask::assetIndexFinished()
{
    if (m_aborting) {
        if (isRunning()) {
            emitAborted();
        }
        return;
    }
    qDebug() << "Finished asset index download for" << m_inst->name();

    if (m_stagedIndexPtr) {
        m_pendingIndexBytes = *m_stagedIndexPtr;
        m_stagedIndexPtr = nullptr;
    }
    downloadJob.reset();

    AssetsIndex index;
    if (!AssetsUtils::parseAssetsIndexJson(m_assetsId, m_pendingIndexBytes, index, m_assetsId + ".json")) {
        m_pendingIndexBytes.clear();
        m_commitPendingIndex = false;
        fallbackToLiveOrFail(tr("Failed to read the assets index (%1).").arg(m_assetsId));
        return;
    }

    m_commitPendingIndex = true;
    if (!m_liveUsable) {
        if (auto res = commitStagedIndex(); !res) {
            emitFailed(tr("Failed to save the assets index (%1):\n%2").arg(m_assetsId, res.error()));
            return;
        }
    }

    startObjectDownload(index);
}

void AssetUpdateTask::assetIndexFailed(QString reason)
{
    if (m_aborting) {
        if (isRunning()) {
            emitAborted();
        }
        return;
    }
    qDebug() << m_inst->name() << ": Failed asset index download";
    m_stagedIndexPtr = nullptr;
    m_pendingIndexBytes.clear();
    m_commitPendingIndex = false;
    fallbackToLiveOrFail(tr("Failed to download the assets index:\n%1").arg(reason));
}

void AssetUpdateTask::assetsFinished()
{
    if (m_aborting) {
        if (isRunning()) {
            emitAborted();
        }
        return;
    }
    downloadJob.reset();
    if (m_commitPendingIndex) {
        if (auto res = commitStagedIndex(); !res) {
            emitFailed(tr("Failed to save the assets index (%1):\n%2").arg(m_assetsId, res.error()));
            return;
        }
    }
    emitSucceeded();
}

void AssetUpdateTask::assetsFailed(QString reason)
{
    if (m_aborting) {
        if (isRunning()) {
            emitAborted();
        }
        return;
    }
    m_pendingIndexBytes.clear();
    m_commitPendingIndex = false;
    const QStringList failed = downloadJob ? downloadJob->getFailedFiles() : QStringList{};
    const QString formattedReason = NetJob::formatFailureReason(reason);
    if (failed.isEmpty()) {
        emitFailed(tr("Failed to download game assets:\n%1").arg(formattedReason));
        return;
    }
    emitFailed(tr("Failed to download %n game asset(s):\n%1\n\nReason:\n%2", nullptr, static_cast<int>(failed.size()))
                   .arg(NetJob::formatCappedFailedFiles(failed), formattedReason));
}

bool AssetUpdateTask::abort()
{
    m_aborting = true;
    m_stagedIndexPtr = nullptr;
    m_pendingIndexBytes.clear();
    m_commitPendingIndex = false;
    if (downloadJob && downloadJob->isRunning()) {
        return downloadJob->abort();
    } else if (isRunning()) {
        emitAborted();
    } else {
        qWarning() << "Prematurely aborted AssetUpdateTask";
    }
    return true;
}

QString AssetUpdateTask::resourceUrl()
{
    if (const QString urlOverride = APPLICATION->settings()->get("ResourceURLOverride").toString(); !urlOverride.isEmpty()) {
        return urlOverride;
    }

    return BuildConfig.DEFAULT_RESOURCE_BASE;
}
