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

#include "OfflineCacheUtils.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QMutex>
#include <QMutexLocker>
#include <QSaveFile>
#include <QSet>

#include "Application.h"
#include "FileSystem.h"
#include "RuntimeContext.h"
#include "SysInfo.h"
#include "java/JavaInstall.h"
#include "java/JavaInstallList.h"
#include "java/JavaUtils.h"
#include "minecraft/AssetsUtils.h"
#include "minecraft/LaunchProfile.h"
#include "minecraft/MojangDownloadInfo.h"
#include "minecraft/OneSixVersionFormat.h"
#include "minecraft/VersionFile.h"

namespace OfflineCacheUtils {

namespace {

struct MarkerEntry {
    QString metaHash;
    bool hasJava = false;
};

struct CacheKey {
    QString uid;
    QString mcVersion;
    QString version;

    bool operator==(const CacheKey& other) const
    {
        return uid == other.uid && mcVersion == other.mcVersion && version == other.version;
    }
};

size_t qHash(const CacheKey& key, size_t seed = 0)
{
    return qHashMulti(seed, key.uid, key.mcVersion, key.version);
}

QMutex g_mutex;
bool g_loaded = false;
uint64_t g_generation = 0;
QMap<QString, QMap<QString, MarkerEntry>> g_markers;
QHash<CacheKey, CacheStatus> g_verified;
QHash<QString, bool> g_verifiedAssets;

QString markerFilePath()
{
    return QDir(QStringLiteral("cache")).absoluteFilePath(QStringLiteral("offline_cached.json"));
}

QString metaFilePath(const QString& uid, const QString& version)
{
    return QDir(QStringLiteral("meta")).absoluteFilePath(QStringLiteral("%1/%2.json").arg(uid, version));
}

QString storageKeyFor(const QString& uid, const QString& mcVersion)
{
    if (uid == QLatin1String("net.minecraft") || mcVersion.isEmpty()) {
        return uid;
    }
    return QStringLiteral("%1@%2").arg(uid, mcVersion);
}

QString effectiveMcVersionFor(const QString& uid, const QString& mcVersion)
{
    return uid == QLatin1String("net.minecraft") ? QString() : mcVersion;
}

QString computeMetaHashInternal(const QString& uid, const QString& version, const QString& mcVersion)
{
    QCryptographicHash hasher(QCryptographicHash::Sha256);

    auto hashFile = [&hasher](const QString& path) -> bool {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            return false;
        }
        hasher.addData(file.readAll());
        return true;
    };

    if (!hashFile(metaFilePath(uid, version))) {
        return {};
    }
    if (uid != QLatin1String("net.minecraft") && !mcVersion.isEmpty()) {
        if (!hashFile(metaFilePath(QStringLiteral("net.minecraft"), mcVersion))) {
            return {};
        }
    }

    return QString::fromLatin1(hasher.result().toHex());
}

VersionFilePtr loadVersionFile(const QString& uid, const QString& version)
{
    const QString path = metaFilePath(uid, version);
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    QJsonParseError parseError;
    const auto doc = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || doc.isNull()) {
        return {};
    }
    auto res = OneSixVersionFormat::versionFileFromJson(doc, QStringLiteral("%1/%2.json").arg(uid, version), false);
    if (!res) {
        return {};
    }
    return res.value();
}

RuntimeContext buildRuntimeContext()
{
    RuntimeContext ctx;
    ctx.javaRealArchitecture = SysInfo::useQTForArch();
    const QString mapped = ctx.mappedJavaRealArchitecture();
    ctx.javaArchitecture = (mapped == QLatin1String("x86") || mapped == QLatin1String("arm32"))
                               ? QStringLiteral("32")
                               : QStringLiteral("64");
    return ctx;
}

bool verifyLibrariesForProfile(const QList<VersionFilePtr>& files, const RuntimeContext& ctx)
{
    LaunchProfile profile;
    // Apply net.minecraft / base components first, then loaders by order
    QList<VersionFilePtr> ordered = files;
    std::stable_sort(ordered.begin(), ordered.end(), [](const VersionFilePtr& a, const VersionFilePtr& b) {
        if (a->uid == QLatin1String("net.minecraft") && b->uid != QLatin1String("net.minecraft")) {
            return true;
        }
        if (b->uid == QLatin1String("net.minecraft") && a->uid != QLatin1String("net.minecraft")) {
            return false;
        }
        return a->order < b->order;
    });
    for (const auto& vf : ordered) {
        vf->applyTo(&profile, ctx);
    }

    QStringList jars;
    QStringList natives;
    profile.getLibraryFiles(ctx, jars, natives, {}, {}, false);
    QStringList toCheck = jars + natives;

    auto addMavenLibs = [&ctx, &toCheck](const QList<LibraryPtr>& libs) {
        for (const auto& lib : libs) {
            if (!lib || !lib->isActive(ctx)) {
                continue;
            }
            QStringList libJars, libNative, libNative32, libNative64;
            lib->getApplicableFiles(ctx, libJars, libNative, libNative32, libNative64, {});
            toCheck += libJars + libNative;
            toCheck += (ctx.javaArchitecture == QLatin1String("32")) ? libNative32 : libNative64;
        }
    };
    addMavenLibs(profile.getMavenFiles());
    for (const auto& agent : profile.getAgents()) {
        if (agent.library) {
            addMavenLibs({ agent.library });
        }
    }

    toCheck.removeDuplicates();
    for (const QString& path : toCheck) {
        const QFileInfo info(path);
        if (!info.exists() || (info.isFile() && info.size() == 0)) {
            return false;
        }
    }
    return true;
}

bool verifyAssetsForFiles(const QList<VersionFilePtr>& files, uint64_t generation)
{
    QString assetsId;
    for (const auto& vf : files) {
        if (vf->mojangAssetIndex && !vf->mojangAssetIndex->id.isEmpty()) {
            assetsId = vf->mojangAssetIndex->id;
            break;
        }
        if (!vf->assets.isEmpty()) {
            assetsId = vf->assets;
            break;
        }
    }
    if (assetsId.isEmpty()) {
        return true;
    }

    {
        QMutexLocker lock(&g_mutex);
        const auto assetIt = g_verifiedAssets.constFind(assetsId);
        if (assetIt != g_verifiedAssets.constEnd()) {
            return assetIt.value();
        }
    }

    const QString indexPath = QDir(QStringLiteral("assets/indexes")).absoluteFilePath(assetsId + QStringLiteral(".json"));
    AssetsIndex index;
    bool ok = QFileInfo::exists(indexPath) && AssetsUtils::loadAssetsIndexJson(assetsId, indexPath, index);
    if (ok) {
        for (auto it = index.objects.cbegin(); it != index.objects.cend(); ++it) {
            const QFileInfo objInfo(it->getLocalPath());
            if (!objInfo.isFile() || objInfo.size() != it->size) {
                ok = false;
                break;
            }
        }
    }

    {
        QMutexLocker lock(&g_mutex);
        if (generation == g_generation) {
            g_verifiedAssets.insert(assetsId, ok);
        }
    }
    return ok;
}

bool verifyJavaForFiles(const QList<VersionFilePtr>& files)
{
    QString compatibleName;
    QList<int> compatibleMajors;
    for (const auto& vf : files) {
        if (!vf->compatibleJavaName.isEmpty()) {
            compatibleName = vf->compatibleJavaName;
        }
        if (!vf->compatibleJavaMajors.isEmpty()) {
            compatibleMajors = vf->compatibleJavaMajors;
        }
    }

    auto* app = APPLICATION_DYN;
    const QString javaRoot = app ? app->javaPath() : QDir(QStringLiteral("java")).absolutePath();

    if (!compatibleName.isEmpty()) {
        const QString exePath = FS::PathCombine(javaRoot, compatibleName, QStringLiteral("bin"), JavaUtils::javaExecutable);
        return QFileInfo::exists(exePath);
    }

    if (app && !compatibleMajors.isEmpty()) {
        if (auto* javalist = app->javalist(); javalist && javalist->isLoaded()) {
            for (int i = 0; i < javalist->count(); ++i) {
                const auto install = std::dynamic_pointer_cast<JavaInstall>(javalist->at(i));
                if (install && compatibleMajors.contains(install->id.major()) && QFileInfo::exists(install->path)) {
                    return true;
                }
            }
        }
    }

    return compatibleName.isEmpty() && compatibleMajors.isEmpty();
}

void ensureLoadedLocked()
{
    if (g_loaded) {
        return;
    }
    g_loaded = true;
    g_markers.clear();
    g_verified.clear();

    QFile file(markerFilePath());
    if (!file.open(QIODevice::ReadOnly)) {
        return;
    }
    const auto doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject()) {
        return;
    }
    const auto root = doc.object();
    for (auto it = root.begin(); it != root.end(); ++it) {
        if (!it.value().isObject()) {
            continue;
        }
        auto& versions = g_markers[it.key()];
        const auto obj = it.value().toObject();
        for (auto verIt = obj.begin(); verIt != obj.end(); ++verIt) {
            if (!verIt.value().isObject()) {
                continue;
            }
            const auto entryObj = verIt.value().toObject();
            MarkerEntry entry;
            entry.metaHash = entryObj.value(QStringLiteral("metaHash")).toString();
            entry.hasJava = entryObj.value(QStringLiteral("hasJava")).toBool(false);
            if (!entry.metaHash.isEmpty()) {
                versions.insert(verIt.key(), entry);
            }
        }
    }
}

void saveLocked()
{
    QJsonObject root;
    for (auto it = g_markers.cbegin(); it != g_markers.cend(); ++it) {
        if (it.value().isEmpty()) {
            continue;
        }
        QJsonObject versionsObj;
        for (auto verIt = it.value().cbegin(); verIt != it.value().cend(); ++verIt) {
            QJsonObject entryObj;
            entryObj.insert(QStringLiteral("metaHash"), verIt.value().metaHash);
            entryObj.insert(QStringLiteral("hasJava"), verIt.value().hasJava);
            versionsObj.insert(verIt.key(), entryObj);
        }
        root.insert(it.key(), versionsObj);
    }

    const QString path = markerFilePath();
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (file.open(QIODevice::WriteOnly)) {
        file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
        file.commit();
    }
}

void removeMarkerLocked(const QString& storageKey, const QString& version)
{
    auto it = g_markers.find(storageKey);
    if (it != g_markers.end()) {
        it->remove(version);
        if (it->isEmpty()) {
            g_markers.erase(it);
        }
        saveLocked();
    }
}

CacheStatus verifyEntryLocked(const QString& uid, const QString& version, const QString& mcVersion, const MarkerEntry& marker, uint64_t generation)
{
    const QString currentHash = computeMetaHashInternal(uid, version, mcVersion);
    if (currentHash.isEmpty() || currentHash != marker.metaHash) {
        return CacheStatus::NotCached;
    }

    QList<VersionFilePtr> files;
    auto primary = loadVersionFile(uid, version);
    if (!primary) {
        return CacheStatus::NotCached;
    }
    files.append(primary);

    if (uid != QLatin1String("net.minecraft") && !mcVersion.isEmpty()) {
        auto mcFile = loadVersionFile(QStringLiteral("net.minecraft"), mcVersion);
        if (!mcFile) {
            return CacheStatus::NotCached;
        }
        files.append(mcFile);
    }

    // Load required dependency metadata files (e.g., intermediary, lwjgl3)
    QSet<QString> seenMeta;
    seenMeta.insert(QStringLiteral("%1/%2").arg(uid, version));
    if (uid != QLatin1String("net.minecraft") && !mcVersion.isEmpty()) {
        seenMeta.insert(QStringLiteral("net.minecraft/%1").arg(mcVersion));
    }
    for (int i = 0; i < files.size(); ++i) {
        const auto reqs = files.at(i)->m_requires;
        for (const auto& req : reqs) {
            QString depVer = !req.equalsVersion.isEmpty() ? req.equalsVersion : req.suggests;
            if (depVer.isEmpty() && !mcVersion.isEmpty()
                && (req.uid == QLatin1String("net.fabricmc.intermediary") || req.uid == QLatin1String("org.quiltmc.hashed"))) {
                depVer = mcVersion;
            }
            if (depVer.isEmpty()) {
                continue;
            }
            const QString reqKey = QStringLiteral("%1/%2").arg(req.uid, depVer);
            if (seenMeta.contains(reqKey)) {
                continue;
            }
            seenMeta.insert(reqKey);
            if (!QFileInfo::exists(metaFilePath(req.uid, depVer))) {
                return CacheStatus::NotCached;
            }
            if (auto reqFile = loadVersionFile(req.uid, depVer)) {
                files.append(reqFile);
            } else {
                return CacheStatus::NotCached;
            }
        }
    }

    const RuntimeContext ctx = buildRuntimeContext();
    if (!verifyLibrariesForProfile(files, ctx)) {
        return CacheStatus::NotCached;
    }

    if (!verifyAssetsForFiles(files, generation)) {
        return CacheStatus::NotCached;
    }

    if (!marker.hasJava || !verifyJavaForFiles(files)) {
        return CacheStatus::CachedNoJava;
    }

    return CacheStatus::Cached;
}

}  // namespace

QList<CachedMarker> listMarkers()
{
    QMutexLocker lock(&g_mutex);
    ensureLoadedLocked();

    QList<CachedMarker> result;
    for (auto it = g_markers.cbegin(); it != g_markers.cend(); ++it) {
        const QString storageKey = it.key();
        QString uid = storageKey;
        QString mcVersion;
        if (const qsizetype atPos = storageKey.indexOf(QLatin1Char('@')); atPos > 0) {
            uid = storageKey.left(atPos);
            mcVersion = storageKey.mid(atPos + 1);
        }
        for (auto verIt = it.value().cbegin(); verIt != it.value().cend(); ++verIt) {
            result.append(CachedMarker{
                .uid = uid,
                .mcVersion = mcVersion,
                .version = verIt.key(),
                .metaHash = verIt.value().metaHash,
                .hasJava = verIt.value().hasJava,
            });
        }
    }
    return result;
}

QString computeMetaHash(const QString& uid, const QString& version, const QString& mcVersion)
{
    return computeMetaHashInternal(uid, version, effectiveMcVersionFor(uid, mcVersion));
}

CacheStatus versionCacheStatus(const QString& uid, const QString& version, const QString& mcVersion)
{
    if (uid.isEmpty() || version.isEmpty()) {
        return CacheStatus::NotCached;
    }

    const QString effectiveMc = effectiveMcVersionFor(uid, mcVersion);
    const QString storageKey = storageKeyFor(uid, effectiveMc);
    const CacheKey cacheKey{ uid, effectiveMc, version };

    MarkerEntry marker;
    uint64_t generation = 0;
    {
        QMutexLocker lock(&g_mutex);
        ensureLoadedLocked();

        const auto storageIt = g_markers.constFind(storageKey);
        if (storageIt == g_markers.constEnd()) {
            return CacheStatus::NotCached;
        }
        const auto markerIt = storageIt->constFind(version);
        if (markerIt == storageIt->constEnd()) {
            return CacheStatus::NotCached;
        }

        const auto verifiedIt = g_verified.constFind(cacheKey);
        if (verifiedIt != g_verified.constEnd()) {
            return verifiedIt.value();
        }
        marker = markerIt.value();
        generation = g_generation;
    }

    const CacheStatus status = verifyEntryLocked(uid, version, effectiveMc, marker, generation);

    QMutexLocker lock(&g_mutex);
    if (generation == g_generation) {
        if (status == CacheStatus::NotCached) {
            removeMarkerLocked(storageKey, version);
        }
        g_verified.insert(cacheKey, status);
    }
    return status;
}

bool isVersionCached(const QString& uid, const QString& version, const QString& mcVersion)
{
    return versionCacheStatus(uid, version, mcVersion) != CacheStatus::NotCached;
}

void markVersionCached(const QString& uid, const QString& version, const QString& mcVersion, bool hasJava)
{
    if (uid.isEmpty() || version.isEmpty()) {
        return;
    }

    const QString effectiveMc = effectiveMcVersionFor(uid, mcVersion);
    const QString storageKey = storageKeyFor(uid, effectiveMc);
    const QString metaHash = computeMetaHashInternal(uid, version, effectiveMc);
    if (metaHash.isEmpty()) {
        return;
    }

    QMutexLocker lock(&g_mutex);
    ensureLoadedLocked();
    ++g_generation;
    g_markers[storageKey].insert(version, MarkerEntry{ metaHash, hasJava });
    saveLocked();
    g_verified.remove(CacheKey{ uid, effectiveMc, version });
    g_verifiedAssets.clear();
}

void clearMarkers()
{
    QMutexLocker lock(&g_mutex);
    ++g_generation;
    g_loaded = true;
    g_markers.clear();
    g_verified.clear();
    g_verifiedAssets.clear();
    QFile::remove(markerFilePath());
}

void invalidateVerificationCache()
{
    QMutexLocker lock(&g_mutex);
    ++g_generation;
    g_verified.clear();
    g_verifiedAssets.clear();
}

}  // namespace OfflineCacheUtils
