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
    setStatus(tr("Updating assets index..."));
    auto components = m_inst->getPackProfile();
    auto profile = components->getProfile();
    auto assets = profile->getMinecraftAssets();
    QUrl indexUrl = assets->url;
    QString localPath = assets->id + ".json";
    auto job = makeShared<NetJob>(tr("Asset index for %1").arg(m_inst->name()), APPLICATION->network());
    job->setAskRetry(m_askRetry);

    auto metacache = APPLICATION->metacache();
    auto entry = metacache->resolveEntry("asset_indexes", localPath);
    entry->setStale(true);
    auto hexSha1 = assets->sha1.toLatin1();
    qDebug() << "Asset index SHA1:" << hexSha1;
    auto dl = Net::ApiRequest::makeCached(
        indexUrl, entry, m_allowOfflineIndex ? Net::Request::Option::AcceptLocalFiles : Net::Request::Option::NoOptions);
    dl->addValidator(new Net::ChecksumValidator(QCryptographicHash::Sha1, assets->sha1));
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

void AssetUpdateTask::assetIndexFinished()
{
    AssetsIndex index;
    qDebug() << "Finished asset index download for" << m_inst->name();

    auto components = m_inst->getPackProfile();
    auto profile = components->getProfile();
    auto assets = profile->getMinecraftAssets();

    QString asset_fname = "assets/indexes/" + assets->id + ".json";
    if (m_allowOfflineIndex && !assets->sha1.isEmpty()) {
        QFile indexFile(asset_fname);
        if (indexFile.open(QIODevice::ReadOnly)) {
            const QString actualSha1 = QString::fromLatin1(QCryptographicHash::hash(indexFile.readAll(), QCryptographicHash::Sha1).toHex());
            if (actualSha1.compare(assets->sha1, Qt::CaseInsensitive) != 0) {
                qWarning() << "Asset index" << assets->id << "SHA-1 mismatch (expected" << assets->sha1 << "got" << actualSha1
                           << "); using cached file.";
            }
        }
    }
    // FIXME: this looks like a job for a generic validator based on json schema?
    if (!AssetsUtils::loadAssetsIndexJson(assets->id, asset_fname, index)) {
        auto metacache = APPLICATION->metacache();
        auto entry = metacache->resolveEntry("asset_indexes", assets->id + ".json");
        FS::deletePath(entry->getFullPath());
        entry->setETag({});
        entry->setRemoteChangedTimestamp({});
        metacache->evictEntry(entry);
        emitFailed(
            tr("Failed to read the assets index (%1). The cached index may be corrupted and has been cleared; please try launching again.")
                .arg(assets->id));
        return;
    }

    auto job = index.getDownloadJob();
    if (job) {
        QString resourceURL = resourceUrl();
        QString source = tr("Mojang");
        if (resourceURL != BuildConfig.DEFAULT_RESOURCE_BASE) {
            source = QUrl(resourceURL).host();
        }
        setStatus(tr("Getting the asset files from %1...").arg(source));
        job->setAskRetry(m_askRetry);
        downloadJob = job;
        connect(downloadJob.get(), &NetJob::succeeded, this, &AssetUpdateTask::emitSucceeded);
        connect(downloadJob.get(), &NetJob::failed, this, &AssetUpdateTask::assetsFailed);
        connect(downloadJob.get(), &NetJob::aborted, this, &AssetUpdateTask::emitAborted);
        connect(downloadJob.get(), &NetJob::progress, this, &AssetUpdateTask::progress);
        connect(downloadJob.get(), &NetJob::stepProgress, this, &AssetUpdateTask::propagateStepProgress);
        downloadJob->start();
        return;
    }
    emitSucceeded();
}

void AssetUpdateTask::assetIndexFailed(QString reason)
{
    qDebug() << m_inst->name() << ": Failed asset index download";
    emitFailed(tr("Failed to download the assets index:\n%1").arg(reason));
}

void AssetUpdateTask::assetsFailed(QString reason)
{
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
    if (downloadJob) {
        return downloadJob->abort();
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
