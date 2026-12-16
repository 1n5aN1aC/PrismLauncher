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

#include <QString>

namespace OfflineCacheUtils {

//! Returns true if (uid, version) was successfully cached for offline use and its metadata file exists.
bool isVersionCached(const QString& uid, const QString& version);

//! Records (uid, version) as successfully cached for offline use.
void markVersionCached(const QString& uid, const QString& version);

//! Clears all offline-cached markers (e.g., when clearing metadata cache).
void clearMarkers();

}  // namespace OfflineCacheUtils
