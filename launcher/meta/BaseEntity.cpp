/* Copyright 2015-2021 MultiMC Contributors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "BaseEntity.h"
#include <expected>
#include <optional>
#include <utility>

#include "FileSystem.h"
#include "Json.h"
#include "Result.h"
#include "modplatform/helpers/HashUtils.h"
#include "net/ApiRequest.h"
#include "net/ChecksumValidator.h"
#include "net/HttpMetaCache.h"
#include "net/Mode.h"
#include "net/NetJob.h"

#include "Application.h"
#include "BuildConfig.h"
#include "settings/SettingsObject.h"
#include "tasks/Task.h"

namespace {
class ParsingValidator : public Net::Validator {
   public: /* con/des */
    explicit ParsingValidator(Meta::BaseEntity* entity, std::shared_ptr<bool> entityAlive)
        : m_entity(entity), m_entityAlive(std::move(entityAlive)) {};
    ~ParsingValidator() override = default;

   public: /* methods */
    void init() override { m_data.clear(); }
    void write(const QByteArray& data) override { this->m_data.append(data); }
    void abort() override { m_data.clear(); }
    Result<> validate() override
    {
        if (!m_entityAlive || !*m_entityAlive) {
            return std::unexpected(QObject::tr("Metadata entity was destroyed before validation completed."));
        }
        auto fname = m_entity->localFilename();
        return Json::requireObject(m_data, fname).and_then([this](const auto& v) { return m_entity->parse(v); });
    }

   private: /* data */
    QByteArray m_data;
    Meta::BaseEntity* m_entity;
    std::shared_ptr<bool> m_entityAlive;
};
}  // namespace
namespace Meta {

BaseEntity::~BaseEntity()
{
    *m_alive = false;
    for (const auto& conn : m_downloadConnections) {
        QObject::disconnect(conn);
    }
    m_downloadConnections.clear();
    if (m_download) {
        auto job = m_download;
        m_download.reset();
        m_downloadSha256.clear();
        m_downloadForced = false;
        m_downloadSubscribers = 0;
        if (job->isRunning()) {
            job->abort();
        }
    }
}

QUrl BaseEntity::url() const
{
    auto* s = APPLICATION->settings();
    QString metaOverride = s->get("MetaURLOverride").toString();
    if (metaOverride.isEmpty()) {
        return QUrl(BuildConfig.META_URL).resolved(localFilename());
    }
    return QUrl(metaOverride).resolved(localFilename());
}

Task::Ptr BaseEntity::loadTask(Net::Mode loadType, bool forceReload)
{
    // Always hand out a fresh task. Callers start() what they get, may abort() it independently,
    // and rely on offline loads completing synchronously without waiting on an in-flight download.
    return makeShared<BaseEntityLoadTask>(this, loadType, forceReload);
}

bool BaseEntity::isLoaded() const
{
    // consider it loaded only if the main hash is either empty and was remote loadded or the hashes match and was loaded
    return m_sha256.isEmpty() ? m_loadStatus == LoadStatus::Remote : m_loadStatus != LoadStatus::NotLoaded && m_sha256 == m_fileSha256;
}

void BaseEntity::setSha256(QString sha256)
{
    m_sha256 = std::move(sha256);
}

BaseEntity::LoadStatus BaseEntity::status() const
{
    return m_loadStatus;
}

BaseEntityLoadTask::BaseEntityLoadTask(BaseEntity* parent, Net::Mode mode, bool forceReload)
    : m_entity(parent), m_entityAlive(parent ? parent->m_alive : std::shared_ptr<bool>()), m_mode(mode), m_forceReload(forceReload)
{}

BaseEntityLoadTask::~BaseEntityLoadTask()
{
    detachFromWaiting();
    detachFromDownload();
}

void BaseEntityLoadTask::detachFromDownload()
{
    for (const auto& conn : m_jobConnections) {
        QObject::disconnect(conn);
    }
    m_jobConnections.clear();
    if (m_subscribed) {
        m_subscribed = false;
        if (m_entityAlive && *m_entityAlive && m_entity->m_download == m_task) {
            m_entity->m_downloadSubscribers = qMax(0, m_entity->m_downloadSubscribers - 1);
        }
    }
}

void BaseEntityLoadTask::detachFromWaiting()
{
    if (m_waitingConnection) {
        QObject::disconnect(m_waitingConnection);
        m_waitingConnection = {};
    }
    m_waitingJob.reset();
}

void BaseEntityLoadTask::subscribeToDownload(const NetJob::Ptr& job, bool syncProgress)
{
    m_task = job;
    m_subscribed = true;
    ++m_entity->m_downloadSubscribers;

    m_jobConnections.append(connect(job.get(), &Task::failed, this, [this](const QString& reason) {
        detachFromDownload();
        emitFailed(reason);
    }));
    m_jobConnections.append(connect(job.get(), &Task::succeeded, this, [this]() {
        detachFromDownload();
        emitSucceeded();
    }));
    m_jobConnections.append(connect(job.get(), &Task::aborted, this, [this]() {
        detachFromDownload();
        emitAborted();
    }));
    m_jobConnections.append(connect(job.get(), &Task::progress, this, &Task::setProgress));
    m_jobConnections.append(connect(job.get(), &Task::stepProgress, this, &BaseEntityLoadTask::propagateStepProgress));
    m_jobConnections.append(connect(job.get(), &Task::status, this, &Task::setStatus));
    m_jobConnections.append(connect(job.get(), &Task::details, this, &Task::setDetails));

    if (syncProgress) {
        setStatus(job->getStatus());
        setDetails(job->getDetails());
        setProgress(job->getProgress(), job->getTotalProgress());
        for (const auto& progress : job->getStepProgress()) {
            propagateStepProgress(*progress);
        }
    }
}

void BaseEntityLoadTask::waitForDownload(const NetJob::Ptr& job)
{
    m_waitingJob = job;
    m_waitingConnection = connect(job.get(), &Task::finished, this, [this]() {
        detachFromWaiting();
        if (isRunning()) {
            executeTask();
        }
    });
}

void BaseEntityLoadTask::executeTask()
{
    if (!m_entityAlive || !*m_entityAlive) {
        emitFailed(tr("Metadata entity was destroyed."));
        return;
    }
    const QString fname = QDir("meta").absoluteFilePath(m_entity->localFilename());
    auto hashMatches = false;
    std::optional<QString> localLoadError;
    // the file exists on disk try to load it
    if (QFile::exists(fname)) {
        auto parse = [this, &hashMatches, fname] -> Result<> {
            QByteArray fileData;
            // read local file if nothing is loaded yet
            if (m_entity->m_loadStatus == BaseEntity::LoadStatus::NotLoaded || m_entity->m_fileSha256.isEmpty()) {
                setStatus(tr("Loading local file"));
                if (!m_entityAlive || !*m_entityAlive) {
                    return {};
                }

                TRY_INTO(fileData, FS::read(fname))

                m_entity->m_fileSha256 = Hashing::hash(fileData, Hashing::Algorithm::Sha256);
            }

            // on online the hash needs to match; keep the existing cached file intact until
            // a replacement download succeeds and atomically commits over it
            const auto& expected = m_entity->m_sha256;
            const auto& actual = m_entity->m_fileSha256;
            hashMatches = expected == actual;
            if (m_mode == Net::Mode::Online && !m_entity->m_sha256.isEmpty() && !hashMatches) {
                qWarning() << QString("Checksum mismatch for %1, expected sha256: %2, got: %3; refreshing from remote")
                                  .arg(fname, expected, actual);
                return {};
            }

            // load local file
            if (m_entity->m_loadStatus == BaseEntity::LoadStatus::NotLoaded) {
                TRY(Json::requireObject(fileData, fname).and_then([this](const auto& v) { return m_entity->parse(v); }));
                if (!m_entityAlive || !*m_entityAlive) {
                    return {};
                }
                m_entity->m_loadStatus = BaseEntity::LoadStatus::Local;
            }
            return {};
        };
        auto res = parse();
        if (!m_entityAlive || !*m_entityAlive) {
            if (isRunning()) {
                emitFailed(tr("Metadata entity was destroyed."));
            }
            return;
        }
        if (!res) {
            localLoadError = res.error();
            qCritical() << QString("Unable to read or parse file %1: %2").arg(fname, *localLoadError);
            // Keep the cached file intact: read failures may be transient, and in Offline Mode
            // it cannot be re-downloaded. Leave m_loadStatus untouched because parsing only runs
            // when NotLoaded, so any already-loaded in-memory data remains valid.
            m_entity->m_fileSha256.clear();
            hashMatches = false;
        }
    }
    // if we need remote update, run the update task
    auto wasLoadedOffline = m_entity->m_loadStatus != BaseEntity::LoadStatus::NotLoaded && m_mode == Net::Mode::Offline;
    // if has is not present allways fetch from remote(e.g. the main index file), else only fetch if hash doesn't match
    auto wasLoadedRemote = m_entity->m_sha256.isEmpty() ? m_entity->m_loadStatus == BaseEntity::LoadStatus::Remote : hashMatches;
    if (wasLoadedOffline || (wasLoadedRemote && !m_forceReload)) {
        emitSucceeded();
        return;
    }
    if (m_mode == Net::Mode::Offline) {
        if (localLoadError.has_value()) {
            emitFailed(tr("Cached metadata for %1 exists but could not be loaded. The file was not deleted.\n"
                          "Try again, or disable Offline Mode and connect to the Internet to download a fresh copy.\n\n%2")
                           .arg(m_entity->localFilename(), *localLoadError));
        } else {
            emitFailed(tr("Metadata for %1 is not cached locally and cannot be downloaded in Offline Mode.\n"
                          "Disable Offline Mode and connect to the Internet to download it first.")
                           .arg(m_entity->localFilename()));
        }
        return;
    }
    const QString expectedSha256 = m_entity->m_sha256;
    if (m_entity->m_download) {
        auto activeJob = m_entity->m_download;
        const bool compatible = (!m_forceReload || m_entity->m_downloadForced) && m_entity->m_downloadSha256 == expectedSha256;
        if (compatible) {
            subscribeToDownload(activeJob, true);
        } else {
            waitForDownload(activeJob);
        }
        return;
    }

    auto job = makeShared<NetJob>(QObject::tr("Download of meta file %1").arg(m_entity->localFilename()), APPLICATION->network());
    auto url = m_entity->url();
    auto entry = APPLICATION->metacache()->resolveEntry("meta", m_entity->localFilename());
    if (m_forceReload || localLoadError.has_value() || (!expectedSha256.isEmpty() && !hashMatches) ||
        m_entity->m_loadStatus == BaseEntity::LoadStatus::NotLoaded) {
        // clear validators so refreshes, hash mismatches, or unloaded entities fetch a full body
        // instead of accepting a 304 Not Modified that would skip ChecksumValidator/ParsingValidator
        entry->setETag({});
        entry->setRemoteChangedTimestamp({});
    }
    entry->setStale(true);
    auto dl = Net::ApiRequest::makeCached(url, entry);
    /*
     * The validator parses the file and loads it into the object.
     * If that fails, the file is not written to storage.
     */
    if (!expectedSha256.isEmpty()) {
        dl->addValidator(new Net::ChecksumValidator(QCryptographicHash::Algorithm::Sha256, expectedSha256));
    }
    dl->addValidator(new ParsingValidator(m_entity, m_entityAlive));
    job->addNetAction(dl);
    job->setAskRetry(false);

    m_entity->m_download = job;
    m_entity->m_downloadSha256 = expectedSha256;
    m_entity->m_downloadForced = m_forceReload;
    m_entity->m_downloadSubscribers = 0;

    // Connect entity state handlers on the job itself before any subscriber connects, so:
    // - detached downloads still update entity state after the starting task is destroyed, and
    // - subscribers (and any retry/refresh started from their slots) always see committed state
    //   and no stale active m_download.
    auto clearDownload = [entity = m_entity, alive = m_entityAlive, job]() {
        if (!alive || !*alive || entity->m_download != job) {
            return;
        }
        for (const auto& conn : entity->m_downloadConnections) {
            QObject::disconnect(conn);
        }
        entity->m_downloadConnections.clear();
        entity->m_download.reset();
        entity->m_downloadSha256.clear();
        entity->m_downloadForced = false;
        entity->m_downloadSubscribers = 0;
    };
    m_entity->m_downloadConnections.append(
        connect(job.get(), &Task::succeeded, job.get(), [entity = m_entity, alive = m_entityAlive, clearDownload, expectedSha256]() {
            if (!alive || !*alive) {
                return;
            }
            clearDownload();
            entity->m_loadStatus = BaseEntity::LoadStatus::Remote;
            entity->m_fileSha256 = expectedSha256;
        }));
    m_entity->m_downloadConnections.append(connect(job.get(), &Task::failed, job.get(), [clearDownload]() { clearDownload(); }));
    m_entity->m_downloadConnections.append(connect(job.get(), &Task::aborted, job.get(), [clearDownload]() { clearDownload(); }));

    // Do not sync progress on a newly created job: it emits no signals before job->start(),
    // preventing re-entrant aborts, waiters, or entity destruction on an unstarted job.
    subscribeToDownload(job, false);
    job->start();
}

bool BaseEntityLoadTask::canAbort() const
{
    return m_subscribed || m_waitingJob != nullptr;
}

bool BaseEntityLoadTask::abort()
{
    if (m_waitingJob) {
        detachFromWaiting();
        if (isRunning()) {
            emitAborted();
        }
        return true;
    }
    if (m_subscribed && m_task) {
        auto job = m_task;
        const bool wasOwner = m_entityAlive && *m_entityAlive && m_entity->m_download == job;
        detachFromDownload();
        const bool shouldAbortJob = wasOwner && m_entity->m_downloadSubscribers == 0;
        if (shouldAbortJob && job->isRunning()) {
            job->abort();
        }
        // Emit aborted last so any retry triggered from an aborted slot cannot rejoin a dying job
        if (isRunning()) {
            emitAborted();
        }
        return true;
    }
    return Task::abort();
}

}  // namespace Meta
