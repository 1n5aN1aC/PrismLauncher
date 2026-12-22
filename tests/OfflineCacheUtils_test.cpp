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

#include <QTest>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include "java/JavaUtils.h"
#include "minecraft/OfflineCacheUtils.h"

namespace {

bool writeFile(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    return file.write(data) == data.size();
}

QByteArray makeMinecraftMeta(const QString& version, const QString& jarPath, const QString& libName)
{
    QJsonObject jarArtifact;
    jarArtifact.insert(QStringLiteral("path"), jarPath);
    jarArtifact.insert(QStringLiteral("sha1"), QStringLiteral("0000000000000000000000000000000000000000"));
    jarArtifact.insert(QStringLiteral("size"), 3);
    jarArtifact.insert(QStringLiteral("url"), QStringLiteral("https://example.invalid/client.jar"));
    QJsonObject jarDownloads;
    jarDownloads.insert(QStringLiteral("artifact"), jarArtifact);
    QJsonObject mainJar;
    mainJar.insert(QStringLiteral("name"), QStringLiteral("com.mojang:minecraft:%1:client").arg(version));
    mainJar.insert(QStringLiteral("downloads"), jarDownloads);

    QJsonObject lib;
    lib.insert(QStringLiteral("name"), libName);

    QJsonObject root;
    root.insert(QStringLiteral("formatVersion"), 1);
    root.insert(QStringLiteral("uid"), QStringLiteral("net.minecraft"));
    root.insert(QStringLiteral("version"), version);
    root.insert(QStringLiteral("mainJar"), mainJar);
    root.insert(QStringLiteral("libraries"), QJsonArray{ lib });
    root.insert(QStringLiteral("assets"), QStringLiteral("17"));
    root.insert(QStringLiteral("compatibleJavaName"), QStringLiteral("java-runtime-gamma"));
    return QJsonDocument(root).toJson();
}

QByteArray makeLoaderMeta(const QString& uid, const QString& version, const QString& libName)
{
    QJsonObject lib;
    lib.insert(QStringLiteral("name"), libName);

    QJsonObject root;
    root.insert(QStringLiteral("formatVersion"), 1);
    root.insert(QStringLiteral("uid"), uid);
    root.insert(QStringLiteral("version"), version);
    root.insert(QStringLiteral("libraries"), QJsonArray{ lib });
    return QJsonDocument(root).toJson();
}

QByteArray makeAssetIndex(const QString& hash, qint64 size)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("hash"), hash);
    obj.insert(QStringLiteral("size"), size);
    QJsonObject objects;
    objects.insert(QStringLiteral("minecraft/sounds/click.ogg"), obj);
    QJsonObject root;
    root.insert(QStringLiteral("objects"), objects);
    return QJsonDocument(root).toJson();
}

}  // namespace

class OfflineCacheUtilsTest : public QObject {
    Q_OBJECT

   private:
    QString m_origDir;
    std::unique_ptr<QTemporaryDir> m_tempDir;

    void setupVanilla121(bool withJava = true)
    {
        const QByteArray assetData("ogg-data");
        const QString assetHash = QStringLiteral("abcdef0123456789abcdef0123456789abcdef01");

        QVERIFY(writeFile(QStringLiteral("meta/net.minecraft/1.21.json"),
                          makeMinecraftMeta(QStringLiteral("1.21"), QStringLiteral("com/mojang/minecraft/1.21/minecraft-1.21-client.jar"),
                                            QStringLiteral("com.example:core:1.0"))));
        QVERIFY(writeFile(QStringLiteral("libraries/com/mojang/minecraft/1.21/minecraft-1.21-client.jar"), "jar"));
        QVERIFY(writeFile(QStringLiteral("libraries/com/example/core/1.0/core-1.0.jar"), "lib"));
        QVERIFY(writeFile(QStringLiteral("assets/indexes/17.json"), makeAssetIndex(assetHash, assetData.size())));
        QVERIFY(writeFile(QStringLiteral("assets/objects/ab/%1").arg(assetHash), assetData));
        if (withJava) {
            QVERIFY(writeFile(QStringLiteral("java/java-runtime-gamma/bin/%1").arg(JavaUtils::javaExecutable), "java"));
        }
    }

   private slots:
    void init()
    {
        m_origDir = QDir::currentPath();
        m_tempDir = std::make_unique<QTemporaryDir>();
        QVERIFY(m_tempDir->isValid());
        QVERIFY(QDir::setCurrent(m_tempDir->path()));
        OfflineCacheUtils::clearMarkers();
    }

    void cleanup()
    {
        OfflineCacheUtils::clearMarkers();
        QDir::setCurrent(m_origDir);
        m_tempDir.reset();
    }

    void testVanillaAndJavaStatus()
    {
        setupVanilla121(true);
        OfflineCacheUtils::markVersionCached(QStringLiteral("net.minecraft"), QStringLiteral("1.21"), {}, false);
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::CachedNoJava);

        OfflineCacheUtils::markVersionCached(QStringLiteral("net.minecraft"), QStringLiteral("1.21"), {}, true);
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::Cached);

        // Re-marking with hasJava=false downgrades even though the entry was previously Cached
        OfflineCacheUtils::markVersionCached(QStringLiteral("net.minecraft"), QStringLiteral("1.21"), {}, false);
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::CachedNoJava);

        OfflineCacheUtils::markVersionCached(QStringLiteral("net.minecraft"), QStringLiteral("1.21"), {}, true);
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::Cached);

        // Deleting Java downgrades to CachedNoJava after invalidation
        QVERIFY(QFile::remove(QStringLiteral("java/java-runtime-gamma/bin/%1").arg(JavaUtils::javaExecutable)));
        OfflineCacheUtils::invalidateVerificationCache();
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::CachedNoJava);
    }

    void testLoaderScopedByMinecraftVersion()
    {
        setupVanilla121(true);
        QVERIFY(writeFile(QStringLiteral("meta/net.fabricmc.fabric-loader/0.16.0.json"),
                          makeLoaderMeta(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                         QStringLiteral("net.fabricmc:fabric-loader:0.16.0"))));
        QVERIFY(writeFile(QStringLiteral("libraries/net/fabricmc/fabric-loader/0.16.0/fabric-loader-0.16.0.jar"), "loader"));

        OfflineCacheUtils::markVersionCached(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                             QStringLiteral("1.21"), true);

        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                                       QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::Cached);
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                                       QStringLiteral("1.20")),
                 OfflineCacheUtils::CacheStatus::NotCached);
    }

    void testMetadataChangeInvalidatesMarker()
    {
        setupVanilla121(true);
        OfflineCacheUtils::markVersionCached(QStringLiteral("net.minecraft"), QStringLiteral("1.21"), {}, true);
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::Cached);

        // Simulate metadata refresh adding a new library (even when the new library exists on disk, hash mismatch invalidates)
        QVERIFY(writeFile(QStringLiteral("libraries/com/example/newlib/2.0/newlib-2.0.jar"), "newlib"));
        QVERIFY(writeFile(QStringLiteral("meta/net.minecraft/1.21.json"),
                          makeMinecraftMeta(QStringLiteral("1.21"), QStringLiteral("com/mojang/minecraft/1.21/minecraft-1.21-client.jar"),
                                            QStringLiteral("com.example:newlib:2.0"))));
        OfflineCacheUtils::invalidateVerificationCache();
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::NotCached);
    }

    void testMissingLibraryAndInMemoryCache()
    {
        setupVanilla121(true);
        OfflineCacheUtils::markVersionCached(QStringLiteral("net.minecraft"), QStringLiteral("1.21"), {}, true);
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::Cached);

        // Delete library on disk; in-memory cache keeps repaint fast without re-checking disk
        QVERIFY(QFile::remove(QStringLiteral("libraries/com/example/core/1.0/core-1.0.jar")));
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::Cached);

        // After invalidation, missing library is detected
        OfflineCacheUtils::invalidateVerificationCache();
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::NotCached);
    }

    void testMissingDependencyMetaAndInactiveLibrary()
    {
        setupVanilla121(true);

        // Add an inactive library for a different OS and a required dependency
        QJsonObject inactiveRule;
        inactiveRule.insert(QStringLiteral("action"), QStringLiteral("allow"));
        QJsonObject osObj;
        osObj.insert(QStringLiteral("name"), QStringLiteral("nonexistent-os"));
        inactiveRule.insert(QStringLiteral("os"), osObj);
        QJsonObject inactiveLib;
        inactiveLib.insert(QStringLiteral("name"), QStringLiteral("com.example:other-os:1.0"));
        inactiveLib.insert(QStringLiteral("rules"), QJsonArray{ inactiveRule });

        QJsonObject req;
        req.insert(QStringLiteral("uid"), QStringLiteral("net.fabricmc.intermediary"));
        req.insert(QStringLiteral("equals"), QStringLiteral("1.21"));

        QJsonObject loaderRoot;
        loaderRoot.insert(QStringLiteral("formatVersion"), 1);
        loaderRoot.insert(QStringLiteral("uid"), QStringLiteral("net.fabricmc.fabric-loader"));
        loaderRoot.insert(QStringLiteral("version"), QStringLiteral("0.16.0"));
        loaderRoot.insert(QStringLiteral("libraries"), QJsonArray{ inactiveLib });
        loaderRoot.insert(QStringLiteral("requires"), QJsonArray{ req });
        QVERIFY(writeFile(QStringLiteral("meta/net.fabricmc.fabric-loader/0.16.0.json"), QJsonDocument(loaderRoot).toJson()));

        // Missing required intermediary metadata must fail verification
        OfflineCacheUtils::markVersionCached(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                             QStringLiteral("1.21"), true);
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                                       QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::NotCached);

        // Providing intermediary metadata succeeds even though inactiveLib's jar does not exist
        QVERIFY(writeFile(QStringLiteral("meta/net.fabricmc.intermediary/1.21.json"),
                          makeLoaderMeta(QStringLiteral("net.fabricmc.intermediary"), QStringLiteral("1.21"),
                                         QStringLiteral("net.fabricmc:intermediary:1.21"))));
        QVERIFY(writeFile(QStringLiteral("libraries/net/fabricmc/intermediary/1.21/intermediary-1.21.jar"), "intermediary"));
        OfflineCacheUtils::markVersionCached(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                             QStringLiteral("1.21"), true);
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                                       QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::Cached);
    }

    void testSuggestsDependencyAndAssetRepair()
    {
        setupVanilla121(true);

        // Loader using "suggests" instead of "equals"
        QJsonObject req;
        req.insert(QStringLiteral("uid"), QStringLiteral("org.lwjgl3"));
        req.insert(QStringLiteral("suggests"), QStringLiteral("3.3.3"));

        QJsonObject loaderRoot;
        loaderRoot.insert(QStringLiteral("formatVersion"), 1);
        loaderRoot.insert(QStringLiteral("uid"), QStringLiteral("net.fabricmc.fabric-loader"));
        loaderRoot.insert(QStringLiteral("version"), QStringLiteral("0.16.0"));
        loaderRoot.insert(QStringLiteral("requires"), QJsonArray{ req });
        QVERIFY(writeFile(QStringLiteral("meta/net.fabricmc.fabric-loader/0.16.0.json"), QJsonDocument(loaderRoot).toJson()));

        // Missing suggests dependency metadata fails
        OfflineCacheUtils::markVersionCached(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                             QStringLiteral("1.21"), true);
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                                       QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::NotCached);

        // Provide suggests dependency metadata and jar -> Cached
        QVERIFY(writeFile(QStringLiteral("meta/org.lwjgl3/3.3.3.json"),
                          makeLoaderMeta(QStringLiteral("org.lwjgl3"), QStringLiteral("3.3.3"), QStringLiteral("org.lwjgl:lwjgl:3.3.3"))));
        QVERIFY(writeFile(QStringLiteral("libraries/org/lwjgl/lwjgl/3.3.3/lwjgl-3.3.3.jar"), "lwjgl"));
        OfflineCacheUtils::markVersionCached(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                             QStringLiteral("1.21"), true);
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                                       QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::Cached);

        // Truncate asset -> NotCached after invalidation; re-caching after repair clears g_verifiedAssets -> Cached
        const QString assetPath = QStringLiteral("assets/objects/ab/abcdef0123456789abcdef0123456789abcdef01");
        QVERIFY(writeFile(assetPath, "bad"));
        OfflineCacheUtils::invalidateVerificationCache();
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                                       QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::NotCached);

        QVERIFY(writeFile(assetPath, "ogg-data"));
        OfflineCacheUtils::markVersionCached(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                             QStringLiteral("1.21"), true);
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                                       QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::Cached);
    }

    void testFailedCheckPreservesMarker()
    {
        setupVanilla121(true);
        OfflineCacheUtils::markVersionCached(QStringLiteral("net.minecraft"), QStringLiteral("1.21"), {}, true);
        QCOMPARE(OfflineCacheUtils::listMarkers().size(), 1);

        // Delete library -> NotCached, but marker stays on disk and in listMarkers()
        QVERIFY(QFile::remove(QStringLiteral("libraries/com/example/core/1.0/core-1.0.jar")));
        OfflineCacheUtils::invalidateVerificationCache();
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::NotCached);
        QCOMPARE(OfflineCacheUtils::listMarkers().size(), 1);

        QFile markerFile(QStringLiteral("cache/offline_cached.json"));
        QVERIFY(markerFile.open(QIODevice::ReadOnly));
        const auto doc = QJsonDocument::fromJson(markerFile.readAll());
        QVERIFY(doc.object().value(QStringLiteral("net.minecraft")).toObject().contains(QStringLiteral("1.21")));
        markerFile.close();

        // Restoring library + invalidating recovers Cached without re-marking
        QVERIFY(writeFile(QStringLiteral("libraries/com/example/core/1.0/core-1.0.jar"), "lib"));
        OfflineCacheUtils::invalidateVerificationCache();
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::Cached);

        // Metadata hash mismatch -> NotCached, marker still preserved
        const QString metaPath = QStringLiteral("meta/net.minecraft/1.21.json");
        QFile origMeta(metaPath);
        QVERIFY(origMeta.open(QIODevice::ReadOnly));
        const QByteArray originalBytes = origMeta.readAll();
        origMeta.close();

        QVERIFY(writeFile(metaPath, makeMinecraftMeta(QStringLiteral("1.21"),
                                                      QStringLiteral("com/mojang/minecraft/1.21/minecraft-1.21-client.jar"),
                                                      QStringLiteral("com.example:other:2.0"))));
        OfflineCacheUtils::invalidateVerificationCache();
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::NotCached);
        QCOMPARE(OfflineCacheUtils::listMarkers().size(), 1);

        QVERIFY(writeFile(metaPath, originalBytes));
        OfflineCacheUtils::invalidateVerificationCache();
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::Cached);
    }

    void testAssetFailureDoesNotCascadeAndMarkClearsStaleNegatives()
    {
        setupVanilla121(true);
        QVERIFY(writeFile(QStringLiteral("meta/net.fabricmc.fabric-loader/0.16.0.json"),
                          makeLoaderMeta(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                         QStringLiteral("net.fabricmc:fabric-loader:0.16.0"))));
        QVERIFY(writeFile(QStringLiteral("libraries/net/fabricmc/fabric-loader/0.16.0/fabric-loader-0.16.0.jar"), "loader"));

        OfflineCacheUtils::markVersionCached(QStringLiteral("net.minecraft"), QStringLiteral("1.21"), {}, true);
        OfflineCacheUtils::markVersionCached(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                             QStringLiteral("1.21"), true);
        QCOMPARE(OfflineCacheUtils::listMarkers().size(), 2);

        // Corrupt shared asset, query vanilla -> NotCached, both markers remain
        const QString assetPath = QStringLiteral("assets/objects/ab/abcdef0123456789abcdef0123456789abcdef01");
        QVERIFY(writeFile(assetPath, "bad"));
        OfflineCacheUtils::invalidateVerificationCache();
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::NotCached);
        QCOMPARE(OfflineCacheUtils::listMarkers().size(), 2);

        // Restore asset and query loader WITHOUT invalidating: fix B ensures negative asset result wasn't memoized
        QVERIFY(writeFile(assetPath, "ogg-data"));
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                                       QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::Cached);

        // Vanilla's stale NotCached is still memoized before the re-mark
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::NotCached);

        // Re-marking loader clears vanilla's stale NotCached in g_verified (fix C) without explicit invalidation
        OfflineCacheUtils::markVersionCached(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                             QStringLiteral("1.21"), true);
        QCOMPARE(OfflineCacheUtils::versionCacheStatus(QStringLiteral("net.minecraft"), QStringLiteral("1.21")),
                 OfflineCacheUtils::CacheStatus::Cached);
    }
};

QTEST_GUILESS_MAIN(OfflineCacheUtilsTest)

#include "OfflineCacheUtils_test.moc"
