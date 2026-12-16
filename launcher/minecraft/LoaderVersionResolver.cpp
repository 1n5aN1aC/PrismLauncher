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

#include "LoaderVersionResolver.h"

#include <algorithm>
#include <optional>

#include "Version.h"
#include "meta/Version.h"
#include "meta/VersionList.h"

namespace LoaderVersionResolver {

namespace {

bool listHasRealVersion(const Meta::VersionList::Ptr& list, const QString& version)
{
    const auto& versions = list->versions();
    return std::ranges::any_of(versions, [&version](const Meta::Version::Ptr& v) {
        return v && v->version() == version && (v->rawTime() != 0 || !v->type().isEmpty() || !v->requiredSet().empty());
    });
}

bool matchesMinecraftVersion(const Meta::Version::Ptr& ver, const QString& mcVersion, Meta::Index* index)
{
    if (!ver || (ver->rawTime() == 0 && ver->type().isEmpty() && ver->requiredSet().empty())) {
        return false;
    }
    const auto& reqs = ver->requiredSet();
    for (const auto& req : reqs) {
        if (req.uid == QStringLiteral("net.minecraft")) {
            if (!req.equalsVersion.isEmpty() && req.equalsVersion != mcVersion) {
                return false;
            }
        } else if (req.uid == QStringLiteral("net.fabricmc.intermediary") || req.uid == QStringLiteral("org.quiltmc.hashed")) {
            auto depList = index->get(req.uid);
            const QString targetVer = req.equalsVersion.isEmpty() ? mcVersion : req.equalsVersion;
            if (!listHasRealVersion(depList, targetVer)) {
                return false;
            }
        }
    }
    return true;
}

bool isBetterCandidate(const Meta::Version::Ptr& candidate, const Meta::Version::Ptr& current)
{
    if (!current) {
        return true;
    }
    if (candidate->isRecommended() != current->isRecommended()) {
        return candidate->isRecommended();
    }
    const bool candRelease = (candidate->type() == QStringLiteral("release"));
    const bool currRelease = (current->type() == QStringLiteral("release"));
    if (candRelease != currRelease) {
        return candRelease;
    }
    return candidate->rawTime() > current->rawTime();
}

std::optional<ResolvedLoaderVersion> resolveLatestRecommended(Meta::Index* index, ModLoaderType loader, const QString& mcVersion)
{
    if (!index || mcVersion.isEmpty()) {
        return std::nullopt;
    }
    const QString uid = loader.componentId().value();
    const auto minMc = loader.minGameVersion();
    if (minMc.has_value() && Version(mcVersion) < minMc.value()) {
        return std::nullopt;
    }

    auto vlist = index->get(uid);

    Meta::Version::Ptr best;
    for (const auto& ver : vlist->versions()) {
        if (!matchesMinecraftVersion(ver, mcVersion, index)) {
            continue;
        }
        if (isBetterCandidate(ver, best)) {
            best = ver;
        }
    }

    if (!best) {
        return std::nullopt;
    }

    return ResolvedLoaderVersion{ loader, uid, best->version() };
}

}  // namespace

QList<ModLoaderType> installableLoaders()
{
    QList<ModLoaderType> result;
    for (const auto& loader : ModLoaderType::all()) {
        if (loader.componentId().has_value()) {
            result.append(loader);
        }
    }
    return result;
}

QList<ResolvedLoaderVersion> resolveAllForVersion(Meta::Index* index, const QString& mcVersion)
{
    QList<ResolvedLoaderVersion> results;
    for (const auto& loader : installableLoaders()) {
        if (auto resolved = resolveLatestRecommended(index, loader, mcVersion)) {
            results.append(*resolved);
        }
    }
    return results;
}

}  // namespace LoaderVersionResolver
