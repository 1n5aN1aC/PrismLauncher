#pragma once
#include <QByteArray>
#include <QString>
#include "FileSystem.h"
#include "minecraft/AssetsUtils.h"
#include "net/NetJob.h"
#include "tasks/Task.h"
class MinecraftInstance;

class AssetUpdateTask : public Task {
    Q_OBJECT
   public:
    AssetUpdateTask(MinecraftInstance* inst);
    virtual ~AssetUpdateTask() = default;

    void setAskRetry(bool askRetry) { m_askRetry = askRetry; }
    void setAllowOfflineIndex(bool allow) { m_allowOfflineIndex = allow; }

    void executeTask() override;

    bool canAbort() const override;
    NetworkFailure networkFailure() const override { return downloadJob ? downloadJob->networkFailure() : NetworkFailure::None; }

   public:
    static QString resourceUrl();

   private:
    Result<> commitStagedIndex();
    void startObjectDownload(const AssetsIndex& index);
    void fallbackToLiveOrFail(const QString& reason);

   private slots:
    void assetIndexFinished();
    void assetIndexFailed(QString reason);
    void assetsFinished();
    void assetsFailed(QString reason);

   public slots:
    bool abort() override;

   private:
    MinecraftInstance* m_inst;
    NetJob::Ptr downloadJob;
    bool m_askRetry = true;
    bool m_allowOfflineIndex = true;

    QString m_assetsId;
    QString m_expectedSha1;
    QString m_indexPath;
    QByteArray* m_stagedIndexPtr = nullptr;
    QByteArray m_pendingIndexBytes;
    bool m_commitPendingIndex = false;
    AssetsIndex m_liveIndex;
    bool m_liveUsable = false;
    bool m_aborting = false;
};
