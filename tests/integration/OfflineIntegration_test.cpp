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
#include <QMessageBox>
#include <QProcess>
#include <QRadioButton>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QWizard>

#include "Application.h"
#include "BuildConfig.h"
#include "InstanceList.h"
#include "InstanceTask.h"
#include "LaunchController.h"
#include "SysInfo.h"
#include "TestServer.h"
#include "java/JavaInstall.h"
#include "java/JavaInstallList.h"
#include "java/JavaUtils.h"
#include "java/download/InstallRuntimeTask.h"
#include "launch/LaunchTask.h"
#include "launch/steps/CheckJava.h"
#include "meta/Index.h"
#include "meta/Version.h"
#include "meta/VersionList.h"
#include "minecraft/MinecraftInstance.h"
#include "minecraft/OfflineReadiness.h"
#include "minecraft/PackProfile.h"
#include "minecraft/launch/AutoInstallJava.h"
#include "minecraft/launch/EnsureOfflineLibraries.h"
#include "minecraft/launch/VerifyJavaInstall.h"
#include "minecraft/update/AssetUpdateTask.h"
#include "minecraft/update/EnsureJavaRuntimeTask.h"
#include "minecraft/update/PrepareJavaTask.h"
#include "modplatform/technic/SingleZipPackInstallTask.h"
#include "net/NetJob.h"
#include "net/NetUtils.h"
#include "net/Request.h"
#include "settings/INISettingsObject.h"
#include "tasks/SequentialTask.h"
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

/// Declines every retry while it exists
class RetryDecliner {
   public:
    RetryDecliner()
    {
        QObject::connect(&m_timer, &QTimer::timeout, &m_timer, [this] {
            if (auto* dialog = findRetryDialog()) {
                seen++;
                dialog->reject();
            }
        });
        m_timer.start(20);
    }

    int seen = 0;

   private:
    QTimer m_timer;
};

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

    enum class Problem { NoConnection, MetadataNoConnection, Refused, ServerError, Timeout, NotFound, Aborted, UnrelatedNoConnection };

    TestServer m_server;

    std::unique_ptr<MinecraftInstance> makeInstance(const QString& id, const QJsonObject& extraMetadata = {})
    {
        const QString root = QDir::current().absoluteFilePath("test-instances/" + id);
        QDir(root).removeRecursively();
        writeFile(root + "/mmc-pack.json",
                  json({ { "formatVersion", 1 },
                         { "components", QJsonArray{ QJsonObject{ { "uid", "net.minecraft" }, { "version", "1.0-test" } } } } }));
        QJsonObject metadata{ { "formatVersion", 1 },
                              { "uid", "net.minecraft" },
                              { "name", "Minecraft" },
                              { "version", "1.0-test" },
                              { "compatibleJavaMajors", QJsonArray{ kJavaMajor } },
                              { "compatibleJavaName", kJavaName } };
        for (auto extra = extraMetadata.begin(); extra != extraMetadata.end(); ++extra) {
            metadata[extra.key()] = extra.value();
        }
        writeFile(root + "/patches/net.minecraft.json", json(metadata));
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

    /// Every kind of file a launch needs. All libraries are local, so that they are looked up inside of the instance.
    static QJsonObject completeMetadata()
    {
        auto library = [](const QString& name) { return QJsonObject{ { "name", name }, { "MMC-hint", "local" } }; };
        return { { "libraries", QJsonArray{ library("test:library:1"), library("test:ForgeWrapper:1") } },
                 { "mavenFiles", QJsonArray{ library("test:forge:1:installer") } },
                 { "+agents", QJsonArray{ library("test:agent:1") } },
                 { "mainJar", library("test:minecraft:1") },
                 { "assetIndex",
                   QJsonObject{ { "id", "test" }, { "sha1", "" }, { "size", 1 }, { "totalSize", 1 }, { "url", m_assetsUrl } } } };
    }
    static inline const QString m_assetsUrl = "http://localhost/assets.json";
    static inline const QStringList m_libraryFiles = { "library-1.jar", "ForgeWrapper-1.jar", "forge-1-installer.jar", "agent-1.jar",
                                                       "minecraft-1.jar" };

    static void installLibraries(MinecraftInstance* instance)
    {
        for (const auto& name : m_libraryFiles) {
            writeFile(instance->getLocalLibraryPath() + '/' + name, "jar");
        }
    }

    static void installAssets()
    {
        writeFile("assets/indexes/test.json",
                  json({ { "objects", QJsonObject{ { "a", QJsonObject{ { "hash", "aa11" }, { "size", 3 } } },
                                                   { "b", QJsonObject{ { "hash", "bb22" }, { "size", 3 } } } } } }));
        writeFile("assets/objects/aa/aa11", "aaa");
        writeFile("assets/objects/bb/bb22", "bbb");
    }

    QJsonObject servedAssetIndex()
    {
        QFile index("assets/indexes/test.json");
        m_server.set("assets.json", index.open(QIODevice::ReadOnly) ? index.readAll() : QByteArray());
        return { { "id", "test" }, { "sha1", "" }, { "size", 1 }, { "totalSize", 1 }, { "url", m_server.url("assets.json") } };
    }

    /// Creates an instance, which already exists
    class CreationTask : public InstanceTask {
       public:
        explicit CreationTask(MinecraftInstance* instance) : m_instance(instance) {}

       protected:
        void executeTask() override { downloadFiles(m_instance); }

       private:
        MinecraftInstance* m_instance;
    };

    static MinecraftAccountPtr makeMicrosoftAccount()
    {
        auto account = MinecraftAccount::createBlankMSA();
        auto* data = account->accountData();
        data->minecraftEntitlement = { .ownsMinecraft = true, .canPlayMinecraft = true, .validity = Validity::Certain };
        data->minecraftProfile.id = "00000000000000000000000000000001";
        data->minecraftProfile.name = "Tester";
        data->minecraftProfile.validity = Validity::Certain;
        data->yggdrasilToken.token = "secret-token";
        data->yggdrasilToken.issueInstant = QDateTime::currentDateTimeUtc();
        data->yggdrasilToken.notAfter = QDateTime::currentDateTimeUtc().addDays(1);
        data->yggdrasilToken.validity = Validity::Certain;
        data->validity_ = Validity::Certain;
        data->accountState = AccountState::Online;
        return account;
    }

    /// Answers every message box while it exists
    class MessageBoxAnswer {
       public:
        explicit MessageBoxAnswer(QMessageBox::StandardButton button)
        {
            connect(&m_timer, &QTimer::timeout, &m_timer, [this, button] {
                for (auto* widget : QApplication::topLevelWidgets()) {
                    if (auto* box = qobject_cast<QMessageBox*>(widget); box && box->isVisible()) {
                        text += box->text();
                        titles << box->windowTitle();
                        details += box->detailedText();
                        // custom buttons stand for the positive answer
                        QAbstractButton* choice = box->button(button);
                        for (auto* other : box->buttons()) {
                            if (button == QMessageBox::Yes && choice == nullptr && box->buttonRole(other) == QMessageBox::AcceptRole) {
                                choice = other;
                            }
                        }
                        if (choice != nullptr) {
                            choice->click();
                        } else {
                            box->reject();
                        }
                        return;
                    }
                }
            });
            m_timer.start(20);
        }

        QString text;
        QString details;
        QStringList titles;

       private:
        QTimer m_timer;
    };

    Outcome runOfflineCheck(MinecraftInstance* instance, QStringList* log = nullptr)
    {
        auto launch = LaunchTask::create(instance);
        auto step = makeShared<EnsureOfflineLibraries>(launch.get(), instance);
        if (log != nullptr) {
            connect(step.get(), &LaunchStep::logLine, step.get(), [log](const QString& line) { *log << line; });
        }
        launch->appendStep(step);
        Outcome outcome;
        track(step.get(), outcome);
        launch->start();
        [&] { QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, kTimeout); }();
        return outcome;
    }

    /// Stands in for ForgeWrapper. It "installs" once, which fails as long as there is a file called no-internet.
    /// Compiles a single class into a jar
    bool buildJar(const QString& jar, const QString& className, const QByteArray& source)
    {
        if (QString(JLINK_EXECUTABLE).isEmpty()) {
            return false;
        }
        const QDir bin = QFileInfo(JLINK_EXECUTABLE).dir();
        const QString root = m_runtimeSource.filePath(className);
        writeFile(root + '/' + className + ".java", source);
        auto run = [](const QString& program, const QStringList& arguments) {
            QProcess process;
            process.start(program, arguments);
            return process.waitForFinished(60000) && process.exitCode() == 0;
        };
        return run(bin.filePath("javac"), { "-d", root + "/classes", root + '/' + className + ".java" }) &&
               run(bin.filePath("jar"), { "cf", jar, "-C", root + "/classes", "." });
    }

    bool buildForgeWrapper(const QString& jar)
    {
        return buildJar(jar, "Installer",
                        R"(package io.github.zekerzhayard.forgewrapper.installer;
import java.io.File;
public class Installer {
    public static void getData(File libraries) {}
    public static boolean install(File libraries, File minecraft, File installer) throws Exception {
        File done = new File(libraries, "processed");
        if (done.exists()) return true;
        new java.net.URL(")" +
                            m_server.url("download").toUtf8() +
                            R"(").openStream().close();
        return done.createNewFile();
    }
})");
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
        APPLICATION->settings()->reset("NetworkRetryLimit");
        APPLICATION->settings()->reset("RequestTimeout");
        APPLICATION->settings()->reset("ResourceURLOverride");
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
        const QString savedJava = instance->settings()->get("JavaPath").toString();
        QVERIFY(QDir::isRelativePath(savedJava));
        QCOMPARE(QFileInfo(savedJava).absoluteFilePath(), installedJava());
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
        QVERIFY(QFileInfo(instance->settings()->get("JavaPath").toString()).absoluteFilePath() != installedJava());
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
        const QString savedJava = instance->settings()->get("JavaPath").toString();
        QVERIFY(QDir::isRelativePath(savedJava));
        QCOMPARE(QFileInfo(savedJava).absoluteFilePath(), installedJava());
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

    void ensureJavaRuntime_withInstalledJava_data()
    {
        QTest::addColumn<bool>("available");
        QTest::addColumn<bool>("downloadWorks");
        QTest::newRow("downloaded anyway") << true << true;
        QTest::newRow("failed download is reported") << true << false;
        QTest::newRow("nothing to download for this system") << false << false;
    }

    void ensureJavaRuntime_withInstalledJava()
    {
        NEEDS_JLINK();
        QFETCH(bool, available);
        QFETCH(bool, downloadWorks);
        auto instance = makeInstance("ensure-installed");
        QVERIFY(instance);
        serveJavaMeta("manifest.json");
        if (downloadWorks) {
            serveRuntime();
        }

        // the metadata stays loaded, so it has to be changed there
        auto* index = APPLICATION->metadataIndex();
        auto version = index->get("net.minecraft.java")->getVersion(QString("java%1").arg(kJavaMajor));
        if (!version->isLoaded()) {
            Outcome loaded;
            auto load = index->loadVersion("net.minecraft.java", version->version(), Net::Mode::Online);
            track(load.get(), loaded);
            load->start();
            QTRY_COMPARE_WITH_TIMEOUT(loaded.succeeded, 1, kTimeout);
        }
        const auto runtimes = version->data()->runtimes;
        if (!available) {
            version->data()->runtimes.clear();
        }
        auto restoreRuntimes = qScopeGuard([&] { version->data()->runtimes = runtimes; });

        // pretend that a compatible Java is installed on this system
        auto* javas = APPLICATION->javalist();
        if (!javas->isLoaded()) {
            Outcome loaded;
            auto load = javas->getLoadTask();
            track(load.get(), loaded);
            QTRY_COMPARE_WITH_TIMEOUT(loaded.finished, 1, 60000);
        }
        QList<BaseVersion::Ptr> previous;
        for (int i = 0; i < javas->count(); i++) {
            previous.append(javas->at(i));
        }
        const QString systemJava = m_runtimeSource.filePath("image/bin/" + JavaUtils::javaExecutable);
        javas->updateListData({ std::make_shared<JavaInstall>(QString("%1.0.1").arg(kJavaMajor), "64", systemJava) });
        auto restoreJavas = qScopeGuard([&] { javas->updateListData(previous); });

        auto java = std::make_shared<QString>();
        EnsureJavaRuntimeTask task(instance.get(), java);
        Outcome outcome;
        track(&task, outcome);
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, kTimeout);
        QCOMPARE(outcome.succeeded, !available || downloadWorks ? 1 : 0);
        QCOMPARE(task.downloadedRuntime(), downloadWorks);
        QCOMPARE(*java, !available ? systemJava : downloadWorks ? installedJava() : QString());
        QCOMPARE(QFile::exists(installedJava()), downloadWorks);
    }

    void ensureJavaRuntime_prefersWantedName()
    {
        NEEDS_JLINK();
        // the first major only has another runtime for this system
        const int otherMajor = kJavaMajor - 1;
        auto instance = makeInstance("ensure-majors", { { "compatibleJavaMajors", QJsonArray{ otherMajor, kJavaMajor } } });
        QVERIFY(instance);
        serveJavaMeta("manifest.json");
        serveRuntime();
        const QString time = "2024-01-01T00:00:00+00:00";
        m_server.set(QString("net.minecraft.java/java%1.json").arg(otherMajor),
                     json({ { "formatVersion", 1 },
                            { "uid", "net.minecraft.java" },
                            { "name", "Java" },
                            { "version", QString("java%1").arg(otherMajor) },
                            { "releaseTime", time },
                            { "runtimes", QJsonArray{ QJsonObject{ { "name", "other-runtime" },
                                                                   { "vendor", "test" },
                                                                   { "url", m_server.url("manifest.json") },
                                                                   { "releaseTime", time },
                                                                   { "downloadType", "manifest" },
                                                                   { "packageType", "jre" },
                                                                   { "runtimeOS", SysInfo::getSupportedJavaArchitecture() },
                                                                   { "version", QJsonObject{ { "major", otherMajor } } } } } } }));

        auto java = std::make_shared<QString>();
        EnsureJavaRuntimeTask task(instance.get(), java);
        Outcome outcome;
        track(&task, outcome);
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, kTimeout);
        QCOMPARE(outcome.succeeded, 1);
        QVERIFY(m_server.requests.contains(QString("/net.minecraft.java/java%1.json").arg(otherMajor)));
        QCOMPARE(*java, installedJava());
        QVERIFY(!QDir(APPLICATION->javaPath()).exists("other-runtime"));
    }

    void ensureJavaRuntime_unknownRequirements_data()
    {
        QTest::addColumn<bool>("installed");
        QTest::newRow("Java installed") << true;
        QTest::newRow("no Java") << false;
    }

    void ensureJavaRuntime_unknownRequirements()
    {
        NEEDS_JLINK();
        QFETCH(bool, installed);
        auto instance = makeInstance("ensure-unknown", { { "compatibleJavaMajors", QJsonArray{} }, { "compatibleJavaName", "" } });
        QVERIFY(instance);
        auto* javas = APPLICATION->javalist();
        if (!javas->isLoaded()) {
            Outcome loaded;
            auto load = javas->getLoadTask();
            track(load.get(), loaded);
            QTRY_COMPARE_WITH_TIMEOUT(loaded.finished, 1, 60000);
        }
        QList<BaseVersion::Ptr> previous;
        for (int i = 0; i < javas->count(); i++) {
            previous.append(javas->at(i));
        }
        const QString systemJava = m_runtimeSource.filePath("image/bin/" + JavaUtils::javaExecutable);
        QList<BaseVersion::Ptr> available;
        if (installed) {
            available.append(std::make_shared<JavaInstall>("17.0.1", "64", systemJava));
        }
        javas->updateListData(available);
        auto restoreJavas = qScopeGuard([&] { javas->updateListData(previous); });

        auto java = std::make_shared<QString>();
        EnsureJavaRuntimeTask task(instance.get(), java);
        Outcome outcome;
        track(&task, outcome);
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, kTimeout);
        QCOMPARE(outcome.succeeded, installed ? 1 : 0);
        QCOMPARE(*java, installed ? systemJava : QString());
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

    void runtimeContext_defaultsToThisSystem()
    {
        auto instance = makeInstance("context");
        QVERIFY(instance);
        // Java has never been checked
        instance->settings()->set("JavaArchitecture", "");
        instance->settings()->set("JavaRealArchitecture", "");
        instance->updateRuntimeContext();
        QVERIFY(instance->settings()->get("JavaArchitecture").toString().isEmpty());
        const auto context = instance->runtimeContext();
        QCOMPARE(context.javaArchitecture, QSysInfo::WordSize == 64 ? "64" : "32");
        QVERIFY(!context.getClassifier().endsWith('-'));

        instance->settings()->set("OverrideJavaLocation", true);
        instance->settings()->set("JavaRealArchitecture", "x86");
        instance->settings()->set("JavaArchitecture", "32");
        instance->updateRuntimeContext();
        QCOMPARE(instance->runtimeContext().javaArchitecture, "32");
        QCOMPARE(instance->runtimeContext().mappedJavaRealArchitecture(), "x86");
    }

    void offlineCheck_listsMissingLibraries()
    {
        auto instance = makeInstance("libraries", completeMetadata());
        QVERIFY(instance);
        installLibraries(instance.get());
        QCOMPARE(OfflineReadiness::missingLibraryFiles(instance.get()), QStringList());

        for (const auto& name : m_libraryFiles) {
            QVERIFY(QFile::remove(instance->getLocalLibraryPath() + '/' + name));
            const auto missing = OfflineReadiness::missingLibraryFiles(instance.get());
            QCOMPARE(missing.size(), 1);
            QCOMPARE(QFileInfo(missing.first()).fileName(), name);
            QStringList log;
            QCOMPARE(runOfflineCheck(instance.get(), &log).failed, 1);
            QVERIFY(log.join('\n').contains(name));
            installLibraries(instance.get());
        }
    }

    void offlineCheck_findsIncompleteAssets()
    {
        auto instance = makeInstance("assets", completeMetadata());
        QVERIFY(instance);
        installAssets();
        QVERIFY(OfflineReadiness::checkAssets(instance.get()).isComplete());

        writeFile("assets/objects/aa/aa11", "a");  // incomplete
        QCOMPARE(OfflineReadiness::checkAssets(instance.get()).missing, QStringList{ "a" });
        QVERIFY(QFile::remove("assets/objects/bb/bb22"));
        QCOMPARE(OfflineReadiness::checkAssets(instance.get()).missing, (QStringList{ "a", "b" }));
        QCOMPARE(OfflineReadiness::checkAssets(instance.get()).total, 2);
        writeFile("assets/indexes/test.json", "{");
        QVERIFY(!OfflineReadiness::checkAssets(instance.get()).indexUsable);
        QVERIFY(QFile::remove("assets/indexes/test.json"));
        QVERIFY(!OfflineReadiness::checkAssets(instance.get()).indexUsable);
    }

    void offlineCheck_asksAboutAssets_data()
    {
        QTest::addColumn<bool>("index");
        QTest::addColumn<bool>("launch");
        QTest::newRow("no index, launch") << false << true;
        QTest::newRow("no index, cancel") << false << false;
        QTest::newRow("no objects, launch") << true << true;
        QTest::newRow("no objects, cancel") << true << false;
    }

    void offlineCheck_asksAboutAssets()
    {
        QFETCH(bool, index);
        QFETCH(bool, launch);
        auto instance = makeInstance("ask-assets", completeMetadata());
        QVERIFY(instance);
        installLibraries(instance.get());
        installAssets();
        QVERIFY(QFile::remove(index ? "assets/objects/bb/bb22" : "assets/indexes/test.json"));
        MessageBoxAnswer answer(launch ? QMessageBox::Yes : QMessageBox::No);
        const auto outcome = runOfflineCheck(instance.get());
        QCOMPARE(outcome.succeeded, launch ? 1 : 0);
        QCOMPARE(outcome.failed, launch ? 0 : 1);
        QVERIFY2(answer.text.contains(index ? "1 of 2" : "list of game assets"), qPrintable(answer.text));
    }

    void offlineCheck_acceptsFolders()
    {
        auto instance = makeInstance("folders", completeMetadata());
        QVERIFY(instance);
        installLibraries(instance.get());
        const QString library = instance->getLocalLibraryPath() + "/library-1.jar";
        QVERIFY(QFile::remove(library));
        QVERIFY(QDir().mkpath(library));
        QCOMPARE(OfflineReadiness::missingLibraryFiles(instance.get()), QStringList());
    }

    void offlineCheck_acceptsCopiedAssets_data()
    {
        QTest::addColumn<QString>("type");
        QTest::newRow("virtual") << "virtual";
        QTest::newRow("resources") << "map_to_resources";
    }

    void offlineCheck_acceptsCopiedAssets()
    {
        QFETCH(QString, type);
        auto instance = makeInstance("copied-assets", completeMetadata());
        QVERIFY(instance);
        writeFile("assets/indexes/test.json",
                  json({ { type, true }, { "objects", QJsonObject{ { "a", QJsonObject{ { "hash", "cc33" }, { "size", 3 } } } } } }));
        QCOMPARE(OfflineReadiness::checkAssets(instance.get()).missing, QStringList{ "a" });
        const QString copy = (type == "virtual" ? "assets/virtual/test" : instance->resourcesDir()) + "/a";
        writeFile(copy, "ccc");
        QVERIFY(OfflineReadiness::checkAssets(instance.get()).isComplete());
        QVERIFY(QFile::remove(copy));
    }

    void offlineCheck_rejectsInvalidAssetIndex_data()
    {
        QTest::addColumn<QByteArray>("index");
        QTest::newRow("no objects") << QByteArray("{}");
        QTest::newRow("objects are no object") << QByteArray(R"({"objects": 1})");
        QTest::newRow("no size") << QByteArray(R"({"objects": {"a": {"hash": "aa11"}}})");
        QTest::newRow("no hash") << QByteArray(R"({"objects": {"a": {"size": 3}}})");
    }

    void offlineCheck_rejectsInvalidAssetIndex()
    {
        QFETCH(QByteArray, index);
        auto instance = makeInstance("invalid-assets", completeMetadata());
        QVERIFY(instance);
        installAssets();
        writeFile("assets/indexes/test.json", index);
        QVERIFY(!OfflineReadiness::checkAssets(instance.get()).indexUsable);
    }

    void download_usesConfiguredJava_data()
    {
        QTest::addColumn<bool>("pinned");
        QTest::newRow("selected for the instance") << false;
        QTest::newRow("pinned") << true;
    }

    void download_usesConfiguredJava()
    {
        NEEDS_JLINK();
        QFETCH(bool, pinned);
        auto instance = makeInstance("configured-java");
        QVERIFY(instance);
        serveJavaMeta("manifest.json");
        serveRuntime();
        const QString java = m_runtimeSource.filePath("image/bin/" + JavaUtils::javaExecutable);
        auto* settings = instance->settings();
        settings->set("IgnoreJavaCompatibility", true);
        if (pinned) {
            APPLICATION->settings()->set("PinnedJavaPaths", QString(json({ { QString::number(kJavaMajor), java } })));
        } else {
            settings->set("OverrideJavaLocation", true);
            settings->set("JavaPath", java);
        }
        auto result = std::make_shared<PreparedJava>();
        PrepareJavaTask task(instance.get(), result);
        Outcome outcome;
        track(&task, outcome);
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, 60000);
        APPLICATION->settings()->reset("PinnedJavaPaths");
        QCOMPARE(outcome.succeeded, 1);
        QCOMPARE(result->problem, QString());
        QCOMPARE(QFileInfo(result->path), QFileInfo(java));
        // the libraries are selected with this
        QVERIFY(!settings->get("JavaRealArchitecture").toString().isEmpty());
        QCOMPARE(instance->runtimeContext().javaRealArchitecture, settings->get("JavaRealArchitecture").toString());
        QVERIFY(!QFile::exists(installedJava()));
        QVERIFY(!instance->isRunning());
        QVERIFY(!instance->hasCrashed());
    }

    void download_withoutJava_data()
    {
        QTest::addColumn<bool>("download");
        QTest::newRow("download enabled") << true;
        QTest::newRow("download disabled") << false;
    }

    void download_withoutJava()
    {
        QFETCH(bool, download);
        auto metadata = completeMetadata();
        installAssets();
        metadata["assetIndex"] = servedAssetIndex();
        auto instance = makeInstance("download-without-java", metadata);
        QVERIFY(instance);
        installLibraries(instance.get());
        APPLICATION->settings()->set("AutomaticJavaDownload", download);
        QVERIFY(QFile::remove("assets/indexes/test.json"));
        SequentialTask tasks;
        for (const auto& task : instance->createDownloadTasks()) {
            tasks.addTask(task);
        }
        Outcome outcome;
        track(&tasks, outcome);
        RetryDecliner decliner;
        tasks.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, 60000);
        // everything else is still downloaded
        QVERIFY(QFile::exists("assets/indexes/test.json"));
        QCOMPARE(outcome.failed, download && BuildConfig.JAVA_DOWNLOADER_ENABLED ? 1 : 0);
        QVERIFY(!instance->isRunning());
        QVERIFY(!instance->hasCrashed());
    }

    void download_skip()
    {
        auto metadata = completeMetadata();
        installAssets();
        metadata["assetIndex"] = servedAssetIndex();
        auto instance = makeInstance("skip", metadata);
        QVERIFY(instance);
        installLibraries(instance.get());
        APPLICATION->settings()->set("AutomaticJavaDownload", false);
        QVERIFY(QFile::remove("assets/indexes/test.json"));
        m_server.set("assets.json", { .hang = true });
        MessageBoxAnswer answer(QMessageBox::Ok);
        CreationTask task(instance.get());
        Outcome outcome;
        track(&task, outcome);
        task.start();
        QTRY_VERIFY_WITH_TIMEOUT(m_server.requests.contains("/assets.json"), 60000);
        QVERIFY(task.abort());
        QTRY_COMPARE(outcome.finished, 1);
        QCOMPARE(outcome.succeeded, 1);
        QTest::qWait(100);
        QCOMPARE(answer.text, QString());
    }

    void forgeProcessors_runInAdvance_data()
    {
        QTest::addColumn<bool>("prepared");
        QTest::addColumn<bool>("launch");
        QTest::newRow("prepared") << true << true;
        QTest::newRow("not prepared, cancel") << false << false;
        QTest::newRow("not prepared, launch anyway") << false << true;
    }

    void forgeProcessors_runInAdvance()
    {
        NEEDS_JLINK();
        QFETCH(bool, prepared);
        QFETCH(bool, launch);
        auto metadata = completeMetadata();
        installAssets();
        metadata["assetIndex"] = servedAssetIndex();
        metadata["mainClass"] = "io.github.zekerzhayard.forgewrapper.installer.Main";
        auto instance = makeInstance("forge", metadata);
        QVERIFY(instance);
        installLibraries(instance.get());
        QVERIFY(buildForgeWrapper(instance->getLocalLibraryPath() + "/ForgeWrapper-1.jar"));
        QVERIFY(QDir().mkpath("libraries"));
        QFile::remove("libraries/processed");
        m_server.set("download", "ok");

        if (prepared) {
            // the version of the test runtime is not the one it claims to be
            instance->settings()->set("IgnoreJavaCompatibility", true);
            if (BuildConfig.JAVA_DOWNLOADER_ENABLED) {
                // also downloads Java
                serveJavaMeta("manifest.json");
                serveRuntime();
            } else {
                instance->settings()->set("OverrideJavaLocation", true);
                instance->settings()->set("JavaPath", m_runtimeSource.filePath("image/bin/" + JavaUtils::javaExecutable));
            }
            SequentialTask preparation;
            for (const auto& task : instance->createDownloadTasks()) {
                preparation.addTask(task);
            }
            Outcome outcome;
            track(&preparation, outcome);
            preparation.start();
            QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, 60000);
            QVERIFY2(outcome.succeeded == 1, qPrintable(outcome.reason));
            QCOMPARE(works(installedJava()), BuildConfig.JAVA_DOWNLOADER_ENABLED);
            QVERIFY(QFile::exists("libraries/processed"));
            QVERIFY(!instance->isRunning());
        }

        instance->settings()->set("OverrideJavaLocation", true);
        instance->settings()->set("JavaPath", m_runtimeSource.filePath("image/bin/" + JavaUtils::javaExecutable));
        const auto requests = m_server.requests.count("/download");
        MessageBoxAnswer answer(launch ? QMessageBox::Yes : QMessageBox::No);
        QStringList log;
        const auto outcome = runOfflineCheck(instance.get(), &log);
        QCOMPARE(outcome.succeeded, launch ? 1 : 0);
        QCOMPARE(answer.text.contains("Forge"), !prepared);
        QCOMPARE(answer.details.contains("Not downloading"), !prepared);
        QCOMPARE(log.join('\n').contains("Not downloading"), !prepared);
        // the server can be reached, but must not be asked
        QCOMPARE(m_server.requests.count("/download"), requests);
        QCOMPARE(QFile::exists("libraries/processed"), prepared);
    }

    void networkFailure_classification_data()
    {
        using Error = QNetworkReply::NetworkError;
        using Failure = Task::NetworkFailure;
        QTest::addColumn<Error>("error");
        QTest::addColumn<Failure>("expected");
        QTest::newRow("no error") << Error::NoError << Failure::None;
        QTest::newRow("host not found") << Error::HostNotFoundError << Failure::Offline;
        QTest::newRow("no network") << Error::TemporaryNetworkFailureError << Failure::Offline;
        QTest::newRow("refused") << Error::ConnectionRefusedError << Failure::Connection;
        QTest::newRow("closed") << Error::RemoteHostClosedError << Failure::Connection;
        QTest::newRow("timeout") << Error::TimeoutError << Failure::Connection;
        QTest::newRow("transfer timeout") << Error::OperationCanceledError << Failure::Connection;
        QTest::newRow("captive portal") << Error::SslHandshakeFailedError << Failure::Connection;
        QTest::newRow("proxy") << Error::ProxyConnectionRefusedError << Failure::Connection;
        QTest::newRow("server error") << Error::ServiceUnavailableError << Failure::Connection;
        QTest::newRow("access denied") << Error::ContentAccessDenied << Failure::None;
        QTest::newRow("not found") << Error::ContentNotFoundError << Failure::None;
        QTest::newRow("unsupported protocol") << Error::ProtocolUnknownError << Failure::None;
    }

    void networkFailure_classification()
    {
        QFETCH(QNetworkReply::NetworkError, error);
        QTEST(Net::classifyError(error), "expected");
    }

    void networkFailure_combinesRequests_data()
    {
        QTest::addColumn<QStringList>("files");
        QTest::addColumn<Task::NetworkFailure>("expected");
        QTest::newRow("success") << QStringList{ "ok" } << Task::NetworkFailure::None;
        QTest::newRow("timeout") << QStringList{ "ok", "hang" } << Task::NetworkFailure::Connection;
        QTest::newRow("not found") << QStringList{ "ok", "missing" } << Task::NetworkFailure::None;
        QTest::newRow("both") << QStringList{ "hang", "missing" } << Task::NetworkFailure::None;
    }

    void networkFailure_combinesRequests()
    {
        QFETCH(QStringList, files);
        APPLICATION->settings()->set("RequestTimeout", 1);
        APPLICATION->settings()->set("NetworkRetryLimit", 0);
        m_server.set("ok", "ok");
        m_server.set("hang", { .hang = true });
        auto job = makeShared<NetJob>("test", APPLICATION->network());
        job->setAskRetry(false);
        for (const auto& file : files) {
            job->addNetAction(Net::Request::makeByteArray(QUrl(m_server.url(file))).first);
        }
        SequentialTask sequence;
        sequence.addTask(job);
        Outcome outcome;
        track(&sequence, outcome);
        sequence.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, kTimeout);
        QTEST(sequence.networkFailure(), "expected");
    }

    void launch_offlineFallback_data()
    {
        QTest::addColumn<Problem>("problem");
        QTest::addColumn<bool>("microsoft");
        QTest::addColumn<bool>("accept");
        QTest::addColumn<bool>("asks");
        QTest::addColumn<bool>("launchesOffline");
        QTest::newRow("offline account, no connection") << Problem::NoConnection << false << true << false << true;
        QTest::newRow("offline account, no connection for metadata") << Problem::MetadataNoConnection << false << true << false << true;
        QTest::newRow("offline account, server error, accept") << Problem::ServerError << false << true << true << true;
        QTest::newRow("offline account, server error, decline") << Problem::ServerError << false << false << true << false;
        QTest::newRow("Microsoft account, no connection, accept") << Problem::NoConnection << true << true << true << true;
        QTest::newRow("Microsoft account, no connection, decline") << Problem::NoConnection << true << false << true << false;
        QTest::newRow("Microsoft account, no connection for metadata") << Problem::MetadataNoConnection << true << true << true << true;
        QTest::newRow("Microsoft account, timeout") << Problem::Timeout << true << true << true << true;
        QTest::newRow("Microsoft account, connection refused") << Problem::Refused << true << true << true << true;
        QTest::newRow("Microsoft account, file not found") << Problem::NotFound << true << true << false << false;
        QTest::newRow("Microsoft account, aborted") << Problem::Aborted << true << true << false << false;
        QTest::newRow("offline account, aborted") << Problem::Aborted << false << true << false << false;
        QTest::newRow("offline account, unrelated download") << Problem::UnrelatedNoConnection << false << true << false << false;
        QTest::newRow("Microsoft account, unrelated download") << Problem::UnrelatedNoConnection << true << true << false << false;
    }

    void launch_offlineFallback()
    {
        NEEDS_JLINK();
        QFETCH(Problem, problem);
        QFETCH(bool, microsoft);
        QFETCH(bool, accept);
        QFETCH(bool, asks);
        QFETCH(bool, launchesOffline);

        auto* global = APPLICATION->settings();
        global->set("AutomaticJavaSwitch", false);
        global->set("NetworkRetryLimit", 0);
        global->set("RequestTimeout", problem == Problem::Timeout ? 1 : 60);
        global->set("ShowConsoleOnError", false);

        const bool noConnection = problem == Problem::NoConnection || problem == Problem::MetadataNoConnection;
        QString host = m_server.url();
        if (noConnection) {
            host = "http://host.invalid/";
        } else if (problem == Problem::Refused) {
            host = "http://127.0.0.1:1/";
        }
        if (problem == Problem::ServerError) {
            m_server.set("missing.jar", { .status = 503 });
        } else if (problem == Problem::Timeout || problem == Problem::Aborted) {
            m_server.set("missing.jar", { .hang = true });
        }
        const QJsonObject artifact{ { "url", host + "missing.jar" },
                                    { "sha1", "0000000000000000000000000000000000000000" },
                                    { "size", 1 } };
        auto metadata = completeMetadata();
        metadata["libraries"] =
            QJsonArray{ QJsonObject{ { "name", "test:missing:1" }, { "downloads", QJsonObject{ { "artifact", artifact } } } } };
        auto instance = makeInstance("fallback", metadata);
        QVERIFY(instance);
        installLibraries(instance.get());
        if (problem == Problem::UnrelatedNoConnection) {
            // failing to download metadata does not open a dialog, which would give away that there is a connection
            m_server.set("index.json", { .hang = true });
            m_server.set("test.unknown/index.json", { .hang = true });
        }
        if (problem == Problem::MetadataNoConnection || problem == Problem::UnrelatedNoConnection) {
            global->set("MetaURLOverride", host);
            auto* components = instance->getPackProfile();
            components->setComponentVersion("test.unknown", "1", true);
            components->saveNow();
        }
        instance->settings()->set("OverrideJavaLocation", true);
        instance->settings()->set("JavaPath", m_runtimeSource.filePath("image/bin/" + JavaUtils::javaExecutable));
        instance->settings()->set("IgnoreJavaCompatibility", true);
        instance->settings()->set("OverrideCommands", true);
        instance->settings()->set("PreLoadCommand",
                                  QString("\"%1\" -version").arg(m_runtimeSource.filePath("image/bin/" + JavaUtils::javaExecutable)));
        if (noConnection || problem == Problem::Refused) {
            // the test server is also the proxy, and would answer
            APPLICATION->updateProxySettings("None", "", 0, "", "");
        }
        auto restoreProxy = qScopeGuard([this] { APPLICATION->updateProxySettings("HTTP", "127.0.0.1", m_server.serverPort(), "", ""); });

        auto account = MinecraftAccount::createOffline("Tester");
        if (microsoft) {
            account = makeMicrosoftAccount();
        }

        QStringList logs;
        connect(instance.get(), &MinecraftInstance::launchTaskChanged, this, [&logs](LaunchTask* task) {
            if (task != nullptr) {
                auto model = task->getLogModel();
                connect(task, &Task::finished, task, [&logs, model] { logs << model->toPlainText(); });
            }
        });
        MessageBoxAnswer answer(accept ? QMessageBox::Yes : QMessageBox::No);
        RetryDecliner decliner;
        LaunchController controller;
        controller.setInstance(instance.get());
        controller.setAccountToUse(account);
        Outcome outcome;
        track(&controller, outcome);

        // whatever has to happen while the download is running, which is inside of the event loop of the progress dialog
        std::unique_ptr<NetJob> unrelated;
        QTimer whileDownloading;
        connect(&whileDownloading, &QTimer::timeout, this, [&] {
            if (m_server.requests.isEmpty()) {
                return;
            }
            whileDownloading.stop();
            if (problem == Problem::Aborted) {
                QVERIFY(instance->getLaunchTask()->abort());
                return;
            }
            auto* network = new QNetworkAccessManager(qApp);  // requests may outlive this function
            network->setProxy(QNetworkProxy::NoProxy);
            unrelated = std::make_unique<NetJob>("unrelated", network);
            unrelated->addNetAction(Net::Request::makeByteArray(QUrl("http://host.invalid/icon")).first);
            connect(unrelated.get(), &Task::finished, this, [&] {
                m_server.answerPending({ .status = 404 });
                QCOMPARE(unrelated->networkFailure(), Task::NetworkFailure::Offline);
            });
            unrelated->start();
        });
        if (problem == Problem::Aborted || problem == Problem::UnrelatedNoConnection) {
            whileDownloading.start(20);
        }

        controller.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, 60000);
        // a library is missing, so launching offline fails as well
        QCOMPARE(outcome.failed, 1);
        QCOMPARE(answer.titles.count("Launch offline?"), asks ? 1 : 0);
        QVERIFY2(logs.value(0).contains(microsoft ? "in online mode" : "in offline-account mode"), qPrintable(logs.join("=====\n")));
        QCOMPARE(logs.size(), launchesOffline ? 2 : 1);
        QVERIFY2(logs.first().contains("Pre-Load command ran successfully"), qPrintable(logs.first()));
        QCOMPARE(logs.join('\n').count("Running Pre-Load command"), 1);
        const bool failsOnMetadata = problem == Problem::MetadataNoConnection || problem == Problem::UnrelatedNoConnection;
        QCOMPARE(logs.first().contains("test.unknown"), failsOnMetadata);
        if (launchesOffline) {
            QVERIFY(logs.last().contains("in offline mode"));
            QVERIFY2(outcome.reason.contains("Offline Mode"), qPrintable(outcome.reason));
        } else {
            QVERIFY2(!outcome.reason.contains("Offline Mode"), qPrintable(outcome.reason));
        }
        QVERIFY(!instance->isRunning());
        if (problem == Problem::UnrelatedNoConnection) {
            QVERIFY(unrelated && unrelated->isFinished());
        }
    }

    /// Starts a program instead of the game, which only writes down its arguments
    void launch_offlineFallbackStartsGame()
    {
        NEEDS_JLINK();
        auto* global = APPLICATION->settings();
        global->set("AutomaticJavaSwitch", false);
        global->set("NetworkRetryLimit", 0);
        global->set("ShowConsoleOnError", false);
        // everything is there, but checking for updated component metadata fails online
        installAssets();
        auto metadata = completeMetadata();
        metadata["assetIndex"] = servedAssetIndex();
        metadata.remove("+agents");
        metadata["mainClass"] = "Game";
        metadata["minecraftArguments"] = "${auth_player_name} ${auth_uuid} ${auth_access_token} ${auth_session}";
        const QString cachedUid = "test.cached.starts";
        const QByteArray cachedVersionJson =
            json({ { "formatVersion", 1 },
                   { "uid", cachedUid },
                   { "name", "Cached" },
                   { "version", "1" },
                   { "releaseTime", "2020-01-01T00:00:00+00:00" } });
        writeFile(QDir("meta").absoluteFilePath(cachedUid + "/1.json"), cachedVersionJson);
        global->set("MetaURLOverride", m_server.url());
        m_server.set("index.json", { .status = 503 });
        m_server.set(cachedUid + "/index.json", { .status = 503 });
        auto instance = makeInstance("starts", metadata);
        QVERIFY(instance);
        auto* components = instance->getPackProfile();
        components->setComponentVersion(cachedUid, "1", true);
        components->saveNow();
        installLibraries(instance.get());
        const QString output = instance->instanceRoot() + "/arguments";
        QVERIFY(buildJar(instance->getLocalLibraryPath() + "/library-1.jar", "Game", R"(
public class Game {
    public static void main(String[] args) throws Exception {
        java.nio.file.Files.write(java.nio.file.Paths.get("../arguments"), java.util.Arrays.asList(args));
    }
})"));
        instance->settings()->set("OverrideJavaLocation", true);
        instance->settings()->set("JavaPath", m_runtimeSource.filePath("image/bin/" + JavaUtils::javaExecutable));
        instance->settings()->set("IgnoreJavaCompatibility", true);

        QString log;
        connect(instance.get(), &MinecraftInstance::launchTaskChanged, this, [&log](LaunchTask* task) {
            if (task != nullptr) {
                auto model = task->getLogModel();
                connect(task, &Task::finished, task, [&log, model] { log += model->toPlainText(); });
            }
        });
        MessageBoxAnswer answer(QMessageBox::Yes);
        RetryDecliner decliner;
        LaunchController controller;
        controller.setInstance(instance.get());
        controller.setAccountToUse(makeMicrosoftAccount());
        Outcome outcome;
        track(&controller, outcome);
        controller.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.finished, 1, 60000);
        QVERIFY2(outcome.succeeded == 1, qPrintable(outcome.reason + log));
        QCOMPARE(answer.titles.count("Launch offline?"), 1);

        QFile file(output);
        QVERIFY2(file.open(QIODevice::ReadOnly | QIODevice::Text), qPrintable(log));
        const auto arguments = QString::fromUtf8(file.readAll()).split('\n');
        QCOMPARE(arguments.value(0), "Tester");
        QCOMPARE(arguments.value(1), "00000000000000000000000000000001");
        const QString token = MinecraftAccount::generateOfflineAccessToken("Tester");
        QCOMPARE(arguments.value(2), token);
        QCOMPARE(arguments.value(3), "token:" + token + ":00000000000000000000000000000001");
    }

    void networkFailure_isOfLatestAttempt()
    {
        m_server.set("file", { .status = 503 });
        auto [request, response] = Net::Request::makeByteArray(QUrl(m_server.url("file")));
        request->setNetwork(APPLICATION->network());
        Outcome outcome;
        track(request.get(), outcome);
        request->start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.failed, 1, kTimeout);
        QCOMPARE(request->networkFailure(), Task::NetworkFailure::Connection);
        m_server.set("file", { .status = 404 });
        request->start();
        QCOMPARE(request->networkFailure(), Task::NetworkFailure::None);
        QTRY_COMPARE_WITH_TIMEOUT(outcome.failed, 2, kTimeout);
        QCOMPARE(request->networkFailure(), Task::NetworkFailure::None);
    }

    void networkFailure_isKeptByParent()
    {
        // a task which is also used elsewhere, and started again there
        struct SharedTask : Task {
            NetworkFailure failure = NetworkFailure::Offline;
            NetworkFailure networkFailure() const override { return failure; }
            void executeTask() override { emitFailed("test"); }
        };
        auto shared = makeShared<SharedTask>();
        SequentialTask sequence;
        sequence.addTask(shared);
        Outcome outcome;
        track(&sequence, outcome);
        sequence.start();
        QTRY_COMPARE(outcome.failed, 1);
        shared->failure = Task::NetworkFailure::None;
        QCOMPARE(sequence.networkFailure(), Task::NetworkFailure::Offline);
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

    static QByteArray versionListPayload(const QString& uid)
    {
        return json({ { "formatVersion", 1 }, { "name", uid }, { "uid", uid }, { "versions", QJsonArray() } });
    }

    static QString sha256Hex(const QByteArray& data)
    {
        return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
    }

    void metaLoad_offlineDoesNotAttachToHungOnlineTask()
    {
        const QString uid = "test.offline.hung";
        const QString relPath = uid + "/index.json";
        const QString filePath = QDir("meta").absoluteFilePath(relPath);
        const QByteArray body = versionListPayload(uid);
        writeFile(filePath, body);

        APPLICATION->settings()->set("MetaURLOverride", m_server.url());
        m_server.set(relPath, TestServer::Response{ .hang = true });

        Meta::VersionList list(uid);
        auto onlineTask = list.loadTask(Net::Mode::Online, true);
        Outcome onlineOutcome;
        track(onlineTask.get(), onlineOutcome);
        onlineTask->start();
        QTRY_COMPARE_WITH_TIMEOUT(m_server.requests.count("/" + relPath), 1, kTimeout);
        QVERIFY(onlineTask->isRunning());

        auto offlineTask = list.loadTask(Net::Mode::Offline);
        QVERIFY(offlineTask.get() != onlineTask.get());
        QVERIFY(!offlineTask->isRunning());
        Outcome offlineOutcome;
        track(offlineTask.get(), offlineOutcome);
        offlineTask->start();
        QCOMPARE(offlineOutcome.succeeded, 1);
        QCOMPARE(list.status(), Meta::BaseEntity::LoadStatus::Local);
        QVERIFY(onlineTask->isRunning());

        m_server.answerPending(TestServer::Response{ .body = body });
        QTRY_COMPARE_WITH_TIMEOUT(onlineOutcome.succeeded, 1, kTimeout);
        QCOMPARE(list.status(), Meta::BaseEntity::LoadStatus::Remote);
    }

    void metaLoad_offlineMissingDoesNotAttachToHungOnlineTask()
    {
        const QString uid = "test.offline.missing";
        const QString relPath = uid + "/index.json";
        QFile::remove(QDir("meta").absoluteFilePath(relPath));

        APPLICATION->settings()->set("MetaURLOverride", m_server.url());
        m_server.set(relPath, TestServer::Response{ .hang = true });

        Meta::VersionList list(uid);
        auto onlineTask = list.loadTask(Net::Mode::Online, true);
        Outcome onlineOutcome;
        track(onlineTask.get(), onlineOutcome);
        onlineTask->start();
        QTRY_COMPARE_WITH_TIMEOUT(m_server.requests.count("/" + relPath), 1, kTimeout);

        auto offlineTask = list.loadTask(Net::Mode::Offline);
        QVERIFY(offlineTask.get() != onlineTask.get());
        Outcome offlineOutcome;
        track(offlineTask.get(), offlineOutcome);
        offlineTask->start();
        QCOMPARE(offlineOutcome.failed, 1);
        QVERIFY2(offlineOutcome.reason.contains("not cached locally"), qPrintable(offlineOutcome.reason));
        QVERIFY(onlineTask->isRunning());

        onlineTask->abort();
        QTRY_COMPARE_WITH_TIMEOUT(onlineOutcome.aborted, 1, kTimeout);
    }

    void metaLoad_deduplicatesCompatibleOnlineTasks()
    {
        const QString uid = "test.online.dedup";
        const QString relPath = uid + "/index.json";
        const QByteArray body = versionListPayload(uid);
        QFile::remove(QDir("meta").absoluteFilePath(relPath));

        APPLICATION->settings()->set("MetaURLOverride", m_server.url());
        m_server.set(relPath, TestServer::Response{ .hang = true });

        Meta::VersionList list(uid);
        auto first = list.loadTask(Net::Mode::Online, false);
        auto second = list.loadTask(Net::Mode::Online, false);
        QVERIFY(first.get() != second.get());

        Outcome o1, o2, o3;
        track(first.get(), o1);
        track(second.get(), o2);
        first->start();
        second->start();
        QTRY_COMPARE_WITH_TIMEOUT(m_server.requests.count("/" + relPath), 1, kTimeout);

        auto third = list.loadTask(Net::Mode::Online, false);
        track(third.get(), o3);
        third->start();

        m_server.answerPending(TestServer::Response{ .body = body });
        QTRY_COMPARE_WITH_TIMEOUT(o1.succeeded, 1, kTimeout);
        QTRY_COMPARE_WITH_TIMEOUT(o2.succeeded, 1, kTimeout);
        QTRY_COMPARE_WITH_TIMEOUT(o3.succeeded, 1, kTimeout);
        QCOMPARE(m_server.requests.count("/" + relPath), 1);
    }

    void metaLoad_abortingFirstSubscriberKeepsSecondAlive()
    {
        const QString uid = "test.online.abortfirst";
        const QString relPath = uid + "/index.json";
        const QByteArray body = versionListPayload(uid);
        QFile::remove(QDir("meta").absoluteFilePath(relPath));

        APPLICATION->settings()->set("MetaURLOverride", m_server.url());
        m_server.set(relPath, TestServer::Response{ .hang = true });

        Meta::VersionList list(uid);
        auto first = list.loadTask(Net::Mode::Online, true);
        auto second = list.loadTask(Net::Mode::Online, true);
        Outcome o1, o2;
        track(first.get(), o1);
        track(second.get(), o2);
        first->start();
        second->start();
        QTRY_COMPARE_WITH_TIMEOUT(m_server.requests.count("/" + relPath), 1, kTimeout);

        QVERIFY(first->canAbort());
        QVERIFY(first->abort());
        QCOMPARE(o1.aborted, 1);
        QVERIFY(second->isRunning());

        m_server.answerPending(TestServer::Response{ .body = body });
        QTRY_COMPARE_WITH_TIMEOUT(o2.succeeded, 1, kTimeout);
        QCOMPARE(list.status(), Meta::BaseEntity::LoadStatus::Remote);
    }

    void metaLoad_abortingLastSubscriberAllowsRetry()
    {
        const QString uid = "test.online.abortlast";
        const QString relPath = uid + "/index.json";
        const QByteArray body = versionListPayload(uid);
        QFile::remove(QDir("meta").absoluteFilePath(relPath));

        APPLICATION->settings()->set("MetaURLOverride", m_server.url());
        m_server.set(relPath, TestServer::Response{ .hang = true });

        Meta::VersionList list(uid);
        auto first = list.loadTask(Net::Mode::Online, true);
        Outcome o1, o2;
        Task::Ptr retry;
        track(first.get(), o1);
        connect(first.get(), &Task::aborted, first.get(), [&] {
            m_server.set(relPath, body);
            retry = list.loadTask(Net::Mode::Online, true);
            track(retry.get(), o2);
            retry->start();
        });
        first->start();
        QTRY_COMPARE_WITH_TIMEOUT(m_server.requests.count("/" + relPath), 1, kTimeout);

        QVERIFY(first->abort());
        QCOMPARE(o1.aborted, 1);
        QTRY_COMPARE_WITH_TIMEOUT(o2.succeeded, 1, kTimeout);
        QCOMPARE(m_server.requests.count("/" + relPath), 2);
    }

    void metaLoad_detachedDownloadUpdatesEntity()
    {
        const QString uid = "test.online.detached";
        const QString relPath = uid + "/index.json";
        const QByteArray body = versionListPayload(uid);
        QFile::remove(QDir("meta").absoluteFilePath(relPath));

        APPLICATION->settings()->set("MetaURLOverride", m_server.url());
        m_server.set(relPath, TestServer::Response{ .hang = true });

        Meta::VersionList list(uid);
        auto task = list.loadTask(Net::Mode::Online, true);
        task->start();
        QTRY_COMPARE_WITH_TIMEOUT(m_server.requests.count("/" + relPath), 1, kTimeout);

        task.reset();
        m_server.answerPending(TestServer::Response{ .body = body });
        QTRY_COMPARE_WITH_TIMEOUT(list.status(), Meta::BaseEntity::LoadStatus::Remote, kTimeout);
    }

    void metaLoad_forcedReloadFromSucceededSlotCompletes()
    {
        const QString uid = "test.online.forcedslot";
        const QString relPath = uid + "/index.json";
        const QByteArray body = versionListPayload(uid);
        QFile::remove(QDir("meta").absoluteFilePath(relPath));

        APPLICATION->settings()->set("MetaURLOverride", m_server.url());
        m_server.set(relPath, body);

        Meta::VersionList list(uid);
        auto first = list.loadTask(Net::Mode::Online, false);
        Outcome o1, o2;
        Task::Ptr forced;
        track(first.get(), o1);
        connect(first.get(), &Task::succeeded, first.get(), [&] {
            forced = list.loadTask(Net::Mode::Online, true);
            track(forced.get(), o2);
            forced->start();
        });
        first->start();
        QTRY_COMPARE_WITH_TIMEOUT(o1.succeeded, 1, kTimeout);
        QTRY_COMPARE_WITH_TIMEOUT(o2.succeeded, 1, kTimeout);
        QCOMPARE(m_server.requests.count("/" + relPath), 2);
    }

    void metaLoad_waitingIncompatibleTaskCanBeAborted()
    {
        const QString uid = "test.online.abortwait";
        const QString relPath = uid + "/index.json";
        const QByteArray body = versionListPayload(uid);
        QFile::remove(QDir("meta").absoluteFilePath(relPath));

        APPLICATION->settings()->set("MetaURLOverride", m_server.url());
        m_server.set(relPath, TestServer::Response{ .hang = true });

        Meta::VersionList list(uid);
        auto normal = list.loadTask(Net::Mode::Online, false);
        auto forced = list.loadTask(Net::Mode::Online, true);
        Outcome o1, o2;
        track(normal.get(), o1);
        track(forced.get(), o2);
        normal->start();
        QTRY_COMPARE_WITH_TIMEOUT(m_server.requests.count("/" + relPath), 1, kTimeout);

        forced->start();
        QVERIFY(forced->isRunning());
        QVERIFY(forced->canAbort());
        QVERIFY(forced->abort());
        QCOMPARE(o2.aborted, 1);
        QVERIFY(normal->isRunning());

        m_server.answerPending(TestServer::Response{ .body = body });
        QTRY_COMPARE_WITH_TIMEOUT(o1.succeeded, 1, kTimeout);
    }

    void metaLoad_hashChangeInFlightLeavesIsLoadedFalse()
    {
        const QString uid = "test.online.hashchange";
        const QString relPath = uid + "/index.json";
        const QByteArray body = versionListPayload(uid);
        const QString initialHash = sha256Hex(body);
        const QString newerHash = sha256Hex("newer-content");
        QFile::remove(QDir("meta").absoluteFilePath(relPath));

        APPLICATION->settings()->set("MetaURLOverride", m_server.url());
        m_server.set(relPath, TestServer::Response{ .hang = true });

        Meta::VersionList list(uid);
        list.setSha256(initialHash);
        auto task = list.loadTask(Net::Mode::Online, true);
        Outcome outcome;
        track(task.get(), outcome);
        task->start();
        QTRY_COMPARE_WITH_TIMEOUT(m_server.requests.count("/" + relPath), 1, kTimeout);

        list.setSha256(newerHash);
        m_server.answerPending(TestServer::Response{ .body = body });
        QTRY_COMPARE_WITH_TIMEOUT(outcome.succeeded, 1, kTimeout);
        QVERIFY(!list.isLoaded());
    }

    void metaLoad_entityDestroyedDuringActiveDownload()
    {
        const QString uid = "test.online.destroy";
        const QString relPath = uid + "/index.json";
        const QByteArray body = versionListPayload(uid);
        QFile::remove(QDir("meta").absoluteFilePath(relPath));

        APPLICATION->settings()->set("MetaURLOverride", m_server.url());
        m_server.set(relPath, TestServer::Response{ .hang = true });

        auto list = std::make_unique<Meta::VersionList>(uid);
        auto task = list->loadTask(Net::Mode::Online, true);
        Outcome outcome;
        track(task.get(), outcome);
        task->start();
        QTRY_COMPARE_WITH_TIMEOUT(m_server.requests.count("/" + relPath), 1, kTimeout);

        list.reset();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.aborted, 1, kTimeout);
        m_server.answerPending(TestServer::Response{ .body = body });
        QTest::qWait(50);
    }

    static QByteArray sha1Hex(const QByteArray& data)
    {
        return QCryptographicHash::hash(data, QCryptographicHash::Sha1).toHex();
    }

    void assetUpdate_keepsLiveIndexWhenObjectsFailOrAbort_data()
    {
        QTest::addColumn<bool>("doAbort");
        QTest::newRow("objects fail") << false;
        QTest::newRow("objects abort") << true;
    }

    void assetUpdate_keepsLiveIndexWhenObjectsFailOrAbort()
    {
        QFETCH(bool, doAbort);
        auto* global = APPLICATION->settings();
        global->set("ResourceURLOverride", m_server.url());
        global->set("NetworkRetryLimit", 0);

        const QByteArray oldIndex =
            json({ { "objects", QJsonObject{ { "a", QJsonObject{ { "hash", "aa11" }, { "size", 3 } } } } } });
        writeFile("assets/indexes/test.json", oldIndex);
        writeFile("assets/objects/aa/aa11", "aaa");

        const QByteArray newObject = "new-object";
        const QString newHash = QString::fromLatin1(sha1Hex(newObject));
        const QByteArray newIndex =
            json({ { "objects", QJsonObject{ { "a", QJsonObject{ { "hash", newHash }, { "size", newObject.size() } } } } } });
        const QString newIndexSha1 = QString::fromLatin1(sha1Hex(newIndex));

        auto metadata = completeMetadata();
        metadata["assetIndex"] = QJsonObject{ { "id", "test" },
                                              { "sha1", newIndexSha1 },
                                              { "size", newIndex.size() },
                                              { "totalSize", newObject.size() },
                                              { "url", m_server.url("assets.json") } };
        auto instance = makeInstance(doAbort ? "asset-stage-abort" : "asset-stage-fail", metadata);
        QVERIFY(instance);

        m_server.set("assets.json", newIndex);
        const QString objPath = newHash.left(2) + "/" + newHash;
        if (doAbort) {
            m_server.set(objPath, TestServer::Response{ .hang = true });
        } else {
            m_server.set(objPath, TestServer::Response{ .status = 500 });
        }

        AssetUpdateTask task(instance.get());
        task.setAskRetry(false);
        Outcome outcome;
        track(&task, outcome);
        task.start();

        if (doAbort) {
            QTRY_VERIFY_WITH_TIMEOUT(m_server.requests.contains("/" + objPath), kTimeout);
            QVERIFY(task.abort());
            QTRY_COMPARE_WITH_TIMEOUT(outcome.aborted, 1, kTimeout);
        } else {
            QTRY_COMPARE_WITH_TIMEOUT(outcome.failed, 1, kTimeout);
        }

        QFile live("assets/indexes/test.json");
        QVERIFY(live.open(QIODevice::ReadOnly));
        QCOMPARE(live.readAll(), oldIndex);
    }

    void assetUpdate_commitsNewIndexWhenObjectsSucceed()
    {
        auto* global = APPLICATION->settings();
        global->set("ResourceURLOverride", m_server.url());
        global->set("NetworkRetryLimit", 0);

        const QByteArray oldIndex =
            json({ { "objects", QJsonObject{ { "a", QJsonObject{ { "hash", "aa11" }, { "size", 3 } } } } } });
        writeFile("assets/indexes/test.json", oldIndex);

        const QByteArray newObject = "new-object-ok";
        const QString newHash = QString::fromLatin1(sha1Hex(newObject));
        const QByteArray newIndex =
            json({ { "objects", QJsonObject{ { "a", QJsonObject{ { "hash", newHash }, { "size", newObject.size() } } } } } });
        const QString newIndexSha1 = QString::fromLatin1(sha1Hex(newIndex));

        auto metadata = completeMetadata();
        metadata["assetIndex"] = QJsonObject{ { "id", "test" },
                                              { "sha1", newIndexSha1 },
                                              { "size", newIndex.size() },
                                              { "totalSize", newObject.size() },
                                              { "url", m_server.url("assets.json") } };
        auto instance = makeInstance("asset-stage-commit", metadata);
        QVERIFY(instance);

        m_server.set("assets.json", newIndex);
        m_server.set(newHash.left(2) + "/" + newHash, newObject);

        AssetUpdateTask task(instance.get());
        task.setAskRetry(false);
        Outcome outcome;
        track(&task, outcome);
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.succeeded, 1, kTimeout);

        QFile live("assets/indexes/test.json");
        QVERIFY(live.open(QIODevice::ReadOnly));
        QCOMPARE(live.readAll(), newIndex);
    }

    void assetUpdate_commitsFirstInstallIndexEvenWhenObjectsFail()
    {
        auto* global = APPLICATION->settings();
        global->set("ResourceURLOverride", m_server.url());
        global->set("NetworkRetryLimit", 0);

        QFile::remove("assets/indexes/test.json");

        const QByteArray newObject = "missing-obj";
        const QString newHash = QString::fromLatin1(sha1Hex(newObject));
        const QByteArray newIndex =
            json({ { "objects", QJsonObject{ { "a", QJsonObject{ { "hash", newHash }, { "size", newObject.size() } } } } } });
        const QString newIndexSha1 = QString::fromLatin1(sha1Hex(newIndex));

        auto metadata = completeMetadata();
        metadata["assetIndex"] = QJsonObject{ { "id", "test" },
                                              { "sha1", newIndexSha1 },
                                              { "size", newIndex.size() },
                                              { "totalSize", newObject.size() },
                                              { "url", m_server.url("assets.json") } };
        auto instance = makeInstance("asset-first-install", metadata);
        QVERIFY(instance);

        m_server.set("assets.json", newIndex);
        m_server.set(newHash.left(2) + "/" + newHash, TestServer::Response{ .status = 500 });

        AssetUpdateTask task(instance.get());
        task.setAskRetry(false);
        Outcome outcome;
        track(&task, outcome);
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.failed, 1, kTimeout);

        QFile live("assets/indexes/test.json");
        QVERIFY(live.open(QIODevice::ReadOnly));
        QCOMPARE(live.readAll(), newIndex);
    }

    void assetUpdate_fallsBackOn500WithoutRetryDialog()
    {
        auto* global = APPLICATION->settings();
        global->set("ResourceURLOverride", m_server.url());
        global->set("NetworkRetryLimit", 0);

        installAssets();
        QFile before("assets/indexes/test.json");
        QVERIFY(before.open(QIODevice::ReadOnly));
        const QByteArray oldIndex = before.readAll();
        before.close();
        auto metadata = completeMetadata();
        metadata["assetIndex"] = QJsonObject{ { "id", "test" },
                                              { "sha1", "0000000000000000000000000000000000000000" },
                                              { "size", 1 },
                                              { "totalSize", 1 },
                                              { "url", m_server.url("assets.json") } };
        auto instance = makeInstance("asset-fallback-500", metadata);
        QVERIFY(instance);

        m_server.set("assets.json", TestServer::Response{ .status = 500 });

        AssetUpdateTask task(instance.get());
        task.setAskRetry(true);
        task.setAllowOfflineIndex(true);
        RetryDecliner decliner;
        Outcome outcome;
        track(&task, outcome);
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.succeeded, 1, kTimeout);
        QCOMPARE(decliner.seen, 0);
        QVERIFY(m_server.requests.contains("/assets.json"));
        QFile after("assets/indexes/test.json");
        QVERIFY(after.open(QIODevice::ReadOnly));
        QCOMPARE(after.readAll(), oldIndex);
    }

    void assetUpdate_skipsDownloadWhenSha1Matches()
    {
        auto* global = APPLICATION->settings();
        global->set("ResourceURLOverride", m_server.url());
        global->set("NetworkRetryLimit", 0);

        installAssets();
        QFile live("assets/indexes/test.json");
        QVERIFY(live.open(QIODevice::ReadOnly));
        const QString matchingSha1 = QString::fromLatin1(sha1Hex(live.readAll()));
        live.close();

        auto metadata = completeMetadata();
        metadata["assetIndex"] = QJsonObject{ { "id", "test" },
                                              { "sha1", matchingSha1 },
                                              { "size", 1 },
                                              { "totalSize", 1 },
                                              { "url", m_server.url("assets.json") } };
        auto instance = makeInstance("asset-sha1-skip", metadata);
        QVERIFY(instance);

        m_server.requests.clear();
        m_server.set("assets.json", TestServer::Response{ .status = 500 });

        AssetUpdateTask task(instance.get());
        task.setAskRetry(false);
        Outcome outcome;
        track(&task, outcome);
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.succeeded, 1, kTimeout);
        QCOMPARE(m_server.requests.count("/assets.json"), 0);
    }

    void assetUpdate_strictOfflineIndexFailsWithoutFallback()
    {
        auto* global = APPLICATION->settings();
        global->set("ResourceURLOverride", m_server.url());
        global->set("NetworkRetryLimit", 0);

        installAssets();
        QFile live("assets/indexes/test.json");
        QVERIFY(live.open(QIODevice::ReadOnly));
        const QByteArray oldIndex = live.readAll();
        live.close();

        auto metadata = completeMetadata();
        metadata["assetIndex"] = QJsonObject{ { "id", "test" },
                                              { "sha1", "0000000000000000000000000000000000000000" },
                                              { "size", 1 },
                                              { "totalSize", 1 },
                                              { "url", m_server.url("assets.json") } };
        auto instance = makeInstance("asset-strict-fail", metadata);
        QVERIFY(instance);

        m_server.set("assets.json", TestServer::Response{ .status = 500 });

        AssetUpdateTask task(instance.get());
        task.setAskRetry(false);
        task.setAllowOfflineIndex(false);
        Outcome outcome;
        track(&task, outcome);
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.failed, 1, kTimeout);

        QFile after("assets/indexes/test.json");
        QVERIFY(after.open(QIODevice::ReadOnly));
        QCOMPARE(after.readAll(), oldIndex);
    }

    void assetUpdate_abortOnStartedDoesNotDownload()
    {
        auto* global = APPLICATION->settings();
        global->set("ResourceURLOverride", m_server.url());
        global->set("NetworkRetryLimit", 0);

        installAssets();
        QFile before("assets/indexes/test.json");
        QVERIFY(before.open(QIODevice::ReadOnly));
        const QByteArray oldIndex = before.readAll();
        before.close();

        auto metadata = completeMetadata();
        metadata["assetIndex"] = QJsonObject{ { "id", "test" },
                                              { "sha1", "0000000000000000000000000000000000000000" },
                                              { "size", 1 },
                                              { "totalSize", 1 },
                                              { "url", m_server.url("assets.json") } };
        auto instance = makeInstance("asset-abort-started", metadata);
        QVERIFY(instance);

        m_server.requests.clear();
        m_server.set("assets.json", QByteArray("{}"));

        AssetUpdateTask task(instance.get());
        task.setAskRetry(false);
        Outcome outcome;
        track(&task, outcome);
        connect(&task, &Task::started, &task, [&task] { task.abort(); });
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.aborted, 1, kTimeout);
        QCOMPARE(outcome.succeeded, 0);
        QCOMPARE(outcome.failed, 0);
        QCOMPARE(m_server.requests.count("/assets.json"), 0);

        QFile after("assets/indexes/test.json");
        QVERIFY(after.open(QIODevice::ReadOnly));
        QCOMPARE(after.readAll(), oldIndex);
    }

    void assetUpdate_abortOnRestartStartedDoesNotDownload()
    {
        auto* global = APPLICATION->settings();
        global->set("ResourceURLOverride", m_server.url());
        global->set("NetworkRetryLimit", 0);

        installAssets();
        QFile before("assets/indexes/test.json");
        QVERIFY(before.open(QIODevice::ReadOnly));
        const QByteArray oldIndex = before.readAll();
        before.close();

        auto metadata = completeMetadata();
        metadata["assetIndex"] = QJsonObject{ { "id", "test" },
                                              { "sha1", "0000000000000000000000000000000000000000" },
                                              { "size", 1 },
                                              { "totalSize", 1 },
                                              { "url", m_server.url("assets.json") } };
        auto instance = makeInstance("asset-abort-restart", metadata);
        QVERIFY(instance);

        m_server.set("assets.json", TestServer::Response{ .status = 500 });

        AssetUpdateTask task(instance.get());
        task.setAskRetry(false);
        task.setAllowOfflineIndex(false);
        Outcome firstOutcome;
        track(&task, firstOutcome);
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(firstOutcome.failed, 1, kTimeout);

        m_server.requests.clear();
        m_server.set("assets.json", QByteArray("{}"));

        Outcome secondOutcome;
        track(&task, secondOutcome);
        connect(&task, &Task::started, &task, [&task] { task.abort(); });
        task.start();
        QTRY_COMPARE_WITH_TIMEOUT(secondOutcome.aborted, 1, kTimeout);
        QCOMPARE(secondOutcome.succeeded, 0);
        QCOMPARE(secondOutcome.failed, 0);
        QCOMPARE(m_server.requests.count("/assets.json"), 0);

        QFile after("assets/indexes/test.json");
        QVERIFY(after.open(QIODevice::ReadOnly));
        QCOMPARE(after.readAll(), oldIndex);
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    // without its resources the Application considers the selected theme invalid, and asks for another one
    Q_INIT_RESOURCE(multimc);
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
