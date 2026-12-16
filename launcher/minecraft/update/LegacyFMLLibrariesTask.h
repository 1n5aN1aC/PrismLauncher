#pragma once
#include "minecraft/VersionFilterData.h"
#include "net/NetJob.h"
#include "tasks/Task.h"

class MinecraftInstance;

class LegacyFMLLibrariesTask : public Task {
    Q_OBJECT
   public:
    LegacyFMLLibrariesTask(MinecraftInstance* inst, bool offlineOnly = false);
    virtual ~LegacyFMLLibrariesTask() = default;

    void setAskRetry(bool askRetry) { m_askRetry = askRetry; }

    void executeTask() override;

    bool canAbort() const override;
    NetworkFailure networkFailure() const override { return downloadJob ? downloadJob->networkFailure() : NetworkFailure::None; }

   private slots:
    void fmllibsFinished();
    void fmllibsFailed(QString reason);

   public slots:
    bool abort() override;

   private:
    static QString baseUrl();

   private:
    MinecraftInstance* m_inst;
    NetJob::Ptr downloadJob;
    QList<FMLlib> fmlLibsToProcess;
    bool m_offlineOnly = false;
    bool m_askRetry = true;
};
