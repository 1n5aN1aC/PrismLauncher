#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

#include <meta/Index.h>
#include <meta/VersionList.h>

namespace {
struct WorkingDirGuard {
    QString original = QDir::currentPath();
    ~WorkingDirGuard() { QDir::setCurrent(original); }
};
}  // namespace

class IndexTest : public QObject {
    Q_OBJECT
   private slots:
    void test_hasUid_and_getList()
    {
        Meta::Index windex({ std::make_shared<Meta::VersionList>("list1"), std::make_shared<Meta::VersionList>("list2"),
                             std::make_shared<Meta::VersionList>("list3") });
        QVERIFY(windex.hasUid("list1"));
        QVERIFY(!windex.hasUid("asdf"));
        QVERIFY(windex.get("list2") != nullptr);
        QCOMPARE(windex.get("list2")->uid(), QString("list2"));
        QVERIFY(windex.get("adsf") != nullptr);
    }

    void test_merge()
    {
        Meta::Index windex({ std::make_shared<Meta::VersionList>("list1"), std::make_shared<Meta::VersionList>("list2"),
                             std::make_shared<Meta::VersionList>("list3") });
        QCOMPARE(windex.lists().size(), 3);
        windex.merge(std::shared_ptr<Meta::Index>(
            new Meta::Index({ std::make_shared<Meta::VersionList>("list1"), std::make_shared<Meta::VersionList>("list2"),
                              std::make_shared<Meta::VersionList>("list3") })));
        QCOMPARE(windex.lists().size(), 3);
        windex.merge(std::shared_ptr<Meta::Index>(
            new Meta::Index({ std::make_shared<Meta::VersionList>("list4"), std::make_shared<Meta::VersionList>("list2"),
                              std::make_shared<Meta::VersionList>("list5") })));
        QCOMPARE(windex.lists().size(), 5);
        windex.merge(std::shared_ptr<Meta::Index>(new Meta::Index({ std::make_shared<Meta::VersionList>("list6") })));
        QCOMPARE(windex.lists().size(), 6);
    }

    void test_getLoadedVersion_offline_synchronous()
    {
        Meta::Index windex;
        auto ver = windex.getLoadedVersion("nonexistent.uid", "1.0.0", Net::Mode::Offline);
        QVERIFY(ver != nullptr);
        QCOMPARE(ver->status(), Meta::BaseEntity::LoadStatus::NotLoaded);
    }

    void test_offlineLoad_preservesCorruptAndTruncatedFiles()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        WorkingDirGuard cwdGuard;
        QVERIFY(QDir::setCurrent(tempDir.path()));

        // Truly missing file keeps the "not cached locally" message
        {
            Meta::Index index;
            auto task = index.loadTask(Net::Mode::Offline);
            task->start();
            QCOMPARE(task->getState(), Task::State::Failed);
            QVERIFY2(task->failReason().contains("not cached locally"), qPrintable(task->failReason()));
            QCOMPARE(index.status(), Meta::BaseEntity::LoadStatus::NotLoaded);
        }

        QVERIFY(QDir().mkpath("meta"));
        const QString indexPath = QDir("meta").absoluteFilePath("index.json");

        const QList<QByteArray> badPayloads = {
            QByteArray(),
            QByteArray("x"),
            QByteArray("abc"),
            QByteArray("{\"formatVersion\": 1"),
            QByteArray("[]"),
            QByteArray("{}"),
        };

        for (const QByteArray& payload : badPayloads) {
            QFile out(indexPath);
            QVERIFY(out.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QCOMPARE(out.write(payload), qint64(payload.size()));
            out.close();

            Meta::Index index;
            auto task = index.loadTask(Net::Mode::Offline);
            task->start();
            QCOMPARE(task->getState(), Task::State::Failed);
            QVERIFY2(task->failReason().contains("was not deleted"), qPrintable(task->failReason()));
            QVERIFY2(!task->failReason().contains("not cached locally"), qPrintable(task->failReason()));
            QCOMPARE(index.status(), Meta::BaseEntity::LoadStatus::NotLoaded);

            QFile check(indexPath);
            QVERIFY2(check.exists(), "Corrupt cached file must not be deleted in Offline Mode");
            QVERIFY(check.open(QIODevice::ReadOnly));
            QCOMPARE(check.readAll(), payload);
        }

        // Retrying after the file becomes valid succeeds
        const QByteArray validPayload("{\"formatVersion\": 1, \"packages\": []}");
        {
            QFile out(indexPath);
            QVERIFY(out.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QCOMPARE(out.write(validPayload), qint64(validPayload.size()));
            out.close();
        }
        Meta::Index index;
        auto task = index.loadTask(Net::Mode::Offline);
        task->start();
        QCOMPARE(task->getState(), Task::State::Succeeded);
        QCOMPARE(index.status(), Meta::BaseEntity::LoadStatus::Local);
    }
};

QTEST_GUILESS_MAIN(IndexTest)

#include "Index_test.moc"
