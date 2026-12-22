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

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>
#include <QtEndian>
#include <atomic>
#include <memory>

#include "minecraft/OfflineCacheUtils.h"
#include "minecraft/OfflineVerifyTask.h"

namespace {

bool writeFile(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    return file.write(data) == data.size();
}

QByteArray readFileBytes(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    return file.readAll();
}

QString sha1Hex(const QByteArray& data)
{
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha1).toHex());
}

QByteArray makeMinimalValidZip()
{
    // Empty ZIP archive: just a 22-byte EOCD record with cdSize=0, cdOffset=0, commentLen=0
    QByteArray zip(22, '\0');
    zip[0] = 0x50;
    zip[1] = 0x4b;
    zip[2] = 0x05;
    zip[3] = 0x06;
    return zip;
}

QByteArray makeBadCdBoundsZip()
{
    QByteArray zip = makeMinimalValidZip();
    // Set cdOffset = 100 (past eocdFileOffset = 0)
    qToLittleEndian<quint32>(100, reinterpret_cast<uchar*>(zip.data() + 16));
    return zip;
}

}  // namespace

class OfflineVerifyTest : public QObject {
    Q_OBJECT

   private:
    QString m_origDir;
    std::unique_ptr<QTemporaryDir> m_tempDir;

    QString pathIn(const QString& rel) const { return QDir(m_tempDir->path()).absoluteFilePath(rel); }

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

    void testValidAndInvalidZipEocd()
    {
        const QString goodPath = pathIn(QStringLiteral("good.jar"));
        const QString badBoundsPath = pathIn(QStringLiteral("bad_bounds.jar"));
        const QString truncatedPath = pathIn(QStringLiteral("truncated.jar"));
        const QString tinyPath = pathIn(QStringLiteral("tiny.jar"));

        QVERIFY(writeFile(goodPath, makeMinimalValidZip()));
        QVERIFY(writeFile(badBoundsPath, makeBadCdBoundsZip()));
        QVERIFY(writeFile(truncatedPath, QByteArray(100, 'X')));
        QVERIFY(writeFile(tinyPath, QByteArray("PK")));

        QString err;
        QVERIFY2(OfflineVerify::verifyZipEocd(goodPath, &err), qPrintable(err));
        QVERIFY(!OfflineVerify::verifyZipEocd(badBoundsPath, &err));
        QVERIFY(!OfflineVerify::verifyZipEocd(truncatedPath, &err));
        QVERIFY(!OfflineVerify::verifyZipEocd(tinyPath, &err));
    }

    void testSha1ValidationAndPathContainment()
    {
        const QByteArray payload("apocalypsemc-offline");
        const QString expected = sha1Hex(payload);
        QVERIFY(OfflineVerify::isValidSha1Hex(expected));
        QVERIFY(OfflineVerify::isValidSha1Hex(expected.toUpper()));
        QVERIFY(!OfflineVerify::isValidSha1Hex(QStringLiteral("not-a-hash")));
        QVERIFY(!OfflineVerify::isValidSha1Hex(expected.left(39)));

        const QString filePath = pathIn(QStringLiteral("payload.bin"));
        QVERIFY(writeFile(filePath, payload));
        QCOMPARE(OfflineVerify::sha1OfFile(filePath), expected);

        auto cancelled = std::make_shared<std::atomic_bool>(true);
        QVERIFY(OfflineVerify::sha1OfFile(filePath, cancelled).isEmpty());

        const QString root = pathIn(QStringLiteral("assets/virtual/17"));
        QVERIFY(OfflineVerify::isPathContainedIn(root, root + QStringLiteral("/minecraft/sounds/a.ogg")));
        QVERIFY(!OfflineVerify::isPathContainedIn(root, root + QStringLiteral("/../../evil.txt")));
    }

    void testVerifyExpectedFilesQuickVsDeepAndDeduplication()
    {
        const QByteArray goodData("abcdef");
        const QByteArray corruptSameSize("abcdeX");
        const QString goodSha1 = sha1Hex(goodData);

        const QString missingPath = pathIn(QStringLiteral("libs/missing.jar"));
        const QString emptyPath = pathIn(QStringLiteral("libs/empty.jar"));
        const QString corruptPath = pathIn(QStringLiteral("libs/corrupt.jar"));
        const QString localDirPath = pathIn(QStringLiteral("inst/jarmods/local_dir"));
        const QString localFilePath = pathIn(QStringLiteral("inst/libs/custom.jar"));

        QVERIFY(writeFile(emptyPath, QByteArray()));
        QVERIFY(writeFile(corruptPath, corruptSameSize));
        QVERIFY(QDir().mkpath(localDirPath));
        // local file missing -> ManualOnly / Manual repair

        // Asset: missing backing object, valid copy -> Warning, RestoreAssetObject, NOT launch blocker
        const QString missingObj = pathIn(QStringLiteral("assets/objects/ab/obj"));
        const QString validCopy = pathIn(QStringLiteral("assets/virtual/legacy/sound.ogg"));
        QVERIFY(writeFile(validCopy, goodData));

        // Asset copy: missing copy, valid backing object -> Error, ReconstructAssetCopy, launch blocker
        const QString validObj = pathIn(QStringLiteral("assets/objects/cd/obj2"));
        const QString missingCopy = pathIn(QStringLiteral("assets/virtual/legacy/sound2.ogg"));
        QVERIFY(writeFile(validObj, goodData));

        // Legacy FML: missing in instance, valid in metacache -> CopyFmlFromCache
        const QString missingFml = pathIn(QStringLiteral("inst/lib/fml.jar"));
        const QString cachedFml = pathIn(QStringLiteral("fmllibs/fml.jar"));
        QVERIFY(writeFile(cachedFml, goodData));

        QList<OfflineVerify::ExpectedFile> files;
        files.append({ .targetId = "t1", .targetLabel = "T1", .category = OfflineVerify::CheckCategory::Library, .path = missingPath });
        // Duplicate missingPath for second target to verify deduplication
        files.append({ .targetId = "t2", .targetLabel = "T2", .category = OfflineVerify::CheckCategory::Library, .path = missingPath });
        files.append({ .targetId = "t1", .targetLabel = "T1", .category = OfflineVerify::CheckCategory::Library, .path = emptyPath });
        files.append({ .targetId = "t1",
                       .targetLabel = "T1",
                       .category = OfflineVerify::CheckCategory::Library,
                       .path = corruptPath,
                       .expectedSha1 = goodSha1,
                       .expectedSize = goodData.size() });
        files.append({ .targetId = "t1",
                       .targetLabel = "T1",
                       .category = OfflineVerify::CheckCategory::JarMod,
                       .path = localDirPath,
                       .allowDirectory = true });
        files.append({ .targetId = "t1",
                       .targetLabel = "T1",
                       .category = OfflineVerify::CheckCategory::Library,
                       .path = localFilePath,
                       .isLocal = true });
        files.append({ .targetId = "t1",
                       .targetLabel = "T1",
                       .category = OfflineVerify::CheckCategory::Asset,
                       .path = missingObj,
                       .altPath = validCopy,
                       .expectedSha1 = goodSha1,
                       .expectedSize = goodData.size(),
                       .launchBlockerIfBad = false });
        files.append({ .targetId = "t1",
                       .targetLabel = "T1",
                       .category = OfflineVerify::CheckCategory::AssetCopy,
                       .path = missingCopy,
                       .altPath = validObj,
                       .expectedSha1 = goodSha1,
                       .expectedSize = goodData.size(),
                       .launchBlockerIfBad = true });
        files.append({ .targetId = "t1",
                       .targetLabel = "T1",
                       .category = OfflineVerify::CheckCategory::LegacyFml,
                       .path = missingFml,
                       .altPath = cachedFml,
                       .expectedSha1 = goodSha1,
                       .launchBlockerIfBad = true });

        int uniqueQuick = 0;
        const auto quickFindings = OfflineVerify::verifyExpectedFiles(files, false, nullptr, &uniqueQuick);
        QCOMPARE(uniqueQuick, 8);  // 9 entries with 1 duplicate path

        auto findByPath = [](const QList<OfflineVerify::OfflineVerifyFinding>& list, const QString& p, const QString& tid = {}) {
            for (const auto& f : list) {
                if (f.path == p && (tid.isEmpty() || f.targetId == tid)) {
                    return f;
                }
            }
            return OfflineVerify::OfflineVerifyFinding{};
        };

        // Quick mode does NOT hash libraries, so corruptSameSize passes Quick
        QVERIFY(findByPath(quickFindings, corruptPath).path.isEmpty());
        QCOMPARE(findByPath(quickFindings, missingPath, "t1").kind, OfflineVerify::IssueKind::Missing);
        QCOMPARE(findByPath(quickFindings, missingPath, "t2").kind, OfflineVerify::IssueKind::Missing);
        QCOMPARE(findByPath(quickFindings, emptyPath).kind, OfflineVerify::IssueKind::ZeroByte);
        QCOMPARE(findByPath(quickFindings, localFilePath).repair, OfflineVerify::RepairKind::Manual);

        const auto objFinding = findByPath(quickFindings, missingObj);
        QCOMPARE(objFinding.severity, OfflineVerify::IssueSeverity::Warning);
        QCOMPARE(objFinding.repair, OfflineVerify::RepairKind::RestoreAssetObject);
        QVERIFY(!objFinding.launchBlocker);

        const auto copyFinding = findByPath(quickFindings, missingCopy);
        QCOMPARE(copyFinding.severity, OfflineVerify::IssueSeverity::Error);
        QCOMPARE(copyFinding.repair, OfflineVerify::RepairKind::ReconstructAssetCopy);
        QVERIFY(!copyFinding.launchBlocker);  // Launch reconstructs missing copy from valid backing object

        const auto fmlFinding = findByPath(quickFindings, missingFml);
        QCOMPARE(fmlFinding.repair, OfflineVerify::RepairKind::CopyFmlFromCache);

        // Deep mode catches same-size SHA-1 mismatch
        const auto deepFindings = OfflineVerify::verifyExpectedFiles(files, true);
        QCOMPARE(findByPath(deepFindings, corruptPath).kind, OfflineVerify::IssueKind::Sha1Mismatch);
    }

    void testDeduplicationSizeAndAltSourceValidation()
    {
        // Weaker check (expectedSize=-1) followed by stricter check (expectedSize=100) must still detect SizeMismatch.
        const QByteArray shortData("12345");
        const QString shared = pathIn(QStringLiteral("libs/shared.jar"));
        QVERIFY(writeFile(shared, shortData));

        const QList<OfflineVerify::ExpectedFile> dedupFiles = {
            { .targetId = "t1", .targetLabel = "T1", .path = shared, .expectedSize = -1 },
            { .targetId = "t2", .targetLabel = "T2", .path = shared, .expectedSize = 100 },
        };
        const auto dedupFindings = OfflineVerify::verifyExpectedFiles(dedupFiles, false);
        QCOMPARE(dedupFindings.size(), 1);
        QCOMPARE(dedupFindings.first().targetId, QStringLiteral("t2"));
        QCOMPARE(dedupFindings.first().kind, OfflineVerify::IssueKind::SizeMismatch);

        // Same-size corrupt FML cache entry must NOT be offered for offline copy repair.
        const QByteArray goodData("abcdef");
        const QByteArray corruptSameSize("abcdeX");
        const QString missingFml = pathIn(QStringLiteral("inst/lib/fml2.jar"));
        const QString corruptCacheFml = pathIn(QStringLiteral("fmllibs/fml2.jar"));
        QVERIFY(writeFile(corruptCacheFml, corruptSameSize));

        const QList<OfflineVerify::ExpectedFile> fmlFiles = {
            { .targetId = "t1",
              .targetLabel = "T1",
              .category = OfflineVerify::CheckCategory::LegacyFml,
              .path = missingFml,
              .altPath = corruptCacheFml,
              .expectedSha1 = sha1Hex(goodData),
              .expectedSize = goodData.size() },
        };
        const auto fmlFindings = OfflineVerify::verifyExpectedFiles(fmlFiles, false);
        QCOMPARE(fmlFindings.size(), 1);
        QCOMPARE(fmlFindings.first().repair, OfflineVerify::RepairKind::RedownloadOnline);

        // Archive targets must never be marked as launch blockers.
        const QList<OfflineVerify::ExpectedFile> archiveFiles = {
            { .targetId = "archive:net.minecraft@/1.21",
              .targetLabel = "Archive 1.21",
              .category = OfflineVerify::CheckCategory::Library,
              .path = pathIn(QStringLiteral("libs/arch_missing.jar")),
              .launchBlockerIfBad = true },
        };
        const auto archiveFindings = OfflineVerify::verifyExpectedFiles(archiveFiles, false);
        QCOMPARE(archiveFindings.size(), 1);
        QVERIFY(!archiveFindings.first().launchBlocker);
    }

    void testZipCommentWithFakeSignature()
    {
        QByteArray zip = makeMinimalValidZip();
        const QByteArray comment("hello PK\x05\x06 world");
        qToLittleEndian<quint16>(static_cast<quint16>(comment.size()), reinterpret_cast<uchar*>(zip.data() + 20));
        zip.append(comment);

        const QString commentZipPath = pathIn(QStringLiteral("comment.jar"));
        QVERIFY(writeFile(commentZipPath, zip));

        QString err;
        QVERIFY2(OfflineVerify::verifyZipEocd(commentZipPath, &err), qPrintable(err));
    }

    void testVerifyConflictDetection()
    {
        const QByteArray data("same-content");
        const QString p = pathIn(QStringLiteral("shared.bin"));
        QVERIFY(writeFile(p, data));

        const QList<OfflineVerify::ExpectedFile> files = {
            { .targetId = "a", .targetLabel = "A", .path = p, .expectedSha1 = sha1Hex(data), .expectedSize = data.size() },
            { .targetId = "b",
              .targetLabel = "B",
              .path = p,
              .expectedSha1 = QStringLiteral("1111111111111111111111111111111111111111"),
              .expectedSize = data.size() },
        };

        const auto findings = OfflineVerify::verifyExpectedFiles(files, true);
        bool sawConflict = false;
        for (const auto& f : findings) {
            if (f.kind == OfflineVerify::IssueKind::Conflict && f.targetId == "b") {
                sawConflict = true;
            }
        }
        QVERIFY(sawConflict);
    }

    void testAtomicCopyAndQuarantineRollback()
    {
        const QByteArray goodData("verified-good");
        const QByteArray badData("corrupt-data");
        const QString src = pathIn(QStringLiteral("src.bin"));
        const QString dst = pathIn(QStringLiteral("sub/dst.bin"));

        QVERIFY(writeFile(src, goodData));
        QVERIFY(writeFile(dst, badData));

        QString err;
        // Bad expected SHA-1 leaves dst untouched
        QVERIFY(!OfflineVerify::atomicCopyVerified(src, dst, goodData.size(),
                                                   QStringLiteral("0000000000000000000000000000000000000000"), &err));
        QCOMPARE(readFileBytes(dst), badData);

        // Matching SHA-1 atomically replaces dst
        QVERIFY2(OfflineVerify::atomicCopyVerified(src, dst, goodData.size(), sha1Hex(goodData), &err), qPrintable(err));
        QCOMPARE(readFileBytes(dst), goodData);

        // Quarantine & restore round-trip (including collision numbering)
        QString backup1;
        QVERIFY(OfflineVerify::quarantineFile(dst, &backup1, &err));
        QVERIFY(!QFileInfo::exists(dst));
        QVERIFY(QFileInfo::exists(backup1));

        QVERIFY(writeFile(dst, badData));
        QString backup2;
        QVERIFY(OfflineVerify::quarantineFile(dst, &backup2, &err));
        QVERIFY(backup2 != backup1);
        QVERIFY(QFileInfo::exists(backup2));

        QVERIFY(OfflineVerify::restoreQuarantinedFile(backup1, dst, &err));
        QCOMPARE(readFileBytes(dst), goodData);
        QVERIFY(!QFileInfo::exists(backup1));

        // Safe rollback: when dst already holds a valid newly-downloaded file, backup must NOT overwrite it.
        const QByteArray newGood("new-good-download");
        QVERIFY(writeFile(dst, newGood));
        QVERIFY(OfflineVerify::restoreQuarantinedFile(backup2, dst, &err, newGood.size(), sha1Hex(newGood)));
        QCOMPARE(readFileBytes(dst), newGood);
        QVERIFY(!QFileInfo::exists(backup2));

        // Zero-byte replacement rollback: dst is 0 bytes, backup must be restored cleanly.
        QString backup3;
        QVERIFY(OfflineVerify::quarantineFile(dst, &backup3, &err));
        QVERIFY(writeFile(dst, QByteArray()));  // 0-byte failed download
        QVERIFY2(OfflineVerify::restoreQuarantinedFile(backup3, dst, &err, newGood.size(), sha1Hex(newGood)), qPrintable(err));
        QCOMPARE(readFileBytes(dst), newGood);
        QVERIFY(!QFileInfo::exists(backup3));
    }

    void testListMarkersIsReadOnly()
    {
        QVERIFY(writeFile(QStringLiteral("meta/net.minecraft/1.21.json"), QByteArray("{}")));
        QVERIFY(writeFile(QStringLiteral("meta/net.fabricmc.fabric-loader/0.16.0.json"), QByteArray("{}")));

        OfflineCacheUtils::markVersionCached(QStringLiteral("net.minecraft"), QStringLiteral("1.21"), {}, true);
        OfflineCacheUtils::markVersionCached(QStringLiteral("net.fabricmc.fabric-loader"), QStringLiteral("0.16.0"),
                                             QStringLiteral("1.21"), false);

        // Delete the loader metadata file on disk
        QVERIFY(QFile::remove(QStringLiteral("meta/net.fabricmc.fabric-loader/0.16.0.json")));

        // listMarkers() must NOT delete either marker!
        const auto markers = OfflineCacheUtils::listMarkers();
        QCOMPARE(markers.size(), 2);

        bool sawVanilla = false;
        bool sawFabric = false;
        for (const auto& m : markers) {
            if (m.uid == QLatin1String("net.minecraft") && m.version == QLatin1String("1.21")) {
                sawVanilla = true;
                QVERIFY(m.hasJava);
                QVERIFY(m.mcVersion.isEmpty());
                QCOMPARE(m.metaHash, OfflineCacheUtils::computeMetaHash(m.uid, m.version, m.mcVersion));
            } else if (m.uid == QLatin1String("net.fabricmc.fabric-loader") && m.version == QLatin1String("0.16.0")) {
                sawFabric = true;
                QCOMPARE(m.mcVersion, QStringLiteral("1.21"));
                QVERIFY(!m.hasJava);
            }
        }
        QVERIFY(sawVanilla);
        QVERIFY(sawFabric);
    }
};

QTEST_GUILESS_MAIN(OfflineVerifyTest)

#include "OfflineVerify_test.moc"
