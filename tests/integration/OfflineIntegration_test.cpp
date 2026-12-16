// SPDX-License-Identifier: GPL-3.0-only
// Runs tasks that need a real Application (settings, network, dialogs) against a local HTTP server, without showing any windows.
#include <QApplication>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include "Application.h"
#include "BuildConfig.h"
#include "SysInfo.h"
#include "TestServer.h"
#include "launch/LaunchTask.h"
#include "minecraft/MinecraftInstance.h"
#include "minecraft/PackProfile.h"
#include "minecraft/launch/AutoInstallJava.h"
#include "modplatform/technic/SingleZipPackInstallTask.h"
#include "net/NetJob.h"
#include "net/Request.h"
#include "settings/INISettingsObject.h"
#include "ui/dialogs/NetworkJobFailedDialog.h"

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

constexpr int kTimeout = 30000;
const QString kJavaName = "test-runtime";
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
                                                               { "compatibleJavaMajors", QJsonArray{ 17 } },
                                                               { "compatibleJavaName", kJavaName } }));
        auto instance =
            std::make_unique<MinecraftInstance>(APPLICATION->settings(), std::make_unique<INISettingsObject>(root + "/instance.cfg"), root);
        instance->setName(id);
        if (!instance->getPackProfile()->reload(Net::Mode::Offline)) {
            return nullptr;
        }
        return instance;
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
                            { "versions", QJsonArray{ QJsonObject{ { "version", "java17" }, { "releaseTime", time } } } } }));
        m_server.set("net.minecraft.java/java17.json",
                     json({ { "formatVersion", 1 },
                            { "uid", "net.minecraft.java" },
                            { "name", "Java" },
                            { "version", "java17" },
                            { "releaseTime", time },
                            { "runtimes", QJsonArray{ QJsonObject{ { "name", kJavaName },
                                                                   { "vendor", "test" },
                                                                   { "url", m_server.url(path) },
                                                                   { "releaseTime", time },
                                                                   { "downloadType", type },
                                                                   { "packageType", "jre" },
                                                                   { "runtimeOS", SysInfo::getSupportedJavaArchitecture() },
                                                                   { "version", QJsonObject{ { "major", 17 } } } } } } }));
    }

   private slots:
    void initTestCase()
    {
        // from now on every request ends up at our server
        APPLICATION->updateProxySettings("HTTP", "127.0.0.1", m_server.serverPort(), "", "");
    }

    void init()
    {
        m_server.reset();
        APPLICATION->settings()->set("MetaURLOverride", m_server.url());
        APPLICATION->settings()->set("AutomaticJavaSwitch", true);
        APPLICATION->settings()->set("AutomaticJavaDownload", true);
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
    // skip everything that would ask questions on startup
    writeFile(dataDir.filePath(BuildConfig.LAUNCHER_CONFIGFILE),
              "[General]\nConfigVersion=1.3\nLanguage=en_US\nApplicationTheme=bright\nIconTheme=flat\nIgnoreJavaWizard=true\n"
              "UserAskedAboutAutomaticJavaDownload=true\nRequestTimeout=5\n"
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
