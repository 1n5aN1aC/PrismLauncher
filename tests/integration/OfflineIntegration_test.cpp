// SPDX-License-Identifier: GPL-3.0-only
// Runs tasks that need a real Application (settings, network, dialogs) against a local HTTP server, without showing any windows.
#include <QApplication>
#include <QCryptographicHash>
#include <QDialog>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRadioButton>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QWizard>

#include "Application.h"
#include "BuildConfig.h"
#include "InstanceList.h"
#include "SysInfo.h"
#include "TestServer.h"
#include "java/JavaUtils.h"
#include "java/download/InstallRuntimeTask.h"
#include "launch/LaunchTask.h"
#include "launch/steps/CheckJava.h"
#include "minecraft/MinecraftInstance.h"
#include "minecraft/PackProfile.h"
#include "minecraft/launch/AutoInstallJava.h"
#include "minecraft/launch/VerifyJavaInstall.h"
#include "minecraft/update/EnsureJavaRuntimeTask.h"
#include "modplatform/technic/SingleZipPackInstallTask.h"
#include "net/NetJob.h"
#include "net/Request.h"
#include "settings/INISettingsObject.h"
#include "ui/dialogs/NetworkJobFailedDialog.h"
#include "ui/setupwizard/AutoJavaWizardPage.h"

namespace {
void writeFile(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    QVERIFY2(file.open(QIODevice::WriteOnly), qPrintable(path));
    file.write(data);
}

QByteArray json(const QJsonObject& object)
{
    return QJsonDocument(object).toJson();
}

struct Outcome {
    int succeeded = 0, failed = 0, aborted = 0, finished = 0;
    QString reason;
};

void track(Task* task, Outcome& outcome)
{
    QObject::connect(task, &Task::succeeded, task, [&outcome] { outcome.succeeded++; });
    QObject::connect(task, &Task::failed, task, [&outcome](const QString& reason) {
        outcome.failed++;
        outcome.reason = reason;
    });
    QObject::connect(task, &Task::aborted, task, [&outcome] { outcome.aborted++; });
    QObject::connect(task, &Task::finished, task, [&outcome] { outcome.finished++; });
}

NetworkJobFailedDialog* findRetryDialog()
{
    for (auto* widget : QApplication::topLevelWidgets()) {
        if (auto* dialog = qobject_cast<NetworkJobFailedDialog*>(widget); dialog && dialog->isVisible()) {
            return dialog;
        }
    }
    return nullptr;
}

QStringList s_setupPages;

/// The setup wizard blocks the constructor of the Application. Notes which pages it shows, and accepts it.
void completeSetupWizard()
{
    auto* timer = new QTimer(qApp);
    QObject::connect(timer, &QTimer::timeout, qApp, [] {
        for (auto* widget : QApplication::topLevelWidgets()) {
            if (auto* wizard = qobject_cast<QWizard*>(widget); wizard && wizard->isVisible()) {
                for (int id : wizard->pageIds()) {
                    s_setupPages << wizard->page(id)->metaObject()->className();
                }
                wizard->accept();
            }
        }
    });
    timer->start(50);
}
Q_COREAPP_STARTUP_FUNCTION(completeSetupWizard)

constexpr int kTimeout = 30000;
const QString kJavaName = "test-runtime";
constexpr int kJavaMajor = 99;  // so that no Java installed on this machine is ever compatible
}  // namespace

class OfflineIntegrationTest : public QObject {
    Q_OBJECT

    TestServer m_server;

    std::unique_ptr<MinecraftInstance> makeInstance(const QString& id)
    {
        const QString root = QDir::current().absoluteFilePath("test-instances/" + id);
        QDir(root).removeRecursively();
        writeFile(root + "/mmc-pack.json",
                  json({ { "formatVersion", 1 },
                         { "components", QJsonArray{ QJsonObject{ { "uid", "net.minecraft" }, { "version", "1.0-test" } } } } }));
        writeFile(root + "/patches/net.minecraft.json", json({ { "formatVersion", 1 },
                                                               { "uid", "net.minecraft" },
                                                               { "name", "Minecraft" },
                                                               { "version", "1.0-test" },
                                                               { "compatibleJavaMajors", QJsonArray{ kJavaMajor } },
                                                               { "compatibleJavaName", kJavaName } }));
        auto instance =
            std::make_unique<MinecraftInstance>(APPLICATION->settings(), std::make_unique<INISettingsObject>(root + "/instance.cfg"), root);
        instance->setName(id);
        if (!instance->getPackProfile()->reload(Net::Mode::Offline)) {
            return nullptr;
        }
        return instance;
    }

    QTemporaryDir m_runtimeSource;

    QString installedPath() const { return QDir(APPLICATION->javaPath()).absoluteFilePath(kJavaName); }
    QString installedJava() const { return installedPath() + "/bin/" + JavaUtils::javaExecutable; }

    bool hasJlink() const { return !m_runtimeSource.path().isEmpty() && QFile::exists(m_runtimeSource.filePath("image/bin")); }

    /// Serves a small, but real Java runtime. Everything matching one of the missing prefixes is left out of the manifest.
    void serveRuntime(const QStringList& missing = {})
    {
        const QDir image(m_runtimeSource.filePath("image"));
        QJsonObject files;
        QDirIterator iter(image.path(), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
        while (iter.hasNext()) {
            const QString name = image.relativeFilePath(iter.next());
            if (std::ranges::any_of(missing, [&](const auto& prefix) { return name.startsWith(prefix); })) {
                continue;
            }
            QFile file(iter.filePath());
            QVERIFY(file.open(QIODevice::ReadOnly));
            const auto data = file.readAll();
            m_server.set("runtime/" + name, data);
            files[name] = QJsonObject{
                { "type", "file" },
                { "executable", iter.fileInfo().isExecutable() },
                { "downloads",
                  QJsonObject{
                      { "raw", QJsonObject{ { "url", m_server.url("runtime/" + name) },
                                            { "sha1", QString(QCryptographicHash::hash(data, QCryptographicHash::Sha1).toHex()) } } } } }
            };
        }
        m_server.set("manifest.json", json({ { "files", files } }));
    }

    /// What an interrupted download used to leave behind
    void makeDamagedRuntime(const QString& without = "lib/modules")
    {
        const QDir image(m_runtimeSource.filePath("image"));
        QDirIterator iter(image.path(), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
        while (iter.hasNext()) {
            const QString name = image.relativeFilePath(iter.next());
            if (name == without) {
                continue;
            }
            const QString target = installedPath() + '/' + name;
            QVERIFY(QDir().mkpath(QFileInfo(target).absolutePath()));
            QVERIFY(QFile::copy(iter.filePath(), target));
        }
        QVERIFY(QFile::exists(installedJava()));
    }

    Java::MetadataPtr runtimeMetadata()
    {
        auto metadata = std::make_shared<Java::Metadata>();
        metadata->m_name = kJavaName;
        metadata->url = m_server.url("manifest.json");
        metadata->downloadType = Java::DownloadType::Manifest;
        metadata->checksumHash = "";
        return metadata;
    }

    static bool works(const QString& java)
    {
        QProcess process;
        process.start(java, { "-version" });
        return process.waitForFinished() && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
    }

    /// Nothing may remain of a finished installation
    static QStringList stagingDirs()
    {
        return QDir(APPLICATION->javaPath() + "/.staging").entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot);
    }

    Outcome installRuntime()
    {
        auto task = makeShared<Java::InstallRuntimeTask>(runtimeMetadata(), installedPath());
        task->setAskRetry(false);
        Outcome outcome;
        track(task.get(), outcome);
        task->start();
        [&] { QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, kTimeout); }();
        return outcome;
    }

    Outcome runAutoInstall(MinecraftInstance* instance, Net::Mode mode = Net::Mode::Online)
    {
        auto launch = LaunchTask::create(instance);
        auto step = makeShared<AutoInstallJava>(launch.get(), mode);
        launch->appendStep(step);
        Outcome outcome;
        track(step.get(), outcome);
        launch->start();
        [&] { QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, 60000); }();
        return outcome;
    }

    void serveJavaMeta(const QString& path, const QString& type = "manifest")
    {
        m_server.set("index.json",
                     json({ { "formatVersion", 1 },
                            { "packages", QJsonArray{ QJsonObject{ { "uid", "net.minecraft.java" }, { "name", "Java" } } } } }));
        const QString time = "2024-01-01T00:00:00+00:00";
        m_server.set("net.minecraft.java/index.json",
                     json({ { "formatVersion", 1 },
                            { "uid", "net.minecraft.java" },
                            { "name", "Java" },
                            { "versions", QJsonArray{ QJsonObject{ { "version", "java99" }, { "releaseTime", time } } } } }));
        m_server.set("net.minecraft.java/java99.json",
                     json({ { "formatVersion", 1 },
                            { "uid", "net.minecraft.java" },
                            { "name", "Java" },
                            { "version", "java99" },
                            { "releaseTime", time },
                            { "runtimes", QJsonArray{ QJsonObject{ { "name", kJavaName },
                                                                   { "vendor", "test" },
                                                                   { "url", m_server.url(path) },
                                                                   { "releaseTime", time },
                                                                   { "downloadType", type },
                                                                   { "packageType", "jre" },
                                                                   { "runtimeOS", SysInfo::getSupportedJavaArchitecture() },
                                                                   { "version", QJsonObject{ { "major", kJavaMajor } } } } } } }));
    }

   private slots:
    void initTestCase()
    {
        // from now on every request ends up at our server
        APPLICATION->updateProxySettings("HTTP", "127.0.0.1", m_server.serverPort(), "", "");

        // a minimal, but complete runtime
        const QString jlink = JLINK_EXECUTABLE;
        if (!jlink.isEmpty()) {
            QProcess process;
            process.start(jlink, { "--add-modules", "java.base", "--strip-debug", "--no-header-files", "--no-man-pages", "--output",
                                   m_runtimeSource.filePath("image") });
            QVERIFY(process.waitForFinished(120000));
            if (process.exitCode() != 0) {
                qWarning() << "jlink failed:" << process.readAll();
            }
        }
    }

    void init()
    {
        m_server.reset();
        APPLICATION->settings()->set("MetaURLOverride", m_server.url());
        APPLICATION->settings()->set("AutomaticJavaSwitch", true);
        APPLICATION->settings()->set("AutomaticJavaDownload", true);
        APPLICATION->settings()->set("AutomaticJavaUpdate", false);
        APPLICATION->settings()->set("AutomaticJavaHashes", "{}");
        APPLICATION->settings()->set("PinnedJavaPaths", "{}");
        QDir(APPLICATION->javaPath()).removeRecursively();
    }

    void cleanup()
    {
        if (auto* dialog = findRetryDialog()) {
            dialog->reject();
        }
    }

    void netJob_decliningRetryFails()
    {
        m_server.set("file", { .status = 500 });
        NetJob job("test", APPLICATION->network());
        job.addNetAction(Net::Request::makeByteArray(QUrl(m_server.url("file"))).first);
        Outcome outcome;
        track(&job, outcome);
        job.start();
        QTRY_VERIFY_WITH_TIMEOUT(findRetryDialog(), kTimeout);
        QCOMPARE(outcome.finished, 0);
        findRetryDialog()->reject();
        QTRY_COMPARE(outcome.finished, 1);
        QCOMPARE(outcome.failed, 1);
        QCOMPARE(outcome.aborted, 0);
        QVERIFY(!outcome.reason.isEmpty());
    }

    void netJob_acceptingRetryContinues()
    {
        m_server.set("file", { .status = 500 });
        NetJob job("test", APPLICATION->network());
        job.addNetAction(Net::Request::makeByteArray(QUrl(m_server.url("file"))).first);
        Outcome outcome;
        track(&job, outcome);
        job.start();
        QTRY_VERIFY_WITH_TIMEOUT(findRetryDialog(), kTimeout);
        m_server.set("file", QByteArray("ok"));
        findRetryDialog()->accept();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.succeeded, 1, kTimeout);
        QCOMPARE(outcome.finished, 1);
    }

    void netJob_abortWhileAsking()
    {
        m_server.set("file", { .status = 500 });
        NetJob job("test", APPLICATION->network());
        job.addNetAction(Net::Request::makeByteArray(QUrl(m_server.url("file"))).first);
        Outcome outcome;
        track(&job, outcome);
        job.start();
        QTRY_VERIFY_WITH_TIMEOUT(findRetryDialog(), kTimeout);
        QVERIFY(job.abort());
        QTRY_VERIFY(!findRetryDialog());
        QTest::qWait(50);
        QCOMPARE(outcome.aborted, 1);
        QCOMPARE(outcome.finished, 1);
    }

    void netJob_abortBeforeFirstRequest()
    {
        m_server.set("file", QByteArray("ok"));
        NetJob job("test", APPLICATION->network());
        job.addNetAction(Net::Request::makeByteArray(QUrl(m_server.url("file"))).first);
        Outcome outcome;
        track(&job, outcome);
        job.start();
        QVERIFY(job.abort());
        QTest::qWait(100);
        QCOMPARE(outcome.aborted, 1);
        QCOMPARE(outcome.finished, 1);
        QVERIFY(!m_server.requests.contains("/file"));
    }

    void netJob_abortBetweenQueueingAndStart()
    {
        m_server.set("file", QByteArray("ok"));
        NetJob job("test", APPLICATION->network());
        job.addNetAction(Net::Request::makeByteArray(QUrl(m_server.url("file"))).first);
        Outcome outcome;
        track(&job, outcome);
        bool aborted = false;
        connect(&job, &Task::progress, &job, [&] {
            if (!aborted && job.isRunning()) {
                aborted = true;

                job.abort();
            }
        });
        job.start();
        QTRY_COMPARE(outcome.finished, 1);
        QTest::qWait(200);
        QVERIFY(aborted);
        QCOMPARE(outcome.aborted, 1);
        QCOMPARE(outcome.finished, 1);
        QVERIFY(!m_server.requests.contains("/file"));
    }

    void netJob_asksOnlyOnce()
    {
        NetJob job("test", APPLICATION->network(), 6);
        for (int i = 0; i < 6; i++) {
            const auto name = QString("file%1").arg(i);
            m_server.set(name, { .status = 500 });
            job.addNetAction(Net::Request::makeByteArray(QUrl(m_server.url(name))).first);
        }
        Outcome outcome;
        track(&job, outcome);
        job.start();
        QTRY_VERIFY_WITH_TIMEOUT(findRetryDialog(), kTimeout);
        QTest::qWait(200);
        int dialogs = 0;
        for (auto* widget : QApplication::topLevelWidgets()) {
            dialogs += qobject_cast<NetworkJobFailedDialog*>(widget) && widget->isVisible() ? 1 : 0;
        }
        QCOMPARE(dialogs, 1);
        findRetryDialog()->reject();
        QTRY_COMPARE(outcome.finished, 1);
        QCOMPARE(outcome.failed, 1);
        QVERIFY(!findRetryDialog());
    }

    void netJob_failsWhenDialogIsDestroyed()
    {
        m_server.set("file", { .status = 500 });
        NetJob job("test", APPLICATION->network());
        job.addNetAction(Net::Request::makeByteArray(QUrl(m_server.url("file"))).first);
        Outcome outcome;
        track(&job, outcome);
        job.start();
        QTRY_VERIFY_WITH_TIMEOUT(findRetryDialog(), kTimeout);
        delete findRetryDialog();
        QTRY_COMPARE(outcome.finished, 1);
        QCOMPARE(outcome.failed, 1);
    }

    void netJob_dialogClosesWithJob()
    {
        m_server.set("file", { .status = 500 });
        auto job = std::make_unique<NetJob>("test", APPLICATION->network());
        job->addNetAction(Net::Request::makeByteArray(QUrl(m_server.url("file"))).first);
        job->start();
        QTRY_VERIFY_WITH_TIMEOUT(findRetryDialog(), kTimeout);
        job.reset();
        QTRY_VERIFY(!findRetryDialog());
    }

    void autoInstallJava_decliningRetryFinishes()
    {
        auto instance = makeInstance("decline");
        QVERIFY(instance);
        serveJavaMeta("manifest.json");
        m_server.set("manifest.json", { .status = 500 });

        auto launch = LaunchTask::create(instance.get());
        auto step = makeShared<AutoInstallJava>(launch.get(), Net::Mode::Online);
        launch->appendStep(step);
        Outcome outcome;
        track(step.get(), outcome);
        launch->start();
        QTRY_VERIFY_WITH_TIMEOUT(findRetryDialog(), kTimeout);
        findRetryDialog()->reject();
        // falls back to whatever is installed locally, with or without a match
        QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, kTimeout);
        QCOMPARE(outcome.aborted, 0);
    }

    void autoInstallJava_abortFinishesOnce_data()
    {
        QTest::addColumn<bool>("direct");
        QTest::newRow("step aborted") << true;
        QTest::newRow("aborted while asking to retry") << false;
    }

    void autoInstallJava_abortFinishesOnce()
    {
        QFETCH(bool, direct);
        auto instance = makeInstance("abort");
        QVERIFY(instance);
        serveJavaMeta("manifest.json");
        m_server.set("manifest.json", direct ? TestServer::Response{ .hang = true } : TestServer::Response{ .status = 500 });

        auto launch = LaunchTask::create(instance.get());
        auto step = makeShared<AutoInstallJava>(launch.get(), Net::Mode::Online);
        launch->appendStep(step);
        Outcome outcome;
        track(step.get(), outcome);
        launch->start();
        if (direct) {
            QTRY_VERIFY_WITH_TIMEOUT(m_server.requests.contains("/manifest.json"), kTimeout);
        } else {
            QTRY_VERIFY_WITH_TIMEOUT(findRetryDialog(), kTimeout);
        }
        QVERIFY(launch->abort());
        QTest::qWait(100);
        QVERIFY(launch->wasAbortedByUser());
        QVERIFY(!launch->isRunning());
        QCOMPARE(outcome.aborted, 1);
        QCOMPARE(outcome.finished, 1);
    }

#define NEEDS_JLINK()                           \
    if (!hasJlink()) {                          \
        QSKIP("jlink is needed for this test"); \
    }

    void installRuntime_installs()
    {
        NEEDS_JLINK();
        serveRuntime();
        // left behind by a crash
        QDir().mkpath(APPLICATION->javaPath() + "/.staging/stale/runtime");
        const auto outcome = installRuntime();
        QCOMPARE(outcome.succeeded, 1);
        QVERIFY(works(installedJava()));
        QTRY_COMPARE(stagingDirs(), QStringList());
        QVERIFY(APPLICATION->settings()->get("AutomaticJavaHashes").toString().contains(kJavaName));
    }

    void installRuntime_replacesPrevious()
    {
        NEEDS_JLINK();
        serveRuntime();
        writeFile(installedPath() + "/old", "old");
        const auto outcome = installRuntime();
        QCOMPARE(outcome.succeeded, 1);
        QVERIFY(works(installedJava()));
        QVERIFY(!QFile::exists(installedPath() + "/old"));
        QTRY_COMPARE(stagingDirs(), QStringList());
    }

    void installRuntime_failureKeepsPrevious_data()
    {
        QTest::addColumn<QStringList>("missing");
        QTest::addColumn<QString>("broken");
        QTest::newRow("no executable") << QStringList{ "bin/java" } << "";
        QTest::newRow("does not run") << QStringList{ "lib/modules" } << "";
        QTest::newRow("download fails") << QStringList{} << "lib/modules";
    }

    void installRuntime_failureKeepsPrevious()
    {
        NEEDS_JLINK();
        QFETCH(QStringList, missing);
        QFETCH(QString, broken);
        serveRuntime(missing);
        if (!broken.isEmpty()) {
            m_server.set("runtime/" + broken, { .status = 404 });
        }
        auto outcome = installRuntime();
        QCOMPARE(outcome.failed, 1);
        QVERIFY(!QFile::exists(installedPath()));

        writeFile(installedPath() + "/old", "old");
        outcome = installRuntime();
        QCOMPARE(outcome.failed, 1);
        QCOMPARE(QDir(installedPath()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), QStringList{ "old" });
        QTRY_COMPARE(stagingDirs(), QStringList());
        QVERIFY(!APPLICATION->settings()->get("AutomaticJavaHashes").toString().contains(kJavaName));
    }

    void installRuntime_abortKeepsPrevious()
    {
        NEEDS_JLINK();
        serveRuntime();
        m_server.set("runtime/lib/modules", { .hang = true });
        writeFile(installedPath() + "/old", "old");
        Java::InstallRuntimeTask task(runtimeMetadata(), installedPath());
        Outcome outcome;
        track(&task, outcome);
        task.start();
        QTRY_VERIFY_WITH_TIMEOUT(m_server.requests.contains("/runtime/lib/modules"), kTimeout);
        QVERIFY(task.abort());
        QTest::qWait(100);
        QCOMPARE(outcome.aborted, 1);
        QCOMPARE(outcome.finished, 1);
        QCOMPARE(QDir(installedPath()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), QStringList{ "old" });
        QTRY_COMPARE(stagingDirs(), QStringList());
    }

    void autoInstallJava_reinstallsDamagedRuntime_data()
    {
        QTest::addColumn<bool>("selected");
        QTest::newRow("first launch") << false;
        QTest::newRow("already selected by the instance") << true;
    }

    void autoInstallJava_reinstallsDamagedRuntime()
    {
        NEEDS_JLINK();
        QFETCH(bool, selected);
        auto instance = makeInstance("damaged");
        QVERIFY(instance);
        serveJavaMeta("manifest.json");
        serveRuntime();
        makeDamagedRuntime();
        if (selected) {
            instance->settings()->set("OverrideJavaLocation", true);
            instance->settings()->set("AutomaticJava", true);
            instance->settings()->set("JavaPath", installedJava());
        }
        const auto outcome = runAutoInstall(instance.get());
        QCOMPARE(outcome.succeeded, 1);
        QCOMPARE(instance->settings()->get("JavaPath").toString(), installedJava());
        QVERIFY(works(installedJava()));
    }

    void installRuntime_waitsForOtherInstallation()
    {
        NEEDS_JLINK();
        serveRuntime();
        makeDamagedRuntime();
        Java::InstallRuntimeTask first(runtimeMetadata(), installedPath()), second(runtimeMetadata(), installedPath());
        Outcome firstOutcome, secondOutcome;
        track(&first, firstOutcome);
        track(&second, secondOutcome);
        first.start();
        second.start();
        QTRY_COMPARE_WITH_TIMEOUT(firstOutcome.succeeded, 1, kTimeout);
        writeFile(installedPath() + "/in-use", "");
        QTRY_COMPARE_WITH_TIMEOUT(secondOutcome.succeeded, 1, kTimeout);
        QVERIFY(QFile::exists(installedPath() + "/in-use"));  // it was not replaced again
        QCOMPARE(m_server.requests.count("/manifest.json"), 1);
        QTRY_COMPARE(stagingDirs(), QStringList());
    }

    void installRuntime_recoversInterruptedReplacement()
    {
        const QString staging = APPLICATION->javaPath() + "/.staging/";
        writeFile(staging + kJavaName + ".previous/old", "old");
        writeFile(staging + "other.previous/old", "outdated");
        writeFile(APPLICATION->javaPath() + "/other/new", "new");
        writeFile(staging + "abcdef/runtime/partial", "");
        Java::cleanUpInterruptedInstalls(APPLICATION->javaPath());
        QVERIFY(QFile::exists(installedPath() + "/old"));
        QCOMPARE(QDir(APPLICATION->javaPath() + "/other").entryList(QDir::Files), QStringList{ "new" });
        QCOMPARE(stagingDirs(), QStringList());
    }

    void installRuntime_rejectsInvalidNames_data()
    {
        QTest::addColumn<QString>("name");
        for (const char* name : { "", ".", "..", ".staging", "a/b", "../other" }) {
            QTest::newRow(qPrintable(QString("\"%1\"").arg(name))) << name;
        }
    }

    void installRuntime_rejectsInvalidNames()
    {
        QFETCH(QString, name);
        serveRuntime();
        writeFile(installedPath() + "/old", "old");
        auto metadata = runtimeMetadata();
        metadata->m_name = name;
        Java::InstallRuntimeTask task(metadata, APPLICATION->javaPath() + '/' + name);
        Outcome outcome;
        track(&task, outcome);
        task.start();
        QCOMPARE(outcome.failed, 1);
        QVERIFY(QFile::exists(installedPath() + "/old"));
        QVERIFY(m_server.requests.isEmpty());
    }

    void installRuntime_abortWhenStatusChanges()
    {
        NEEDS_JLINK();
        serveRuntime();
        Java::InstallRuntimeTask task(runtimeMetadata(), installedPath());
        Outcome outcome;
        track(&task, outcome);
        connect(&task, &Task::status, &task, [&](const QString& status) {
            if (status.contains("Checking")) {
                task.abort();
            }
        });
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, kTimeout);
        QCOMPARE(outcome.aborted, 1);
        QVERIFY(!QFile::exists(installedPath()));
    }

    void installRuntime_keepsRuntimeInUse()
    {
        // any instance known to the launcher will do
        const QString id = "running";
        writeFile(APPLICATION->instances()->primaryDir() + '/' + id + "/instance.cfg",
                  "[General]\nConfigVersion=1.3\nname=running\nInstanceType=OneSix\n");
        APPLICATION->instances()->loadList();
        auto* instance = APPLICATION->instances()->getInstanceById(id);
        QVERIFY(instance);
        instance->settings()->set("OverrideJavaLocation", true);
        instance->settings()->set("JavaPath", installedJava());
        instance->setRunning(true);
        writeFile(installedPath() + "/old", "old");

        Java::InstallRuntimeTask task(runtimeMetadata(), installedPath());
        task.keepRuntimeInUse();
        Outcome outcome;
        track(&task, outcome);
        task.start();
        instance->setRunning(false);
        QCOMPARE(outcome.failed, 1);
        QVERIFY(QFile::exists(installedPath() + "/old"));
    }

    void autoInstallJava_detectsDamageAfterSuccessfulCheck()
    {
        NEEDS_JLINK();
        auto instance = makeInstance("damaged-later");
        QVERIFY(instance);
        serveJavaMeta("manifest.json");
        serveRuntime();
        makeDamagedRuntime();
        instance->settings()->set("OverrideJavaLocation", true);
        instance->settings()->set("AutomaticJava", true);
        instance->settings()->set("JavaPath", installedJava());
        instance->settings()->set("JavaSignature", CheckJava::signature(installedJava()));
        QCOMPARE(runAutoInstall(instance.get()).succeeded, 1);
        QVERIFY(works(installedJava()));

        // an intact one is not even checked again
        instance->settings()->set("JavaSignature", CheckJava::signature(installedJava()));
        m_server.requests.clear();
        QCOMPARE(runAutoInstall(instance.get()).succeeded, 1);
        QVERIFY(m_server.requests.isEmpty());
    }

    void autoInstallJava_offlineDoesNotSelectDamagedRuntime_data()
    {
        QTest::addColumn<bool>("selected");
        QTest::addColumn<bool>("pinned");
        QTest::newRow("installed") << false << false;
        QTest::newRow("selected") << true << false;
        QTest::newRow("selected and pinned") << true << true;
    }

    void autoInstallJava_offlineDoesNotSelectDamagedRuntime()
    {
        NEEDS_JLINK();
        QFETCH(bool, selected);
        QFETCH(bool, pinned);
        auto instance = makeInstance("damaged-offline");
        QVERIFY(instance);
        makeDamagedRuntime();
        if (selected) {
            instance->settings()->set("OverrideJavaLocation", true);
            instance->settings()->set("AutomaticJava", true);
            instance->settings()->set("JavaPath", installedJava());
        }
        if (pinned) {
            APPLICATION->settings()->set("PinnedJavaPaths", json({ { QString::number(kJavaMajor), installedJava() } }));
        }
        const auto outcome = runAutoInstall(instance.get(), Net::Mode::Offline);
        QCOMPARE(outcome.succeeded, 1);
        QVERIFY(instance->settings()->get("JavaPath").toString() != installedJava());
    }

    void autoInstallJava_failedUpdateKeepsRuntime()
    {
        NEEDS_JLINK();
        auto instance = makeInstance("update");
        QVERIFY(instance);
        serveJavaMeta("manifest.json");
        serveRuntime();
        QCOMPARE(installRuntime().succeeded, 1);

        APPLICATION->settings()->set("AutomaticJavaUpdate", true);
        APPLICATION->settings()->set("AutomaticJavaHashes", json({ { kJavaName, "outdated" } }));
        instance->settings()->set("OverrideJavaLocation", true);
        instance->settings()->set("AutomaticJava", true);
        instance->settings()->set("JavaPath", installedJava());
        serveRuntime({ "lib/modules" });  // the update does not work
        const auto requests = m_server.requests.size();
        const auto outcome = runAutoInstall(instance.get());
        QCOMPARE(outcome.succeeded, 1);
        QVERIFY(m_server.requests.size() > requests);
        QCOMPARE(instance->settings()->get("JavaPath").toString(), installedJava());
        QVERIFY(works(installedJava()));
    }

    void ensureJavaRuntime_data()
    {
        QTest::addColumn<QString>("without");
        QTest::newRow("not installed") << "";
        QTest::newRow("damaged") << "lib/modules";
#if defined(Q_OS_WIN)
        QTest::newRow("no virtual machine") << "bin/server/jvm.dll";
#endif
    }

    void ensureJavaRuntime()
    {
        NEEDS_JLINK();
        QFETCH(QString, without);
        auto instance = makeInstance("ensure");
        QVERIFY(instance);
        serveJavaMeta("manifest.json");
        serveRuntime();
        if (!without.isEmpty()) {
            makeDamagedRuntime(without);
        }
        auto java = std::make_shared<QString>();
        EnsureJavaRuntimeTask task(instance.get(), java);
        Outcome outcome;
        track(&task, outcome);
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, kTimeout);
        QCOMPARE(outcome.succeeded, 1);
        QVERIFY(task.downloadedRuntime());
        QCOMPARE(*java, installedJava());
        QVERIFY(works(*java));

        // and now it is used as it is
        EnsureJavaRuntimeTask again(instance.get(), java);
        Outcome second;
        track(&again, second);
        again.start();
        QTRY_COMPARE_WITH_TIMEOUT(second.succeeded, 1, kTimeout);
        QVERIFY(!again.downloadedRuntime());
    }

    void javaWizard_asksOnce_data()
    {
        QTest::addColumn<bool>("enable");
        QTest::newRow("enable") << true;
        QTest::newRow("disable") << false;
    }

    void javaWizard_asksOnce()
    {
        QFETCH(bool, enable);
        auto* settings = APPLICATION->settings();
        // a new installation
        settings->set("AutomaticJavaSwitch", true);
        settings->set("AutomaticJavaDownload", false);
        settings->set("IgnoreJavaWizard", false);
        settings->set("UserAskedAboutAutomaticJavaDownload", false);
        QCOMPARE(AutoJavaWizardPage::isRequired(), BuildConfig.JAVA_DOWNLOADER_ENABLED);

        AutoJavaWizardPage page;
        page.findChild<QRadioButton*>(enable ? "defaultSettingsRadioButton" : "previousSettingsRadioButton")->setChecked(true);
        QVERIFY(page.validatePage());
        QCOMPARE(settings->get("AutomaticJavaDownload").toBool(), enable);
        QCOMPARE(settings->get("AutomaticJavaSwitch").toBool(), true);
        QVERIFY(!AutoJavaWizardPage::isRequired());

        // going back to change the answer
        page.findChild<QRadioButton*>(enable ? "previousSettingsRadioButton" : "defaultSettingsRadioButton")->setChecked(true);
        QVERIFY(page.validatePage());
        QCOMPARE(settings->get("AutomaticJavaDownload").toBool(), !enable);
    }

    void javaWizard_isShownOnFirstStart()
    {
        QCOMPARE(s_setupPages, BuildConfig.JAVA_DOWNLOADER_ENABLED ? QStringList{ "AutoJavaWizardPage" } : QStringList{});
    }

    void missingJava_explainsWhatToDo_data()
    {
        QTest::addColumn<bool>("download");
        QTest::addColumn<bool>("installed");
        QTest::newRow("download disabled") << false << false;
        QTest::newRow("download enabled") << true << false;
        QTest::newRow("incompatible Java chosen by the user") << false << true;
    }

    void missingJava_explainsWhatToDo()
    {
        QFETCH(bool, download);
        QFETCH(bool, installed);
        if (installed) {
            NEEDS_JLINK();
        }
        auto instance = makeInstance("no-java");
        QVERIFY(instance);
        APPLICATION->settings()->set("AutomaticJavaDownload", download);
        if (installed) {
            instance->settings()->set("OverrideJavaLocation", true);
            instance->settings()->set("JavaPath", m_runtimeSource.filePath("image/bin/" + JavaUtils::javaExecutable));
        }
        auto launch = LaunchTask::create(instance.get());
        launch->appendStep(makeShared<AutoInstallJava>(launch.get(), Net::Mode::Offline));
        auto check = makeShared<CheckJava>(launch.get());
        auto verify = makeShared<VerifyJavaInstall>(launch.get());
        QStringList log;
        for (LaunchStep* step : std::initializer_list<LaunchStep*>{ check.get(), verify.get() }) {
            connect(step, &LaunchStep::logLine, step, [&log](const QString& line) { log << line; });
        }
        launch->appendStep(check);
        launch->appendStep(verify);
        Outcome outcome;
        track(launch.get(), outcome);
        launch->start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, 60000);
        QCOMPARE(outcome.failed, 1);
        QVERIFY2(outcome.reason.contains(QString("Java %1").arg(kJavaMajor)), qPrintable(outcome.reason));
        const bool canDownload = BuildConfig.JAVA_DOWNLOADER_ENABLED && !SysInfo::getSupportedJavaArchitecture().isEmpty();
        QCOMPARE(outcome.reason.contains("Auto-download Mojang Java"), canDownload && !download);
        QCOMPARE(outcome.reason.contains("connect to the Internet"), canDownload && download);
        QCOMPARE(outcome.reason.contains("specific Java"), installed);
        QVERIFY(log.contains(JavaUtils::missingJavaHelp(instance.get())));
    }

    void technicZip_finishes_data()
    {
        QTest::addColumn<bool>("abort");
        QTest::newRow("retry declined") << false;
        QTest::newRow("aborted") << true;
    }

    void technicZip_finishes()
    {
        QFETCH(bool, abort);
        m_server.set("pack.zip", { .status = 500 });
        Technic::SingleZipPackInstallTask task(QUrl(m_server.url("pack.zip")), "1.0-test");
        Outcome outcome;
        track(&task, outcome);
        task.start();
        QTRY_VERIFY_WITH_TIMEOUT(findRetryDialog(), kTimeout);
        if (abort) {
            QVERIFY(task.abort());
        } else {
            findRetryDialog()->reject();
        }
        QTRY_COMPARE(outcome.finished, 1);
        QCOMPARE(outcome.aborted, abort ? 1 : 0);
        QCOMPARE(outcome.failed, abort ? 0 : 1);
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    // without its resources the Application considers the selected theme invalid, and asks for another one
    Q_INIT_RESOURCE(multimc);
    Q_INIT_RESOURCE(backgrounds);
    Q_INIT_RESOURCE(documents);
    Q_INIT_RESOURCE(apocalypsemc);
    Q_INIT_RESOURCE(pe_dark);
    Q_INIT_RESOURCE(pe_light);
    Q_INIT_RESOURCE(pe_blue);
    Q_INIT_RESOURCE(pe_colored);
    Q_INIT_RESOURCE(breeze_dark);
    Q_INIT_RESOURCE(breeze_light);
    Q_INIT_RESOURCE(flat);
    Q_INIT_RESOURCE(flat_white);
    Q_INIT_RESOURCE(shaders);

    QTemporaryDir dataDir;
    if (!dataDir.isValid()) {
        qCritical("Could not create a temporary directory");
        return 1;
    }
    // the launcher warns about instances inside of the temporary directory
    QDir(dataDir.path()).mkdir("tmp");
    for (const char* variable : { "TMPDIR", "TEMP", "TMP" }) {
        qputenv(variable, dataDir.filePath("tmp").toLocal8Bit());
    }
    // skip everything but the Java page of the setup wizard, see completeSetupWizard()
    writeFile(dataDir.filePath(BuildConfig.LAUNCHER_CONFIGFILE),
              "[General]\nConfigVersion=1.3\nLanguage=en_US\nApplicationTheme=bright\nIconTheme=flat\n"
              "RequestTimeout=5\n"
              // nothing listens there: requests made during startup must not reach the Internet
              "ProxyType=HTTP\nProxyAddr=127.0.0.1\nProxyPort=1\n");

    QByteArray program = argv[0], dirOption = "--dir", dir = dataDir.path().toLocal8Bit();
    QList<char*> appArgs{ program.data(), dirOption.data(), dir.data() };
    int appArgc = static_cast<int>(appArgs.size());
    int result = 1;
    {
        Application app(appArgc, appArgs.data());
        if (app.status() != Application::Initialized) {
            qCritical("Could not initialize the launcher");
            return 1;
        }
        if (QDir(APPLICATION->dataRoot()).canonicalPath() != QDir(dataDir.path()).canonicalPath()) {
            qCritical("The launcher does not use the temporary directory");
            return 1;
        }
        OfflineIntegrationTest test;
        result = QTest::qExec(&test, argc, argv);
    }
    QDir::setCurrent(QDir::rootPath());  // allow the data dir to be removed
    return result;
}

#include "OfflineIntegration_test.moc"
