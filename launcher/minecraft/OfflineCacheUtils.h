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
#include <QString>

namespace OfflineCacheUtils {

enum class CacheStatus {
    NotCached,
    CachedNoJava,
    Cached,
};

struct CachedMarker {
    QString uid;
    QString mcVersion;
    QString version;
    QString metaHash;
    bool hasJava = false;
};

//! Returns a read-only snapshot of all markers in offline_cached.json without mutating or deleting entries.
QList<CachedMarker> listMarkers();

//! Computes the SHA-256 metadata hash used in offline_cached.json for (uid, version, mcVersion).
//! Returns empty string if required metadata files cannot be read.
QString computeMetaHash(const QString& uid, const QString& version, const QString& mcVersion = {});

//! Returns the offline cache status for (uid, version), optionally scoped to mcVersion for loaders.
//! Never modifies or deletes markers in offline_cached.json.
//! Results are verified once and cached in memory so repeated UI repaints do not hit disk.
CacheStatus versionCacheStatus(const QString& uid, const QString& version, const QString& mcVersion = {});

//! Returns true if (uid, version) is cached for offline use (with or without Java).
bool isVersionCached(const QString& uid, const QString& version, const QString& mcVersion = {});

//! Records (uid, version) as successfully cached for offline use, storing metadata hash and whether Java was included.
//! Also clears remembered non-Cached results in memory so sibling versions recover after a shared repair.
void markVersionCached(const QString& uid, const QString& version, const QString& mcVersion = {}, bool hasJava = false);

//! Clears all offline-cached markers (e.g., when clearing metadata cache).
void clearMarkers();

//! Clears the in-memory verification cache so marked versions are re-checked on next query.
void invalidateVerificationCache();

}  // namespace OfflineCacheUtils
