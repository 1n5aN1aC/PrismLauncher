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

#include "OfflineVerifyTask.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QMetaObject>
#include <QSet>
#include <QTemporaryFile>
#include <QtConcurrent/QtConcurrentRun>
#include <QtEndian>
#include <algorithm>
#include <cstring>

#include "Application.h"
#include "FileSystem.h"
#include "SysInfo.h"
#include "java/JavaChecker.h"
#include "java/JavaInstall.h"
#include "java/JavaInstallList.h"
#include "java/JavaUtils.h"
#include "java/download/InstallRuntimeTask.h"
#include "minecraft/AssetsUtils.h"
#include "minecraft/LaunchProfile.h"
#include "minecraft/Library.h"
#include "minecraft/MinecraftInstance.h"
#include "minecraft/OfflineReadiness.h"
#include "minecraft/OneSixVersionFormat.h"
#include "minecraft/PackProfile.h"
#include "minecraft/VersionFile.h"
#include "minecraft/VersionFilterData.h"
#include "net/HttpMetaCache.h"
#include "net/Mode.h"

namespace OfflineVerify {

namespace {

constexpr qint64 kHashChunkSize = 1024 * 1024;
constexpr qint64 kEocdMinSize = 22;
constexpr qint64 kEocdMaxSearch = 65535 + kEocdMinSize;
constexpr int kProgressBatchSize = 200;

QString normalizePathKey(const QString& path)
{
    return QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}

bool hasZipExtension(const QString& path)
{
    const QString lower = path.toLower();
    return lower.endsWith(QLatin1String(".jar")) || lower.endsWith(QLatin1String(".zip"));
}

RuntimeContext buildHostRuntimeContext()
{
    RuntimeContext ctx;
    ctx.javaRealArchitecture = SysInfo::useQTForArch();
    const QString mapped = ctx.mappedJavaRealArchitecture();
    ctx.javaArchitecture = (mapped == QLatin1String("x86") || mapped == QLatin1String("arm32"))
                               ? QStringLiteral("32")
                               : QStringLiteral("64");
    return ctx;
}

QString metaFilePath(const QString& uid, const QString& version)
{
    return QDir(QStringLiteral("meta")).absoluteFilePath(QStringLiteral("%1/%2.json").arg(uid, version));
}

VersionFilePtr loadMetaVersionFile(const QString& uid, const QString& version, QString* errorOut = nullptr)
{
    const QString path = metaFilePath(uid, version);
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (errorOut) {
            *errorOut = QObject::tr("Cannot open metadata file: %1").arg(file.errorString());
        }
        return {};
    }
    QJsonParseError parseError;
    const auto doc = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || doc.isNull()) {
        if (errorOut) {
            *errorOut = QObject::tr("Invalid JSON in metadata file: %1").arg(parseError.errorString());
        }
        return {};
    }
    auto res = OneSixVersionFormat::versionFileFromJson(doc, QStringLiteral("%1/%2.json").arg(uid, version), false);
    if (!res) {
        if (errorOut) {
            *errorOut = res.error();
        }
        return {};
    }
    return res.value();
}

struct FileCheckOutcome {
    IssueKind kind = IssueKind::Ok;
    QString detail;
};

FileCheckOutcome checkSinglePhysicalFile(const ExpectedFile& spec,
                                         bool deepSha1,
                                         const std::shared_ptr<std::atomic_bool>& cancelled)
{
    const QFileInfo info(spec.path);
    if (!info.exists()) {
        return { IssueKind::Missing, QObject::tr("File is missing.") };
    }
    if (info.isDir()) {
        if (spec.allowDirectory) {
            return { IssueKind::Ok, {} };
        }
        return { IssueKind::InvalidZip, QObject::tr("Expected a file, found a directory.") };
    }
    if (!info.isFile()) {
        return { IssueKind::Missing, QObject::tr("Path is not a regular file.") };
    }
    const qint64 actualSize = info.size();
    if (actualSize == 0) {
        return { IssueKind::ZeroByte, QObject::tr("File is empty (0 bytes).") };
    }
    if (spec.expectedSize >= 0 && actualSize != spec.expectedSize) {
        return { IssueKind::SizeMismatch,
                 QObject::tr("Size mismatch: expected %1 bytes, found %2 bytes.").arg(spec.expectedSize).arg(actualSize) };
    }
    if (spec.checkZip && hasZipExtension(spec.path)) {
        QString zipErr;
        if (!verifyZipEocd(spec.path, &zipErr)) {
            return { IssueKind::InvalidZip, zipErr };
        }
    }
    const bool shouldHash =
        !spec.expectedSha1.isEmpty() && isValidSha1Hex(spec.expectedSha1)
        && (deepSha1 || spec.category == CheckCategory::LegacyFml);
    if (shouldHash) {
        const QString actualSha1 = sha1OfFile(spec.path, cancelled);
        if (cancelled && cancelled->load(std::memory_order_relaxed)) {
            return { IssueKind::Ok, {} };
        }
        if (actualSha1.isEmpty()) {
            return { IssueKind::Missing, QObject::tr("Unable to read file for SHA-1 verification.") };
        }
        if (actualSha1.compare(spec.expectedSha1, Qt::CaseInsensitive) != 0) {
            return { IssueKind::Sha1Mismatch,
                     QObject::tr("SHA-1 mismatch: expected %1, found %2.").arg(spec.expectedSha1.toLower(), actualSha1) };
        }
    }
    return { IssueKind::Ok, {} };
}

void addLibraryArtifacts(const QList<LibraryPtr>& libs,
                         const RuntimeContext& ctx,
                         const QString& localPath,
                         const QString& targetId,
                         const QString& targetLabel,
                         CheckCategory category,
                         bool launchBlocker,
                         QList<ExpectedFile>& out)
{
    for (const auto& lib : libs) {
        if (!lib) {
            continue;
        }
        const auto artifacts = lib->expectedArtifacts(ctx, localPath);
        for (const auto& art : artifacts) {
            ExpectedFile ef;
            ef.targetId = targetId;
            ef.targetLabel = targetLabel;
            ef.category = category;
            ef.path = art.path;
            ef.expectedSha1 = art.sha1;
            ef.expectedSize = art.size;
            ef.allowDirectory = art.isLocal || category == CheckCategory::JarMod;
            ef.checkZip = !ef.allowDirectory && hasZipExtension(art.path);
            ef.isLocal = art.isLocal;
            ef.isAlwaysStale = art.isAlwaysStale;
            ef.launchBlockerIfBad = launchBlocker;
            out.append(ef);
        }
    }
}

void addAssetsForProfile(const QString& assetsId,
                         const QString& resourcesDir,
                         const QString& targetId,
                         const QString& targetLabel,
                         bool includeCopies,
                         bool isArchiveTarget,
                         QList<ExpectedFile>& out,
                         QList<OfflineVerifyFinding>& metaFindings)
{
    if (assetsId.isEmpty()) {
        return;
    }

    const QString indexPath = QFileInfo(QStringLiteral("assets/indexes/%1.json").arg(assetsId)).absoluteFilePath();
    if (!QFileInfo::exists(indexPath)) {
        metaFindings.append(OfflineVerifyFinding{
            .targetId = targetId,
            .targetLabel = targetLabel,
            .category = CheckCategory::Asset,
            .severity = IssueSeverity::Error,
            .kind = IssueKind::MissingMeta,
            .repair = RepairKind::RedownloadOnline,
            .path = indexPath,
            .message = QObject::tr("Asset index '%1' is missing.").arg(assetsId),
            .launchBlocker = !isArchiveTarget,
        });
        return;
    }

    AssetsIndex index;
    if (!AssetsUtils::loadAssetsIndexJson(assetsId, indexPath, index)) {
        metaFindings.append(OfflineVerifyFinding{
            .targetId = targetId,
            .targetLabel = targetLabel,
            .category = CheckCategory::Asset,
            .severity = IssueSeverity::Error,
            .kind = IssueKind::InvalidJson,
            .repair = RepairKind::RedownloadOnline,
            .path = indexPath,
            .message = QObject::tr("Asset index '%1' is unreadable or malformed.").arg(assetsId),
            .launchBlocker = !isArchiveTarget,
        });
        return;
    }

    QString copiesRoot;
    if (includeCopies && (index.isVirtual || index.mapToResources)) {
        copiesRoot = AssetsUtils::getAssetsDir(assetsId, resourcesDir).absolutePath();
    }

    for (auto it = index.objects.cbegin(); it != index.objects.cend(); ++it) {
        const QString& relName = it.key();
        const AssetObject& obj = it.value();

        if (!isValidSha1Hex(obj.hash) || obj.size < 0) {
            metaFindings.append(OfflineVerifyFinding{
                .targetId = targetId,
                .targetLabel = targetLabel,
                .category = CheckCategory::Asset,
                .severity = IssueSeverity::Error,
                .kind = IssueKind::InvalidJson,
                .repair = RepairKind::RedownloadOnline,
                .path = indexPath,
                .message = QObject::tr("Malformed asset entry '%1' (invalid hash or negative size).").arg(relName),
                .launchBlocker = false,
            });
            continue;
        }

        const QString objectPath = QFileInfo(obj.getLocalPath()).absoluteFilePath();
        QString copyPath;
        if (!copiesRoot.isEmpty()) {
            const QString candidate = QDir::cleanPath(FS::PathCombine(copiesRoot, relName));
            if (isPathContainedIn(copiesRoot, candidate)) {
                copyPath = candidate;
            } else {
                metaFindings.append(OfflineVerifyFinding{
                    .targetId = targetId,
                    .targetLabel = targetLabel,
                    .category = CheckCategory::AssetCopy,
                    .severity = IssueSeverity::Error,
                    .kind = IssueKind::InvalidJson,
                    .repair = RepairKind::Manual,
                    .path = candidate,
                    .message = QObject::tr("Asset copy path '%1' escapes target directory.").arg(relName),
                    .launchBlocker = false,
                });
            }
        }

        ExpectedFile objFile;
        objFile.targetId = targetId;
        objFile.targetLabel = targetLabel;
        objFile.category = CheckCategory::Asset;
        objFile.path = objectPath;
        objFile.altPath = copyPath;
        objFile.expectedSha1 = obj.hash.toLower();
        objFile.expectedSize = obj.size;
        objFile.allowDirectory = false;
        objFile.checkZip = false;
        // Refined in verifyExpectedFiles based on whether a valid copy exists.
        objFile.launchBlockerIfBad = false;
        out.append(objFile);

        if (!copyPath.isEmpty()) {
            ExpectedFile copyFile;
            copyFile.targetId = targetId;
            copyFile.targetLabel = targetLabel;
            copyFile.category = CheckCategory::AssetCopy;
            copyFile.path = copyPath;
            copyFile.altPath = objectPath;
            copyFile.expectedSha1 = obj.hash.toLower();
            copyFile.expectedSize = obj.size;
            copyFile.allowDirectory = false;
            copyFile.checkZip = false;
            copyFile.launchBlockerIfBad = false;
            out.append(copyFile);
        }
    }
}

JavaCheckSpec resolveJavaSpecForProfile(const LaunchProfile& profile,
                                        const QString& targetId,
                                        const QString& targetLabel,
                                        const QString& overrideJavaPath,
                                        bool isAutomaticJava = false)
{
    JavaCheckSpec spec;
    spec.targetId = targetId;
    spec.targetLabel = targetLabel;
    spec.wantedJavaName = profile.getCompatibleJavaName();
    spec.compatibleMajors = profile.getCompatibleJavaMajors();

    const bool isArchiveTarget = targetId.startsWith(QLatin1String("archive:"));
    auto* app = APPLICATION_DYN;
    const QString javaRoot = app ? app->javaPath() : QDir(QStringLiteral("java")).absolutePath();
    const bool autoSwitch = isArchiveTarget || (app && app->settings()->get(QStringLiteral("AutomaticJavaSwitch")).toBool());

    const bool isOverrideEnabled = !overrideJavaPath.isNull();
    if (isOverrideEnabled) {
        const QString resolved = FS::ResolveExecutable(overrideJavaPath);
        if (!resolved.isEmpty() && QFileInfo::exists(resolved)) {
            spec.isOverride = !isAutomaticJava;
            spec.javaExe = resolved;
            return spec;
        }
        // When AutomaticJavaSwitch is enabled, launch falls through to automatic selection on missing/empty override.
        if (!autoSwitch) {
            spec.isOverride = !isAutomaticJava;
            spec.isMissing = true;
            spec.javaExe = overrideJavaPath;
            spec.reason = overrideJavaPath.isEmpty()
                              ? QObject::tr("Instance Java override is enabled, but the Java path is empty.")
                              : QObject::tr("Instance Java override path does not exist: %1").arg(overrideJavaPath);
            return spec;
        }
    }

    if (!autoSwitch && app) {
        const QString globalJava = FS::ResolveExecutable(app->settings()->get(QStringLiteral("JavaPath")).toString());
        if (!globalJava.isEmpty() && QFileInfo::exists(globalJava)) {
            spec.javaExe = globalJava;
            return spec;
        }
        spec.isMissing = true;
        spec.reason = QObject::tr("Automatic Java selection is disabled and the configured Java path is missing.");
        return spec;
    }

    if (!spec.wantedJavaName.isEmpty()) {
        const QString managed = FS::PathCombine(javaRoot, spec.wantedJavaName, QStringLiteral("bin"), JavaUtils::javaExecutable);
        if (QFileInfo::exists(managed)) {
            spec.javaExe = QFileInfo(managed).absoluteFilePath();
            return spec;
        }
    }

    if (app && !spec.compatibleMajors.isEmpty()) {
        if (auto* javalist = app->javalist(); javalist && javalist->isLoaded()) {
            for (int i = 0; i < javalist->count(); ++i) {
                const auto install = std::dynamic_pointer_cast<JavaInstall>(javalist->at(i));
                if (install && QFileInfo::exists(install->path) && spec.compatibleMajors.contains(install->id.major())) {
                    spec.javaExe = QFileInfo(install->path).absoluteFilePath();
                    return spec;
                }
            }
        }
    }

    if (spec.wantedJavaName.isEmpty() && spec.compatibleMajors.isEmpty()) {
        if (app) {
            const QString globalJava = FS::ResolveExecutable(app->settings()->get(QStringLiteral("JavaPath")).toString());
            if (!globalJava.isEmpty() && QFileInfo::exists(globalJava)) {
                spec.javaExe = globalJava;
                return spec;
            }
        }
        spec.isMissing = true;
        spec.reason = QObject::tr("No Java runtime is configured.");
        return spec;
    }

    spec.isMissing = true;
    spec.reason = !spec.wantedJavaName.isEmpty()
                      ? QObject::tr("Managed Java runtime '%1' is missing and no compatible fallback was found.").arg(spec.wantedJavaName)
                      : QObject::tr("No compatible Java runtime was found.");
    return spec;
}

}  // namespace

QString categoryDisplayName(CheckCategory category)
{
    switch (category) {
        case CheckCategory::Metadata:
            return QObject::tr("Metadata");
        case CheckCategory::Library:
            return QObject::tr("Library");
        case CheckCategory::Native:
            return QObject::tr("Native");
        case CheckCategory::JavaAgent:
            return QObject::tr("Java Agent");
        case CheckCategory::JarMod:
            return QObject::tr("Jar Mod");
        case CheckCategory::LegacyFml:
            return QObject::tr("Legacy FML");
        case CheckCategory::Asset:
            return QObject::tr("Asset");
        case CheckCategory::AssetCopy:
            return QObject::tr("Asset Copy");
        case CheckCategory::Java:
            return QObject::tr("Java Runtime");
        case CheckCategory::ForgeProcessors:
            return QObject::tr("Forge Processors");
    }
    return {};
}

QString severityDisplayName(IssueSeverity severity)
{
    switch (severity) {
        case IssueSeverity::Ok:
            return QObject::tr("OK");
        case IssueSeverity::Info:
            return QObject::tr("Info");
        case IssueSeverity::Warning:
            return QObject::tr("Warning");
        case IssueSeverity::Error:
            return QObject::tr("Error");
    }
    return {};
}

QString issueKindDisplayName(IssueKind kind)
{
    switch (kind) {
        case IssueKind::Ok:
            return QObject::tr("OK");
        case IssueKind::Missing:
            return QObject::tr("Missing");
        case IssueKind::ZeroByte:
            return QObject::tr("Empty file");
        case IssueKind::SizeMismatch:
            return QObject::tr("Size mismatch");
        case IssueKind::Sha1Mismatch:
            return QObject::tr("SHA-1 mismatch");
        case IssueKind::InvalidZip:
            return QObject::tr("Invalid archive");
        case IssueKind::InvalidJson:
            return QObject::tr("Invalid JSON");
        case IssueKind::StaleMarker:
            return QObject::tr("Stale marker");
        case IssueKind::MissingMeta:
            return QObject::tr("Missing metadata");
        case IssueKind::DamagedJava:
            return QObject::tr("Damaged Java");
        case IssueKind::UnverifiedJava:
            return QObject::tr("Unverified Java");
        case IssueKind::MissingJava:
            return QObject::tr("Missing Java");
        case IssueKind::RunningInstance:
            return QObject::tr("Instance running");
        case IssueKind::ManualOnly:
            return QObject::tr("Manual fix");
        case IssueKind::ProcessorUnverified:
            return QObject::tr("Unverified processors");
        case IssueKind::ProcessorFailed:
            return QObject::tr("Processors failed");
        case IssueKind::Conflict:
            return QObject::tr("Metadata conflict");
    }
    return {};
}

QString repairKindDisplayName(RepairKind repair)
{
    switch (repair) {
        case RepairKind::None:
            return QObject::tr("None");
        case RepairKind::ReconstructAssetCopy:
            return QObject::tr("Copy from asset cache");
        case RepairKind::RestoreAssetObject:
            return QObject::tr("Restore from instance copy");
        case RepairKind::CopyFmlFromCache:
            return QObject::tr("Copy from FML cache");
        case RepairKind::RedownloadOnline:
            return QObject::tr("Re-download online");
        case RepairKind::ReinstallJavaOnline:
            return QObject::tr("Install Java online");
        case RepairKind::RunForgeProcessors:
            return QObject::tr("Run processors (opt-in)");
        case RepairKind::Manual:
            return QObject::tr("Manual fix");
    }
    return {};
}

bool isValidSha1Hex(const QString& hash)
{
    if (hash.size() != 40) {
        return false;
    }
    for (const QChar ch : hash) {
        const ushort c = ch.unicode();
        const bool isHex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!isHex) {
            return false;
        }
    }
    return true;
}

QString sha1OfFile(const QString& path, const std::shared_ptr<std::atomic_bool>& cancelled)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    QCryptographicHash hasher(QCryptographicHash::Sha1);
    QByteArray buffer;
    buffer.resize(kHashChunkSize);
    while (!file.atEnd()) {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) {
            return {};
        }
        const qint64 n = file.read(buffer.data(), buffer.size());
        if (n < 0) {
            return {};
        }
        if (n > 0) {
            hasher.addData(QByteArrayView(buffer.constData(), n));
        }
    }
    return QString::fromLatin1(hasher.result().toHex());
}

bool verifyZipEocd(const QString& path, QString* errorOut)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (errorOut) {
            *errorOut = QObject::tr("Cannot open archive: %1").arg(file.errorString());
        }
        return false;
    }
    const qint64 fileSize = file.size();
    if (fileSize < kEocdMinSize) {
        if (errorOut) {
            *errorOut = QObject::tr("File is too small to be a valid ZIP/JAR (%1 bytes).").arg(fileSize);
        }
        return false;
    }

    const qint64 searchLen = std::min(fileSize, kEocdMaxSearch);
    const qint64 searchStart = fileSize - searchLen;
    if (!file.seek(searchStart)) {
        if (errorOut) {
            *errorOut = QObject::tr("Failed to seek to archive tail.");
        }
        return false;
    }
    const QByteArray tail = file.read(searchLen);
    if (tail.size() != searchLen) {
        if (errorOut) {
            *errorOut = QObject::tr("Failed to read archive tail.");
        }
        return false;
    }

    // Search backwards for EOCD signature PK\x05\x06 (0x06054b50 little-endian)
    static constexpr char kEocdSig[4] = { 0x50, 0x4b, 0x05, 0x06 };
    for (qsizetype i = tail.size() - kEocdMinSize; i >= 0; --i) {
        if (std::memcmp(tail.constData() + i, kEocdSig, 4) != 0) {
            continue;
        }
        const auto* rec = reinterpret_cast<const uchar*>(tail.constData() + i);
        const quint16 commentLen = qFromLittleEndian<quint16>(rec + 20);
        if (i + kEocdMinSize + commentLen != tail.size()) {
            continue;
        }
        const quint32 cdSize = qFromLittleEndian<quint32>(rec + 12);
        const quint32 cdOffset = qFromLittleEndian<quint32>(rec + 16);
        // Allow ZIP64 sentinel values (0xFFFFFFFF)
        if (cdOffset != 0xFFFFFFFFu && cdSize != 0xFFFFFFFFu) {
            const qint64 eocdFileOffset = searchStart + i;
            if (static_cast<qint64>(cdOffset) + static_cast<qint64>(cdSize) > eocdFileOffset) {
                if (errorOut) {
                    *errorOut = QObject::tr("Corrupt ZIP/JAR central directory bounds.");
                }
                return false;
            }
        }
        return true;
    }

    if (errorOut) {
        *errorOut = QObject::tr("Missing ZIP/JAR End-of-Central-Directory record (file may be truncated or corrupt).");
    }
    return false;
}

bool isPathContainedIn(const QString& rootDir, const QString& targetPath)
{
    const QString cleanRoot = QDir::cleanPath(QFileInfo(rootDir).absoluteFilePath());
    const QString cleanTarget = QDir::cleanPath(QFileInfo(targetPath).absoluteFilePath());
    if (cleanTarget == cleanRoot) {
        return true;
    }
    const QString prefix = cleanRoot.endsWith(QLatin1Char('/')) ? cleanRoot : cleanRoot + QLatin1Char('/');
    return cleanTarget.startsWith(prefix,
#ifdef Q_OS_WIN
                                 Qt::CaseInsensitive
#else
                                 Qt::CaseSensitive
#endif
    );
}

QList<OfflineVerifyFinding> verifyExpectedFiles(const QList<ExpectedFile>& files,
                                                bool deepSha1,
                                                const std::shared_ptr<std::atomic_bool>& cancelled,
                                                int* uniqueFilesCheckedOut,
                                                const std::function<void(int done, int total)>& progressCb)
{
    struct CachedResult {
        FileCheckOutcome outcome;
        QString checkedSha1;
        qint64 checkedSize = -1;
        bool checkedZip = false;
    };

    QHash<QString, CachedResult> cache;
    QList<OfflineVerifyFinding> findings;
    QSet<QString> uniquePaths;

    const int total = static_cast<int>(files.size());
    int done = 0;

    // First pass: check each unique physical path and detect expectation conflicts
    for (const auto& spec : files) {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) {
            break;
        }

        const QString key = normalizePathKey(spec.path);
        uniquePaths.insert(key);

        FileCheckOutcome outcome;
        auto cachedIt = cache.find(key);
        if (cachedIt != cache.end()) {
            // If a second target specifies conflicting SHA-1/size for the exact same file, surface it explicitly.
            if (!spec.expectedSha1.isEmpty() && !cachedIt->checkedSha1.isEmpty()
                && spec.expectedSha1.compare(cachedIt->checkedSha1, Qt::CaseInsensitive) != 0) {
                findings.append(OfflineVerifyFinding{
                    .targetId = spec.targetId,
                    .targetLabel = spec.targetLabel,
                    .category = spec.category,
                    .severity = IssueSeverity::Warning,
                    .kind = IssueKind::Conflict,
                    .repair = RepairKind::Manual,
                    .path = spec.path,
                    .expectedSha1 = spec.expectedSha1,
                    .expectedSize = spec.expectedSize,
                    .message = QObject::tr("Conflicting SHA-1 expectations for the same file (%1 vs %2).")
                                   .arg(cachedIt->checkedSha1, spec.expectedSha1),
                    .launchBlocker = false,
                });
            }
            // Re-run only if this spec asks for stronger verification than cached
            const bool needSize = spec.expectedSize >= 0 && cachedIt->checkedSize < 0 && cachedIt->outcome.kind == IssueKind::Ok;
            const bool needStrongerHash =
                deepSha1 && !spec.expectedSha1.isEmpty() && cachedIt->checkedSha1.isEmpty() && cachedIt->outcome.kind == IssueKind::Ok;
            const bool needZip = spec.checkZip && !cachedIt->checkedZip && cachedIt->outcome.kind == IssueKind::Ok;
            if (needSize || needStrongerHash || needZip) {
                outcome = checkSinglePhysicalFile(spec, deepSha1, cancelled);
                if (spec.expectedSize >= 0) {
                    cachedIt->checkedSize = spec.expectedSize;
                }
                if (!spec.expectedSha1.isEmpty()) {
                    cachedIt->checkedSha1 = spec.expectedSha1.toLower();
                }
                if (spec.checkZip) {
                    cachedIt->checkedZip = true;
                }
                cachedIt->outcome = outcome;
            } else {
                outcome = cachedIt->outcome;
            }
        } else {
            outcome = checkSinglePhysicalFile(spec, deepSha1, cancelled);
            cache.insert(key, CachedResult{
                                  .outcome = outcome,
                                  .checkedSha1 = spec.expectedSha1.toLower(),
                                  .checkedSize = spec.expectedSize,
                                  .checkedZip = spec.checkZip,
                              });
        }

        if (cancelled && cancelled->load(std::memory_order_relaxed)) {
            break;
        }

        if (outcome.kind != IssueKind::Ok) {
            const bool isArchiveTarget = spec.targetId.startsWith(QLatin1String("archive:"));
            auto isAltSourceValid = [&](bool requireHash) {
                if (spec.altPath.isEmpty()) {
                    return false;
                }
                const QFileInfo altInfo(spec.altPath);
                if (!altInfo.isFile() || altInfo.size() == 0) {
                    return false;
                }
                if (spec.expectedSize >= 0 && altInfo.size() != spec.expectedSize) {
                    return false;
                }
                if (requireHash && !spec.expectedSha1.isEmpty() && isValidSha1Hex(spec.expectedSha1)) {
                    const QString altSha = sha1OfFile(spec.altPath, cancelled);
                    if (cancelled && cancelled->load(std::memory_order_relaxed)) {
                        return false;
                    }
                    if (altSha.compare(spec.expectedSha1, Qt::CaseInsensitive) != 0) {
                        return false;
                    }
                }
                return true;
            };

            OfflineVerifyFinding f;
            f.targetId = spec.targetId;
            f.targetLabel = spec.targetLabel;
            f.category = spec.category;
            f.kind = outcome.kind;
            f.path = spec.path;
            f.altPath = spec.altPath;
            f.expectedSha1 = spec.expectedSha1;
            f.expectedSize = spec.expectedSize;
            f.message = outcome.detail;
            f.severity = IssueSeverity::Error;
            f.launchBlocker = !isArchiveTarget && spec.launchBlockerIfBad;

            if (spec.isLocal || spec.isAlwaysStale) {
                f.repair = RepairKind::Manual;
            } else if (spec.category == CheckCategory::Asset) {
                // If a valid virtual/resources copy exists on disk, we can restore the backing object offline.
                if (isAltSourceValid(true)) {
                    f.repair = RepairKind::RestoreAssetObject;
                    f.severity = IssueSeverity::Warning;
                    f.launchBlocker = false;
                    f.message += QLatin1Char(' ') + QObject::tr("A matching copy exists and can restore this object offline.");
                } else {
                    f.repair = RepairKind::RedownloadOnline;
                    f.launchBlocker = !isArchiveTarget && spec.altPath.isEmpty();
                }
            } else if (spec.category == CheckCategory::AssetCopy) {
                if (isAltSourceValid(true)) {
                    f.repair = RepairKind::ReconstructAssetCopy;
                    // Launch reconstructs ONLY missing copies; existing zero-byte/wrong-size/corrupt copies remain blockers.
                    f.launchBlocker = !isArchiveTarget && (outcome.kind != IssueKind::Missing);
                } else {
                    f.repair = RepairKind::RedownloadOnline;
                    f.launchBlocker = !isArchiveTarget;
                }
            } else if (spec.category == CheckCategory::LegacyFml) {
                if (isAltSourceValid(true)) {
                    f.repair = RepairKind::CopyFmlFromCache;
                } else {
                    f.repair = RepairKind::RedownloadOnline;
                }
            } else {
                f.repair = RepairKind::RedownloadOnline;
            }

            findings.append(f);
        }

        ++done;
        if (progressCb && (done % kProgressBatchSize == 0 || done == total)) {
            progressCb(done, total);
        }
    }

    if (uniqueFilesCheckedOut) {
        *uniqueFilesCheckedOut = static_cast<int>(uniquePaths.size());
    }
    return findings;
}

bool atomicCopyVerified(const QString& sourcePath,
                        const QString& destPath,
                        qint64 expectedSize,
                        const QString& expectedSha1,
                        QString* errorOut)
{
    const QFileInfo srcInfo(sourcePath);
    if (!srcInfo.isFile()) {
        if (errorOut) {
            *errorOut = QObject::tr("Source file does not exist: %1").arg(sourcePath);
        }
        return false;
    }
    if (expectedSize >= 0 && srcInfo.size() != expectedSize) {
        if (errorOut) {
            *errorOut = QObject::tr("Source file size mismatch: expected %1, found %2.").arg(expectedSize).arg(srcInfo.size());
        }
        return false;
    }
    if (!expectedSha1.isEmpty() && isValidSha1Hex(expectedSha1)) {
        const QString actual = sha1OfFile(sourcePath);
        if (actual.compare(expectedSha1, Qt::CaseInsensitive) != 0) {
            if (errorOut) {
                *errorOut = QObject::tr("Source file SHA-1 mismatch.");
            }
            return false;
        }
    }

    const QFileInfo destInfo(destPath);
    if (!FS::ensureFolderPathExists(destInfo.absolutePath())) {
        if (errorOut) {
            *errorOut = QObject::tr("Failed to create destination folder: %1").arg(destInfo.absolutePath());
        }
        return false;
    }

    QFile srcFile(sourcePath);
    if (!srcFile.open(QIODevice::ReadOnly)) {
        if (errorOut) {
            *errorOut = QObject::tr("Failed to open source file %1: %2").arg(sourcePath, srcFile.errorString());
        }
        return false;
    }

    QTemporaryFile tmpFile(destInfo.absoluteFilePath() + QStringLiteral(".repair.XXXXXX"));
    tmpFile.setAutoRemove(false);
    if (!tmpFile.open()) {
        if (errorOut) {
            *errorOut = QObject::tr("Failed to create temporary file in %1.").arg(destInfo.absolutePath());
        }
        return false;
    }
    const QString tmpPath = tmpFile.fileName();

    QCryptographicHash hasher(QCryptographicHash::Sha1);
    QByteArray buffer;
    buffer.resize(kHashChunkSize);
    qint64 bytesWritten = 0;
    while (!srcFile.atEnd()) {
        const qint64 n = srcFile.read(buffer.data(), buffer.size());
        if (n < 0) {
            tmpFile.close();
            QFile::remove(tmpPath);
            if (errorOut) {
                *errorOut = QObject::tr("Failed reading source file %1.").arg(sourcePath);
            }
            return false;
        }
        if (n > 0) {
            hasher.addData(QByteArrayView(buffer.constData(), n));
            if (tmpFile.write(buffer.constData(), n) != n) {
                tmpFile.close();
                QFile::remove(tmpPath);
                if (errorOut) {
                    *errorOut = QObject::tr("Failed writing temporary file: %1").arg(tmpFile.errorString());
                }
                return false;
            }
            bytesWritten += n;
        }
    }
    srcFile.close();
    if (!tmpFile.flush()) {
        tmpFile.close();
        QFile::remove(tmpPath);
        if (errorOut) {
            *errorOut = QObject::tr("Failed flushing temporary file: %1").arg(tmpFile.errorString());
        }
        return false;
    }
    tmpFile.close();

    if (expectedSize >= 0 && bytesWritten != expectedSize) {
        QFile::remove(tmpPath);
        if (errorOut) {
            *errorOut = QObject::tr("Copied temporary file failed size verification: %1").arg(destPath);
        }
        return false;
    }
    if (!expectedSha1.isEmpty() && isValidSha1Hex(expectedSha1)) {
        const QString copiedSha1 = QString::fromLatin1(hasher.result().toHex());
        if (copiedSha1.compare(expectedSha1, Qt::CaseInsensitive) != 0) {
            QFile::remove(tmpPath);
            if (errorOut) {
                *errorOut = QObject::tr("Copied temporary file failed SHA-1 verification: %1").arg(destPath);
            }
            return false;
        }
    }

    QString backupPath;
    if (QFileInfo::exists(destPath)) {
        if (!quarantineFile(destPath, &backupPath, errorOut)) {
            tmpFile.remove();
            return false;
        }
    }

    if (!tmpFile.rename(destPath)) {
        tmpFile.remove();
        if (!backupPath.isEmpty()) {
            QFile::rename(backupPath, destPath);
        }
        if (errorOut) {
            *errorOut = QObject::tr("Failed to move repaired file into place: %1 (%2)").arg(destPath, tmpFile.errorString());
        }
        return false;
    }

    if (!backupPath.isEmpty()) {
        QFile::remove(backupPath);
    }
    return true;
}

bool quarantineFile(const QString& path, QString* backupPathOut, QString* errorOut)
{
    if (!QFileInfo::exists(path)) {
        if (backupPathOut) {
            backupPathOut->clear();
        }
        return true;
    }
    QString candidate = path + QStringLiteral(".corrupt");
    int suffix = 1;
    while (QFileInfo::exists(candidate)) {
        candidate = QStringLiteral("%1.corrupt.%2").arg(path).arg(suffix++);
    }
    if (!QFile::rename(path, candidate)) {
        if (errorOut) {
            *errorOut = QObject::tr("Failed to move file aside: %1").arg(path);
        }
        return false;
    }
    if (backupPathOut) {
        *backupPathOut = candidate;
    }
    return true;
}

bool restoreQuarantinedFile(const QString& backupPath,
                            const QString& originalPath,
                            QString* errorOut,
                            qint64 expectedSize,
                            const QString& expectedSha1,
                            bool checkZip)
{
    if (backupPath.isEmpty() || !QFileInfo::exists(backupPath)) {
        return true;
    }
    const QFileInfo origInfo(originalPath);
    if (origInfo.exists()) {
        if (origInfo.isFile() && origInfo.size() > 0) {
            bool valid = true;
            if (expectedSize >= 0 && origInfo.size() != expectedSize) {
                valid = false;
            }
            if (valid && checkZip && hasZipExtension(originalPath) && !verifyZipEocd(originalPath)) {
                valid = false;
            }
            if (valid && !expectedSha1.isEmpty() && isValidSha1Hex(expectedSha1)) {
                valid = sha1OfFile(originalPath).compare(expectedSha1, Qt::CaseInsensitive) == 0;
            }
            if (valid) {
                // A valid replacement is already in place; discard the corrupt backup without overwriting it.
                QFile::remove(backupPath);
                return true;
            }
        }
        // Remove empty or invalid replacement so rename can restore the backup on all platforms (including Qt/Windows).
        if (!QFile::remove(originalPath)) {
            if (errorOut) {
                *errorOut = QObject::tr("Failed to remove invalid replacement %1 before rollback.").arg(originalPath);
            }
            return false;
        }
    }
    if (!QFile::rename(backupPath, originalPath)) {
        if (errorOut) {
            *errorOut = QObject::tr("Failed to restore backup %1 to %2").arg(backupPath, originalPath);
        }
        return false;
    }
    return true;
}

int OfflineVerifyReport::errorCount() const
{
    return static_cast<int>(std::count_if(findings.cbegin(), findings.cend(),
                                          [](const auto& f) { return f.severity == IssueSeverity::Error; }));
}

int OfflineVerifyReport::warningCount() const
{
    return static_cast<int>(std::count_if(findings.cbegin(), findings.cend(),
                                          [](const auto& f) { return f.severity == IssueSeverity::Warning; }));
}

int OfflineVerifyReport::launchBlockerCount() const
{
    return static_cast<int>(std::count_if(findings.cbegin(), findings.cend(),
                                          [](const auto& f) { return f.launchBlocker && f.severity == IssueSeverity::Error; }));
}

int OfflineVerifyReport::offlineRepairableCount() const
{
    return static_cast<int>(std::count_if(findings.cbegin(), findings.cend(), [](const auto& f) {
        return f.repair == RepairKind::ReconstructAssetCopy || f.repair == RepairKind::RestoreAssetObject
               || f.repair == RepairKind::CopyFmlFromCache;
    }));
}

int OfflineVerifyReport::onlineRepairableCount() const
{
    return static_cast<int>(std::count_if(findings.cbegin(), findings.cend(), [](const auto& f) {
        return f.repair == RepairKind::RedownloadOnline || f.repair == RepairKind::ReinstallJavaOnline;
    }));
}

QString OfflineVerifyReport::summaryText() const
{
    if (aborted) {
        return QObject::tr("Verification aborted (%1 issue(s) found so far across %2 file(s) checked).")
            .arg(errorCount() + warningCount())
            .arg(uniqueFilesChecked);
    }
    if (findings.isEmpty()) {
        return QObject::tr("All %1 target(s) passed offline verification (%2 unique file(s) checked).")
            .arg(targetsChecked)
            .arg(uniqueFilesChecked);
    }
    return QObject::tr("Checked %1 target(s) (%2 unique file(s)): %3 error(s), %4 warning(s), %5 launch blocker(s).")
        .arg(targetsChecked)
        .arg(uniqueFilesChecked)
        .arg(errorCount())
        .arg(warningCount())
        .arg(launchBlockerCount());
}

QString OfflineVerifyReport::toPlainText() const
{
    QStringList lines;
    lines.append(summaryText());
    lines.append(QString());
    for (const auto& f : findings) {
        const QString blockerTag = f.launchBlocker ? QStringLiteral(" [LAUNCH BLOCKER]") : QString();
        lines.append(QStringLiteral("[%1] %2 | %3 | %4%5")
                         .arg(severityDisplayName(f.severity), f.targetLabel, categoryDisplayName(f.category),
                              issueKindDisplayName(f.kind), blockerTag));
        if (!f.path.isEmpty()) {
            lines.append(QStringLiteral("  Path: %1").arg(f.path));
        }
        if (!f.message.isEmpty()) {
            lines.append(QStringLiteral("  Detail: %1").arg(f.message));
        }
        if (f.repair != RepairKind::None) {
            lines.append(QStringLiteral("  Repair: %1").arg(repairKindDisplayName(f.repair)));
        }
    }
    return lines.join(QLatin1Char('\n'));
}

}  // namespace OfflineVerify

OfflineVerifyTask::OfflineVerifyTask(QList<MinecraftInstance*> instances,
                                     QList<OfflineCacheUtils::CachedMarker> markers,
                                     Options options)
    : m_markers(std::move(markers)), m_options(options), m_cancelled(std::make_shared<std::atomic_bool>(false))
{
    for (auto* inst : instances) {
        if (inst) {
            m_instances.append(inst);
        }
    }
}

void OfflineVerifyTask::executeTask()
{
    m_report = {};
    m_expectedFiles.clear();
    m_javaSpecs.clear();
    m_instanceIndex = 0;
    m_javaIndex = 0;
    ++m_runId;
    m_cancelled->store(false, std::memory_order_relaxed);

    if (m_instances.isEmpty() && m_markers.isEmpty()) {
        emitSucceeded();
        return;
    }

    ensureJavaListThenSnapshot();
}

bool OfflineVerifyTask::abort()
{
    m_cancelled->store(true, std::memory_order_relaxed);
    m_report.aborted = true;
    // Do NOT abort shared external tasks (JavaInstallList load / PackProfile update).
    // Simply invalidate runId and let late callbacks be ignored.
    ++m_runId;
    m_currentSubTask.reset();
    if (isRunning()) {
        emitAborted();
    }
    return true;
}

void OfflineVerifyTask::ensureJavaListThenSnapshot()
{
    if (auto* app = APPLICATION_DYN) {
        if (auto* javalist = app->javalist(); javalist && !javalist->isLoaded()) {
            if (auto loadTask = javalist->getLoadTask()) {
                setStatus(tr("Loading detected Java runtimes..."));
                m_currentSubTask = loadTask;
                connect(loadTask.get(), &Task::finished, this, [this, runId = m_runId] {
                    if (runId != m_runId || !isRunning() || m_cancelled->load(std::memory_order_relaxed)) {
                        return;
                    }
                    m_currentSubTask.reset();
                    snapshotNextInstance();
                });
                return;
            }
        }
    }
    snapshotNextInstance();
}

void OfflineVerifyTask::snapshotNextInstance()
{
    if (!isRunning() || m_cancelled->load(std::memory_order_relaxed)) {
        return;
    }
    if (m_instanceIndex >= m_instances.size()) {
        snapshotArchiveMarkers();
        startWorkerPhase();
        return;
    }

    auto inst = m_instances.at(m_instanceIndex++);
    if (!inst) {
        snapshotNextInstance();
        return;
    }

    setStatus(tr("Reading profile for %1...").arg(inst->name()));
    if (inst->isRunning()) {
        m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
            .targetId = inst->id(),
            .targetLabel = inst->name(),
            .category = OfflineVerify::CheckCategory::Metadata,
            .severity = OfflineVerify::IssueSeverity::Info,
            .kind = OfflineVerify::IssueKind::RunningInstance,
            .repair = OfflineVerify::RepairKind::None,
            .message = tr("Instance is currently running; skipped to avoid interfering with active files."),
            .launchBlocker = false,
        });
        snapshotNextInstance();
        return;
    }

    auto* pack = inst->getPackProfile();
    if (!pack) {
        m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
            .targetId = inst->id(),
            .targetLabel = inst->name(),
            .category = OfflineVerify::CheckCategory::Metadata,
            .severity = OfflineVerify::IssueSeverity::Error,
            .kind = OfflineVerify::IssueKind::MissingMeta,
            .repair = OfflineVerify::RepairKind::Manual,
            .message = tr("Instance has no pack profile."),
            .launchBlocker = true,
        });
        snapshotNextInstance();
        return;
    }

    // Never abort an in-flight profile/update task belonging to another operation.
    if (pack->getCurrentTask()) {
        m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
            .targetId = inst->id(),
            .targetLabel = inst->name(),
            .category = OfflineVerify::CheckCategory::Metadata,
            .severity = OfflineVerify::IssueSeverity::Info,
            .kind = OfflineVerify::IssueKind::RunningInstance,
            .repair = OfflineVerify::RepairKind::None,
            .message = tr("Instance profile is currently busy updating; skipped."),
            .launchBlocker = false,
        });
        snapshotNextInstance();
        return;
    }

    inst->updateRuntimeContext();
    ++m_report.targetsChecked;

    // Resolve offline only — never bump versions or mutate instance settings during verify.
    if (auto res = pack->reload(Net::Mode::Offline); !res) {
        m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
            .targetId = inst->id(),
            .targetLabel = inst->name(),
            .category = OfflineVerify::CheckCategory::Metadata,
            .severity = OfflineVerify::IssueSeverity::Error,
            .kind = OfflineVerify::IssueKind::MissingMeta,
            .repair = OfflineVerify::RepairKind::RedownloadOnline,
            .message = res.error(),
            .launchBlocker = true,
        });
        snapshotNextInstance();
        return;
    }

    if (auto task = pack->getCurrentTask()) {
        m_currentSubTask = task;
        connect(task.get(), &Task::finished, this, [this, inst, runId = m_runId] {
            if (runId != m_runId || !isRunning() || m_cancelled->load(std::memory_order_relaxed)) {
                return;
            }
            m_currentSubTask.reset();
            snapshotInstanceProfile(inst);
            snapshotNextInstance();
        });
        return;
    }

    snapshotInstanceProfile(inst);
    snapshotNextInstance();
}

void OfflineVerifyTask::snapshotInstanceProfile(QPointer<MinecraftInstance> inst)
{
    if (!inst) {
        return;
    }

    const QString targetId = inst->id();
    const QString targetLabel = inst->name();

    if (inst->isRunning()) {
        m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
            .targetId = targetId,
            .targetLabel = targetLabel,
            .category = OfflineVerify::CheckCategory::Metadata,
            .severity = OfflineVerify::IssueSeverity::Info,
            .kind = OfflineVerify::IssueKind::RunningInstance,
            .repair = OfflineVerify::RepairKind::None,
            .message = tr("Instance is currently running; repair is disabled until it closes."),
            .launchBlocker = false,
        });
    }

    auto* pack = inst->getPackProfile();
    const auto profile = pack ? pack->getProfile() : nullptr;
    if (!profile) {
        m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
            .targetId = targetId,
            .targetLabel = targetLabel,
            .category = OfflineVerify::CheckCategory::Metadata,
            .severity = OfflineVerify::IssueSeverity::Error,
            .kind = OfflineVerify::IssueKind::MissingMeta,
            .repair = OfflineVerify::RepairKind::RedownloadOnline,
            .message = tr("Failed to construct launch profile from offline metadata."),
            .launchBlocker = true,
        });
        return;
    }

    // Surface metadata/component resolution errors
    if (const QString err = pack->lastUpdateError(); !err.isEmpty()) {
        m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
            .targetId = targetId,
            .targetLabel = targetLabel,
            .category = OfflineVerify::CheckCategory::Metadata,
            .severity = OfflineVerify::IssueSeverity::Error,
            .kind = OfflineVerify::IssueKind::MissingMeta,
            .repair = OfflineVerify::RepairKind::RedownloadOnline,
            .message = err,
            .launchBlocker = true,
        });
    }

    const auto ctx = inst->runtimeContext();
    const QString localLibPath = inst->getLocalLibraryPath();

    OfflineVerify::addLibraryArtifacts(profile->getLibraries(), ctx, localLibPath, targetId, targetLabel,
                                       OfflineVerify::CheckCategory::Library, true, m_expectedFiles);
    if (auto mainJar = profile->getMainJar()) {
        OfflineVerify::addLibraryArtifacts({ mainJar }, ctx, localLibPath, targetId, targetLabel,
                                           OfflineVerify::CheckCategory::Library, true, m_expectedFiles);
    }
    OfflineVerify::addLibraryArtifacts(profile->getNativeLibraries(), ctx, localLibPath, targetId, targetLabel,
                                       OfflineVerify::CheckCategory::Native, true, m_expectedFiles);
    OfflineVerify::addLibraryArtifacts(profile->getMavenFiles(), ctx, localLibPath, targetId, targetLabel,
                                       OfflineVerify::CheckCategory::Library, true, m_expectedFiles);

    QList<LibraryPtr> agentLibs;
    for (const auto& agent : profile->getAgents()) {
        if (agent.library) {
            agentLibs.append(agent.library);
        }
    }
    OfflineVerify::addLibraryArtifacts(agentLibs, ctx, localLibPath, targetId, targetLabel,
                                       OfflineVerify::CheckCategory::JavaAgent, true, m_expectedFiles);
    OfflineVerify::addLibraryArtifacts(profile->getJarMods(), ctx, inst->jarModsDir(), targetId, targetLabel,
                                       OfflineVerify::CheckCategory::JarMod, true, m_expectedFiles);

    // Legacy FML libraries
    if (profile->hasTrait(QStringLiteral("legacyFML")) && pack->getComponent(QStringLiteral("net.minecraftforge"))) {
        const QString mcVer = pack->getComponentVersion(QStringLiteral("net.minecraft"));
        if (g_VersionFilterData.fmlLibsMapping.contains(mcVer)) {
            for (const auto& fml : g_VersionFilterData.fmlLibsMapping.value(mcVer)) {
                OfflineVerify::ExpectedFile ef;
                ef.targetId = targetId;
                ef.targetLabel = targetLabel;
                ef.category = OfflineVerify::CheckCategory::LegacyFml;
                ef.path = QFileInfo(FS::PathCombine(inst->libDir(), fml.filename)).absoluteFilePath();
                ef.altPath = QDir(QStringLiteral("cache/fmllibs")).absoluteFilePath(fml.filename);
                ef.expectedSha1 = fml.checksum.toLower();
                ef.allowDirectory = false;
                ef.checkZip = true;
                ef.launchBlockerIfBad = true;
                m_expectedFiles.append(ef);
            }
        }
    }

    // Assets & virtual/resources copies
    if (auto assets = profile->getMinecraftAssets()) {
        OfflineVerify::addAssetsForProfile(assets->id, inst->resourcesDir(), targetId, targetLabel, true, false, m_expectedFiles,
                                           m_report.findings);
    }

    // Java runtime spec — preserve empty string when OverrideJavaLocation is enabled!
    QString overrideJava;
    if (inst->settings()->get(QStringLiteral("OverrideJavaLocation")).toBool()) {
        overrideJava = inst->settings()->get(QStringLiteral("JavaPath")).toString();
        if (overrideJava.isNull()) {
            overrideJava = QStringLiteral("");
        }
    }
    const bool isAutoJava = inst->settings()->get(QStringLiteral("AutomaticJava")).toBool();
    m_javaSpecs.append(OfflineVerify::resolveJavaSpecForProfile(*profile, targetId, targetLabel, overrideJava, isAutoJava));

    // Forge/NeoForge processors are NOT executed during passive verify; surface as opt-in repair.
    if (OfflineReadiness::needsForgeProcessors(*profile)) {
        m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
            .targetId = targetId,
            .targetLabel = targetLabel,
            .category = OfflineVerify::CheckCategory::ForgeProcessors,
            .severity = OfflineVerify::IssueSeverity::Info,
            .kind = OfflineVerify::IssueKind::ProcessorUnverified,
            .repair = OfflineVerify::RepairKind::RunForgeProcessors,
            .message = tr("Forge/NeoForge processor outputs cannot be passively verified. Use \"Run Forge Processors\" to verify/regenerate."),
            .launchBlocker = false,
        });
    }
}

void OfflineVerifyTask::snapshotArchiveMarkers()
{
    const RuntimeContext ctx = OfflineVerify::buildHostRuntimeContext();

    for (const auto& marker : m_markers) {
        if (m_cancelled->load(std::memory_order_relaxed)) {
            return;
        }
        ++m_report.targetsChecked;
        const QString targetId = QStringLiteral("archive:%1@%2/%3").arg(marker.uid, marker.mcVersion, marker.version);
        const QString targetLabel =
            marker.uid == QLatin1String("net.minecraft")
                ? tr("Archive: Minecraft %1").arg(marker.version)
                : tr("Archive: %1 %2 (MC %3)").arg(marker.uid, marker.version, marker.mcVersion);

        const QString currentHash = OfflineCacheUtils::computeMetaHash(marker.uid, marker.version, marker.mcVersion);
        if (currentHash.isEmpty()) {
            m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
                .targetId = targetId,
                .targetLabel = targetLabel,
                .category = OfflineVerify::CheckCategory::Metadata,
                .severity = OfflineVerify::IssueSeverity::Error,
                .kind = OfflineVerify::IssueKind::MissingMeta,
                .repair = OfflineVerify::RepairKind::RedownloadOnline,
                .path = OfflineVerify::metaFilePath(marker.uid, marker.version),
                .message = tr("Cached metadata file is missing or unreadable."),
                .launchBlocker = false,
            });
            continue;
        }
        if (currentHash != marker.metaHash) {
            m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
                .targetId = targetId,
                .targetLabel = targetLabel,
                .category = OfflineVerify::CheckCategory::Metadata,
                .severity = OfflineVerify::IssueSeverity::Warning,
                .kind = OfflineVerify::IssueKind::StaleMarker,
                .repair = OfflineVerify::RepairKind::RedownloadOnline,
                .path = OfflineVerify::metaFilePath(marker.uid, marker.version),
                .message = tr("Metadata changed since this version was marked cached (marker is stale, not necessarily corrupt)."),
                .launchBlocker = false,
            });
        }

        QList<VersionFilePtr> files;
        QString loadErr;
        auto primary = OfflineVerify::loadMetaVersionFile(marker.uid, marker.version, &loadErr);
        if (!primary) {
            m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
                .targetId = targetId,
                .targetLabel = targetLabel,
                .category = OfflineVerify::CheckCategory::Metadata,
                .severity = OfflineVerify::IssueSeverity::Error,
                .kind = OfflineVerify::IssueKind::InvalidJson,
                .repair = OfflineVerify::RepairKind::RedownloadOnline,
                .path = OfflineVerify::metaFilePath(marker.uid, marker.version),
                .message = loadErr,
                .launchBlocker = false,
            });
            continue;
        }
        files.append(primary);

        if (marker.uid != QLatin1String("net.minecraft") && !marker.mcVersion.isEmpty()) {
            auto mcFile = OfflineVerify::loadMetaVersionFile(QStringLiteral("net.minecraft"), marker.mcVersion, &loadErr);
            if (!mcFile) {
                m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
                    .targetId = targetId,
                    .targetLabel = targetLabel,
                    .category = OfflineVerify::CheckCategory::Metadata,
                    .severity = OfflineVerify::IssueSeverity::Error,
                    .kind = OfflineVerify::IssueKind::MissingMeta,
                    .repair = OfflineVerify::RepairKind::RedownloadOnline,
                    .path = OfflineVerify::metaFilePath(QStringLiteral("net.minecraft"), marker.mcVersion),
                    .message = loadErr,
                    .launchBlocker = false,
                });
                continue;
            }
            files.append(mcFile);
        }

        QSet<QString> seen;
        seen.insert(QStringLiteral("%1/%2").arg(marker.uid, marker.version));
        if (marker.uid != QLatin1String("net.minecraft") && !marker.mcVersion.isEmpty()) {
            seen.insert(QStringLiteral("net.minecraft/%1").arg(marker.mcVersion));
        }

        for (int i = 0; i < files.size(); ++i) {
            for (const auto& req : files.at(i)->m_requires) {
                QString depVer = !req.equalsVersion.isEmpty() ? req.equalsVersion : req.suggests;
                if (depVer.isEmpty() && !marker.mcVersion.isEmpty()
                    && (req.uid == QLatin1String("net.fabricmc.intermediary") || req.uid == QLatin1String("org.quiltmc.hashed"))) {
                    depVer = marker.mcVersion;
                }
                if (depVer.isEmpty()) {
                    continue;
                }
                const QString depKey = QStringLiteral("%1/%2").arg(req.uid, depVer);
                if (seen.contains(depKey)) {
                    continue;
                }
                seen.insert(depKey);
                QString depErr;
                auto depFile = OfflineVerify::loadMetaVersionFile(req.uid, depVer, &depErr);
                if (!depFile) {
                    m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
                        .targetId = targetId,
                        .targetLabel = targetLabel,
                        .category = OfflineVerify::CheckCategory::Metadata,
                        .severity = OfflineVerify::IssueSeverity::Error,
                        .kind = OfflineVerify::IssueKind::MissingMeta,
                        .repair = OfflineVerify::RepairKind::RedownloadOnline,
                        .path = OfflineVerify::metaFilePath(req.uid, depVer),
                        .message = depErr,
                        .launchBlocker = false,
                    });
                    continue;
                }
                files.append(depFile);
            }
        }

        std::stable_sort(files.begin(), files.end(), [](const VersionFilePtr& a, const VersionFilePtr& b) {
            if (a->uid == QLatin1String("net.minecraft") && b->uid != QLatin1String("net.minecraft")) {
                return true;
            }
            if (b->uid == QLatin1String("net.minecraft") && a->uid != QLatin1String("net.minecraft")) {
                return false;
            }
            return a->order < b->order;
        });

        LaunchProfile profile;
        for (const auto& vf : files) {
            vf->applyTo(&profile, ctx);
        }

        OfflineVerify::addLibraryArtifacts(profile.getLibraries(), ctx, {}, targetId, targetLabel,
                                           OfflineVerify::CheckCategory::Library, false, m_expectedFiles);
        if (auto mainJar = profile.getMainJar()) {
            OfflineVerify::addLibraryArtifacts({ mainJar }, ctx, {}, targetId, targetLabel,
                                               OfflineVerify::CheckCategory::Library, false, m_expectedFiles);
        }
        OfflineVerify::addLibraryArtifacts(profile.getNativeLibraries(), ctx, {}, targetId, targetLabel,
                                           OfflineVerify::CheckCategory::Native, false, m_expectedFiles);
        OfflineVerify::addLibraryArtifacts(profile.getMavenFiles(), ctx, {}, targetId, targetLabel,
                                           OfflineVerify::CheckCategory::Library, false, m_expectedFiles);

        // For archive entries, legacy FML libraries live in cache/fmllibs
        if (profile.hasTrait(QStringLiteral("legacyFML")) && marker.uid == QLatin1String("net.minecraftforge")) {
            const QString mcVer = marker.mcVersion;
            if (g_VersionFilterData.fmlLibsMapping.contains(mcVer)) {
                for (const auto& fml : g_VersionFilterData.fmlLibsMapping.value(mcVer)) {
                    OfflineVerify::ExpectedFile ef;
                    ef.targetId = targetId;
                    ef.targetLabel = targetLabel;
                    ef.category = OfflineVerify::CheckCategory::LegacyFml;
                    ef.path = QDir(QStringLiteral("cache/fmllibs")).absoluteFilePath(fml.filename);
                    ef.expectedSha1 = fml.checksum.toLower();
                    ef.allowDirectory = false;
                    ef.checkZip = true;
                    ef.launchBlockerIfBad = false;
                    m_expectedFiles.append(ef);
                }
            }
        }

        if (auto assets = profile.getMinecraftAssets()) {
            OfflineVerify::addAssetsForProfile(assets->id, {}, targetId, targetLabel, false, true, m_expectedFiles, m_report.findings);
        }

        if (marker.hasJava) {
            m_javaSpecs.append(OfflineVerify::resolveJavaSpecForProfile(profile, targetId, targetLabel, {}));
        }

        if (OfflineReadiness::needsForgeProcessors(profile)) {
            m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
                .targetId = targetId,
                .targetLabel = targetLabel,
                .category = OfflineVerify::CheckCategory::ForgeProcessors,
                .severity = OfflineVerify::IssueSeverity::Info,
                .kind = OfflineVerify::IssueKind::ProcessorUnverified,
                .repair = OfflineVerify::RepairKind::None,
                .message = tr("Forge/NeoForge processor outputs for archive targets cannot be passively verified."),
                .launchBlocker = false,
            });
        }
    }
}

void OfflineVerifyTask::startWorkerPhase()
{
    if (!isRunning() || m_cancelled->load(std::memory_order_relaxed)) {
        return;
    }

    m_report.filesChecked = static_cast<int>(m_expectedFiles.size());
    setStatus(m_options.deep ? tr("Deep verifying %1 file(s) (SHA-1 & ZIP)...").arg(m_expectedFiles.size())
                             : tr("Verifying %1 file(s)...").arg(m_expectedFiles.size()));

    auto files = m_expectedFiles;
    const bool deep = m_options.deep;
    auto cancelled = m_cancelled;
    const uint64_t runId = m_runId;
    QPointer<OfflineVerifyTask> self(this);

    (void)QtConcurrent::run([self, files = std::move(files), deep, cancelled, runId]() {
        int uniqueCount = 0;
        auto findings = OfflineVerify::verifyExpectedFiles(
            files, deep, cancelled, &uniqueCount, [self, runId](int done, int total) {
                QMetaObject::invokeMethod(
                    self,
                    [self, runId, done, total] {
                        if (!self || runId != self->m_runId || !self->isRunning()) {
                            return;
                        }
                        self->setProgress(done, std::max(1, total));
                    },
                    Qt::QueuedConnection);
            });

        QMetaObject::invokeMethod(
            self,
            [self, runId, findings = std::move(findings), uniqueCount]() mutable {
                if (!self || runId != self->m_runId || !self->isRunning()) {
                    return;
                }
                self->m_report.uniqueFilesChecked = uniqueCount;
                self->m_report.findings.append(findings);
                if (self->m_cancelled->load(std::memory_order_relaxed)) {
                    self->m_report.aborted = true;
                    self->emitAborted();
                    return;
                }
                self->startJavaCheckPhase();
            },
            Qt::QueuedConnection);
    });
}

void OfflineVerifyTask::startJavaCheckPhase()
{
    m_javaIndex = 0;
    checkNextJava();
}

void OfflineVerifyTask::checkNextJava()
{
    if (!isRunning() || m_cancelled->load(std::memory_order_relaxed)) {
        return;
    }
    if (m_javaIndex >= m_javaSpecs.size()) {
        finishVerification();
        return;
    }

    const auto spec = m_javaSpecs.at(m_javaIndex++);
    setStatus(tr("Checking Java runtime for %1...").arg(spec.targetLabel));

    auto* app = APPLICATION_DYN;
    const bool canAutoDownloadJava =
        spec.targetId.startsWith(QLatin1String("archive:"))
        || (app && app->settings()->get(QStringLiteral("AutomaticJavaSwitch")).toBool()
            && app->settings()->get(QStringLiteral("AutomaticJavaDownload")).toBool());
    const OfflineVerify::RepairKind javaRepair =
        (!spec.isOverride && canAutoDownloadJava) ? OfflineVerify::RepairKind::ReinstallJavaOnline : OfflineVerify::RepairKind::Manual;

    if (spec.isMissing) {
        m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
            .targetId = spec.targetId,
            .targetLabel = spec.targetLabel,
            .category = OfflineVerify::CheckCategory::Java,
            .severity = OfflineVerify::IssueSeverity::Error,
            .kind = OfflineVerify::IssueKind::MissingJava,
            .repair = javaRepair,
            .path = spec.javaExe,
            .message = spec.reason,
            .launchBlocker = !spec.targetId.startsWith(QLatin1String("archive:")),
        });
        checkNextJava();
        return;
    }

    if (!Java::looksComplete(spec.javaExe)) {
        m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
            .targetId = spec.targetId,
            .targetLabel = spec.targetLabel,
            .category = OfflineVerify::CheckCategory::Java,
            .severity = OfflineVerify::IssueSeverity::Error,
            .kind = OfflineVerify::IssueKind::DamagedJava,
            .repair = javaRepair,
            .path = spec.javaExe,
            .message = tr("Java runtime appears incomplete or damaged (missing core VM/library files)."),
            .launchBlocker = !spec.targetId.startsWith(QLatin1String("archive:")),
        });
        checkNextJava();
        return;
    }

    if (!m_options.deep && !m_options.checkJavaRuntime) {
        checkNextJava();
        return;
    }

    // Check JavaCheck availability explicitly — Java::checkRuntime returns true when the checker JAR is missing!
    if (JavaUtils::getJavaCheckPath().isEmpty()) {
        m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
            .targetId = spec.targetId,
            .targetLabel = spec.targetLabel,
            .category = OfflineVerify::CheckCategory::Java,
            .severity = OfflineVerify::IssueSeverity::Warning,
            .kind = OfflineVerify::IssueKind::UnverifiedJava,
            .repair = OfflineVerify::RepairKind::Manual,
            .path = spec.javaExe,
            .message = tr("Cannot execute Java probe because JavaCheck.jar is missing from the launcher installation."),
            .launchBlocker = false,
        });
        checkNextJava();
        return;
    }

    const uint64_t runId = m_runId;
    Java::checkRuntime(spec.javaExe, this, [this, spec, runId, javaRepair](bool works) {
        if (runId != m_runId || !isRunning() || m_cancelled->load(std::memory_order_relaxed)) {
            return;
        }
        if (!works) {
            m_report.findings.append(OfflineVerify::OfflineVerifyFinding{
                .targetId = spec.targetId,
                .targetLabel = spec.targetLabel,
                .category = OfflineVerify::CheckCategory::Java,
                .severity = OfflineVerify::IssueSeverity::Error,
                .kind = OfflineVerify::IssueKind::DamagedJava,
                .repair = javaRepair,
                .path = spec.javaExe,
                .message = tr("Java runtime failed to execute."),
                .launchBlocker = !spec.targetId.startsWith(QLatin1String("archive:")),
            });
        }
        checkNextJava();
    });
}

void OfflineVerifyTask::finishVerification()
{
    setProgress(100, 100);
    setStatus(m_report.summaryText());
    emitSucceeded();
}
