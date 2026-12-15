#include "UpdateChecker.h"
#include <gtest/gtest.h>
#include <QApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <memory>

namespace rt {

struct UpdateCheckerTestAccess
{
    static void feed(UpdateChecker& checker, const QString& path)
    {
        checker.m_githubUser = "owner";
        checker.m_repoName = "Roundtable-NLE";
        auto* reply = checker.m_nam->get(QNetworkRequest(QUrl::fromLocalFile(path)));
        QObject::connect(reply, &QNetworkReply::finished, &checker, [&checker, reply] {
            checker.onVersionFetched(reply);
        });
    }

    static QString url(UpdateChecker& checker) { return checker.m_downloadUrl; }

    static void useFixture(UpdateChecker& checker, const QString& path,
                           std::function<bool(const QString&, const QStringList&)> launch)
    {
        checker.m_downloadUrl = QUrl::fromLocalFile(path).toString();
        checker.m_launch = std::move(launch);
    }

    static bool busy(UpdateChecker& checker) { return checker.m_progress != nullptr; }
};

} // namespace rt

namespace {
using namespace rt;

class UpdateCheckerTest : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        static int argc = 1;
        static char name[] = "test_update_checker";
        static char* argv[] = {name, nullptr};
        if (!QApplication::instance()) {
            qputenv("QT_QPA_PLATFORM", "offscreen");
            app = std::make_unique<QApplication>(argc, argv);
        }
        QApplication::setApplicationVersion("1.0");
    }
    static void TearDownTestSuite() { app.reset(); }

    inline static std::unique_ptr<QApplication> app;
    QTemporaryDir dir;
    UpdateChecker checker;
    const QByteArray body = QByteArray(1024 * 1024 + 123, 'x');
    const QString installer = "Roundtable-NLE-v1.1-Setup.exe";
    const QString expectedUrl = "https://github.com/owner/Roundtable-NLE/releases/download/v1.1/" + installer;

    QJsonObject asset() const
    {
        return {{"name", installer}, {"browser_download_url", expectedUrl}, {"size", body.size()},
                {"digest", "sha256:" + QString::fromLatin1(QCryptographicHash::hash(
                    body, QCryptographicHash::Sha256).toHex())}};
    }

    void feed(const QJsonArray& assets, bool expected, bool prerelease = false)
    {
        QFile file(dir.filePath("release.json"));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        const auto data = QJsonDocument(QJsonObject{{"tag_name", "v1.1"}, {"assets", assets},
                                                     {"prerelease", prerelease}}).toJson();
        ASSERT_EQ(file.write(data), data.size());
        file.close();
        bool done = false;
        auto connection = QObject::connect(&checker, &UpdateChecker::checkComplete,
            [&](bool available, const QString&) {
                EXPECT_EQ(available, expected);
                done = true;
            });
        UpdateCheckerTestAccess::feed(checker, file.fileName());
        const bool finished = QTest::qWaitFor([&] { return done; });
        QObject::disconnect(connection);
        ASSERT_TRUE(finished);
        EXPECT_EQ(UpdateCheckerTestAccess::url(checker), expected ? expectedUrl : QString{});
    }

    void download(const QByteArray& data, bool close, bool launch, bool accepted, bool warning)
    {
        QFile file(dir.filePath(QString::fromUtf8("fixture 音.bin")));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write(data), data.size());
        file.close();
        QString attempted;
        bool requested = false, warned = false;
        UpdateCheckerTestAccess::useFixture(checker, file.fileName(),
            [&](const QString& path, const QStringList& args) {
                attempted = path;
                EXPECT_EQ(args, (QStringList{"/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART"}));
                EXPECT_TRUE(path.endsWith(".exe"));
                QFile actual(path);
                EXPECT_TRUE(actual.open(QIODevice::ReadOnly));
                EXPECT_EQ(actual.readAll(), body);
                return accepted;
            });
        QTimer dismiss;
        QObject::connect(&dismiss, &QTimer::timeout, [&] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                warned = true;
                box->accept();
            }
        });
        dismiss.start(5);
        checker.doUpdate([&] {
            requested = true;
            if (launch) EXPECT_EQ(checker.launchPendingInstaller(), accepted);
        });
        ASSERT_TRUE(QTest::qWaitFor([&] { return !UpdateCheckerTestAccess::busy(checker); }));
        EXPECT_EQ(requested, close);
        EXPECT_EQ(!attempted.isEmpty(), launch);
        EXPECT_EQ(warned, warning);
        EXPECT_TRUE(checker.launchPendingInstaller()); // no deferred launch after veto
        if (accepted && !attempted.isEmpty()) {
            EXPECT_TRUE(QFile::remove(attempted));
            EXPECT_TRUE(QDir().rmdir(QFileInfo(attempted).absolutePath()));
        } else if (!attempted.isEmpty()) {
            EXPECT_TRUE(QTest::qWaitFor([&] { return !QFileInfo::exists(attempted); }));
        }
    }
};

TEST_F(UpdateCheckerTest, RequiresOneMatchingStableInstallerAndClearsStaleResults)
{
    auto unrelated = asset();
    unrelated["name"] = "Other.exe";
    feed({unrelated, asset()}, true);
    auto canonical = asset();
    canonical["browser_download_url"] = QString(expectedUrl).replace("/owner/", "/Owner/");
    feed({canonical}, true);
    feed({unrelated}, false);
    auto wrong = asset();
    wrong["browser_download_url"] = expectedUrl + ".other";
    feed({wrong}, false);
    feed({asset(), asset()}, false);
    feed({asset()}, false, true);
}

TEST_F(UpdateCheckerTest, StreamsAndHonorsCloseAndLaunchVetoes)
{
    feed({asset()}, true);
    download(body, true, false, false, false);
    download(body, true, true, false, true);
    download(body, true, true, true, false);
}

TEST_F(UpdateCheckerTest, TruncatedOversizedAndCorruptTransfersNeverRequestClose)
{
    feed({asset()}, true);
    download(body.left(100), false, false, false, true);
    download(body + 'x', false, false, false, true);
    auto corrupt = body;
    corrupt[0] = 'y';
    download(corrupt, false, false, false, true);
}

} // namespace
