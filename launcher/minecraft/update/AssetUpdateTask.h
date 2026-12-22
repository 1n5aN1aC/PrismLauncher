#pragma once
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

   private slots:
    void assetIndexFinished();
    void assetIndexFailed(QString reason);
    void assetsFailed(QString reason);

   public slots:
    bool abort() override;

   private:
    MinecraftInstance* m_inst;
    NetJob::Ptr downloadJob;
    bool m_askRetry = true;
    bool m_allowOfflineIndex = true;
};
