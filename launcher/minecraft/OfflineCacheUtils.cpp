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

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QMutex>
#include <QMutexLocker>
#include <QSaveFile>
#include <QSet>

namespace OfflineCacheUtils {

namespace {

QMutex g_mutex;
bool g_loaded = false;
QMap<QString, QSet<QString>> g_markers;

QString markerFilePath()
{
    return QDir(QStringLiteral("cache")).absoluteFilePath(QStringLiteral("offline_cached.json"));
}

void ensureLoadedLocked()
{
    if (g_loaded) {
        return;
    }
    g_loaded = true;
    g_markers.clear();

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
        if (!it.value().isArray()) {
            continue;
        }
        auto& versions = g_markers[it.key()];
        for (const auto& val : it.value().toArray()) {
            if (val.isString()) {
                versions.insert(val.toString());
            }
        }
    }
}

void saveLocked()
{
    QJsonObject root;
    for (auto it = g_markers.cbegin(); it != g_markers.cend(); ++it) {
        QJsonArray arr;
        for (const QString& ver : it.value()) {
            arr.append(ver);
        }
        root.insert(it.key(), arr);
    }

    const QString path = markerFilePath();
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (file.open(QIODevice::WriteOnly)) {
        file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
        file.commit();
    }
}

}  // namespace

bool isVersionCached(const QString& uid, const QString& version)
{
    if (uid.isEmpty() || version.isEmpty()) {
        return false;
    }
    QMutexLocker lock(&g_mutex);
    ensureLoadedLocked();
    if (!g_markers.value(uid).contains(version)) {
        return false;
    }
    const QString metaPath = QDir(QStringLiteral("meta")).absoluteFilePath(QStringLiteral("%1/%2.json").arg(uid, version));
    return QFileInfo::exists(metaPath);
}

void markVersionCached(const QString& uid, const QString& version)
{
    if (uid.isEmpty() || version.isEmpty()) {
        return;
    }
    QMutexLocker lock(&g_mutex);
    ensureLoadedLocked();
    g_markers[uid].insert(version);
    saveLocked();
}

void clearMarkers()
{
    QMutexLocker lock(&g_mutex);
    g_loaded = true;
    g_markers.clear();
    QFile::remove(markerFilePath());
}

}  // namespace OfflineCacheUtils
