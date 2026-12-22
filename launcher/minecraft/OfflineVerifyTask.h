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
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <atomic>
#include <functional>
#include <memory>

#include "minecraft/OfflineCacheUtils.h"
#include "tasks/Task.h"

class MinecraftInstance;

namespace OfflineVerify {

enum class CheckCategory {
    Metadata,
    Library,
    Native,
    JavaAgent,
    JarMod,
    LegacyFml,
    Asset,
    AssetCopy,
    Java,
    ForgeProcessors,
};

enum class IssueSeverity {
    Ok,
    Info,
    Warning,
    Error,
};

enum class IssueKind {
    Ok,
    Missing,
    ZeroByte,
    SizeMismatch,
    Sha1Mismatch,
    InvalidZip,
    InvalidJson,
    StaleMarker,
    MissingMeta,
    DamagedJava,
    UnverifiedJava,
    MissingJava,
    RunningInstance,
    ManualOnly,
    ProcessorUnverified,
    ProcessorFailed,
    Conflict,
};

enum class RepairKind {
    None,
    ReconstructAssetCopy,
    RestoreAssetObject,
    CopyFmlFromCache,
    RedownloadOnline,
    ReinstallJavaOnline,
    RunForgeProcessors,
    Manual,
};

struct ExpectedFile {
    QString targetId;
    QString targetLabel;
    CheckCategory category = CheckCategory::Library;
    QString path;
    QString altPath;       //!< Optional virtual/resources copy (for Asset) or metacache source (for LegacyFml)
    QString expectedSha1;  //!< Optional lowercase hex SHA-1
    qint64 expectedSize = -1;
    bool allowDirectory = false;
    bool checkZip = false;
    bool isLocal = false;
    bool isAlwaysStale = false;
    bool launchBlockerIfBad = true;
};

struct JavaCheckSpec {
    QString targetId;
    QString targetLabel;
    QString javaExe;
    QString wantedJavaName;
    QList<int> compatibleMajors;
    bool isOverride = false;
    bool isMissing = false;
    QString reason;
};

struct OfflineVerifyFinding {
    QString targetId;
    QString targetLabel;
    CheckCategory category = CheckCategory::Library;
    IssueSeverity severity = IssueSeverity::Error;
    IssueKind kind = IssueKind::Missing;
    RepairKind repair = RepairKind::None;
    QString path;
    QString altPath;
    QString expectedSha1;
    qint64 expectedSize = -1;
    QString message;
    bool launchBlocker = false;
};

struct OfflineVerifyReport {
    QList<OfflineVerifyFinding> findings;
    int targetsChecked = 0;
    int filesChecked = 0;
    int uniqueFilesChecked = 0;
    bool aborted = false;

    int errorCount() const;
    int warningCount() const;
    int launchBlockerCount() const;
    int offlineRepairableCount() const;
    int onlineRepairableCount() const;
    QString summaryText() const;
    QString toPlainText() const;
};

QString categoryDisplayName(CheckCategory category);
QString severityDisplayName(IssueSeverity severity);
QString issueKindDisplayName(IssueKind kind);
QString repairKindDisplayName(RepairKind repair);

//! Returns true if hash is a 40-character hexadecimal SHA-1 digest.
bool isValidSha1Hex(const QString& hash);

//! Computes chunked SHA-1 hex digest of a file; returns empty on read error or cancellation.
QString sha1OfFile(const QString& path, const std::shared_ptr<std::atomic_bool>& cancelled = nullptr);

//! Validates basic ZIP structure by locating and checking the End-of-Central-Directory record.
bool verifyZipEocd(const QString& path, QString* errorOut = nullptr);

//! Pure filesystem verification of immutable ExpectedFile descriptors, deduplicated by path.
//! Safe to call on a worker thread (no global Application/HttpMetaCache/PackProfile access).
QList<OfflineVerifyFinding> verifyExpectedFiles(const QList<ExpectedFile>& files,
                                                bool deepSha1,
                                                const std::shared_ptr<std::atomic_bool>& cancelled = nullptr,
                                                int* uniqueFilesCheckedOut = nullptr,
                                                const std::function<void(int done, int total)>& progressCb = nullptr);

//! Safely copies source to dest via a staging file in dest's directory, optionally verifying expected size/SHA-1.
bool atomicCopyVerified(const QString& sourcePath,
                        const QString& destPath,
                        qint64 expectedSize = -1,
                        const QString& expectedSha1 = {},
                        QString* errorOut = nullptr);

//! Moves a confirmed-corrupt file aside to "<path>.corrupt" (or numbered variant). Returns backup path on success.
bool quarantineFile(const QString& path, QString* backupPathOut, QString* errorOut = nullptr);

//! Restores a quarantined file back to its original path only if the original path is missing or fails validation.
//! If the original path already holds a valid file (e.g., downloaded before a later step failed), deletes the backup instead.
bool restoreQuarantinedFile(const QString& backupPath,
                            const QString& originalPath,
                            QString* errorOut = nullptr,
                            qint64 expectedSize = -1,
                            const QString& expectedSha1 = {},
                            bool checkZip = false);

//! Checks whether targetPath stays strictly inside rootDir (prevents path traversal from malformed asset indexes).
bool isPathContainedIn(const QString& rootDir, const QString& targetPath);

}  // namespace OfflineVerify

class OfflineVerifyTask : public Task {
    Q_OBJECT

   public:
    struct Options {
        bool deep = false;              //!< Compute SHA-1 for libraries/asset copies and run Java executability checks
        bool checkJavaRuntime = false;  //!< Run Java::checkRuntime / VM check even in Quick mode
    };

    OfflineVerifyTask(QList<MinecraftInstance*> instances,
                      QList<OfflineCacheUtils::CachedMarker> markers,
                      Options options);
    ~OfflineVerifyTask() override = default;

    void executeTask() override;
    bool canAbort() const override { return true; }

    const OfflineVerify::OfflineVerifyReport& report() const { return m_report; }

   public slots:
    bool abort() override;

   private:
    void ensureJavaListThenSnapshot();
    void snapshotNextInstance();
    void snapshotInstanceProfile(QPointer<MinecraftInstance> inst);
    void snapshotArchiveMarkers();
    void startWorkerPhase();
    void startJavaCheckPhase();
    void checkNextJava();
    void finishVerification();

    QList<QPointer<MinecraftInstance>> m_instances;
    QList<OfflineCacheUtils::CachedMarker> m_markers;
    Options m_options;

    int m_instanceIndex = 0;
    QList<OfflineVerify::ExpectedFile> m_expectedFiles;
    QList<OfflineVerify::JavaCheckSpec> m_javaSpecs;
    OfflineVerify::OfflineVerifyReport m_report;

    int m_javaIndex = 0;
    uint64_t m_runId = 0;
    std::shared_ptr<std::atomic_bool> m_cancelled;
    Task::Ptr m_currentSubTask;
};
