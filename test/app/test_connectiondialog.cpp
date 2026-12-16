// 测试 ConnectionDialog：地址解析（parseHostPort）+ 参数往返（set/getConnectionParams）+ 重置默认值
//
// parseHostPort / validateConnectionInfo 已提升为 public（可测试性重构）——
// MSVC 修饰名编码访问级别，跨编译单元的 private hack（#define private public）会
// 产生符号不匹配导致 LNK2019，故测试直接经公开接口验证。

#include <QtCore/QString>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QPushButton>

#include "common/config/NetworkConstants.h"
#include "common/data/ConnectionParams.h"
#include "app/ConnectionDialog.h"

class ConnectionDialogTest : public QObject {
    Q_OBJECT

private:
    QApplication* m_app = nullptr;
    ConnectionDialog* m_dlg = nullptr;

private slots:
    void initTestCase()
    {
        // QTEST_MAIN 已创建 QApplication（QTEST_MAIN 而非 QTEST_GUILESS_MAIN）
        if (!QApplication::instance()) {
            int argc = 0;
            char** argv = nullptr;
            m_app = new QApplication(argc, argv);
        }
    }

    void init()
    {
        m_dlg = new ConnectionDialog();
        m_dlg->setDefaultPort(NetworkConstants::DefaultServerPort);
    }

    void cleanup()
    {
        delete m_dlg;
        m_dlg = nullptr;
    }

    void buttons_defaultToChineseWithoutQtTranslation()
    {
        auto* buttons = m_dlg->findChild<QDialogButtonBox*>("buttonBox");
        QVERIFY(buttons != nullptr);
        QCOMPARE(buttons->button(QDialogButtonBox::Ok)->text(), QStringLiteral("连接"));
        QCOMPARE(buttons->button(QDialogButtonBox::Cancel)->text(), QStringLiteral("取消"));
    }

    void parseHostPort_ipOnly_usesDefaultPort()
    {
        QString host;
        int port = 0;
        ConnectionDialog::parseHostPort("192.168.1.100", 5921, host, port);
        QCOMPARE(host, QString("192.168.1.100"));
        QCOMPARE(port, 5921);
    }

    void parseHostPort_ipWithPort_extractsBoth()
    {
        QString host;
        int port = 0;
        ConnectionDialog::parseHostPort("192.168.1.100:1234", 5921, host, port);
        QCOMPARE(host, QString("192.168.1.100"));
        QCOMPARE(port, 1234);
    }

    void parseHostPort_hostnameWithPort()
    {
        QString host;
        int port = 0;
        ConnectionDialog::parseHostPort("office-pc:8080", 5921, host, port);
        QCOMPARE(host, QString("office-pc"));
        QCOMPARE(port, 8080);
    }

    void ipv6LoopbackUsesDefaultPortAndRoundTrips()
    {
        QString host;
        int port = 0;
        ConnectionDialog::parseHostPort("::1", 5921, host, port);
        QCOMPARE(host, QString("::1"));
        QCOMPARE(port, 5921);
        ConnectionParams params;
        params.host = host;
        params.port = 6192;
        m_dlg->setConnectionParams(params);
        QCOMPARE(m_dlg->getHostAddress(), host);
        QCOMPARE(m_dlg->getPort(), params.port);
    }

    void parseHostPort_ipv6Bracket()
    {
        QString host;
        int port = 0;
        ConnectionDialog::parseHostPort("[::1]:5921", 5921, host, port);
        QCOMPARE(host, QString("::1"));
        QCOMPARE(port, 5921);
    }

    void validateConnectionInfo_missingHost_fails()
    {
        QString errorMsg;
        const bool ok = m_dlg->validateConnectionInfo(errorMsg);
        QVERIFY(!ok);
        QVERIFY(!errorMsg.isEmpty());
    }

    void getConnectionParams_assemblesCorrectly()
    {
        ConnectionParams in;
        in.host = "10.0.0.1";
        in.port = 1234;
        in.hostname = "MyPC";
        in.accessCode = "testcode2345";
        in.rememberAccessCode = true;
        in.colorDepth = 16;
        in.fullScreen = true;
        in.imageQuality = 50;
        in.viewOnly = true;
        in.shareClipboard = false;
        in.showCursor = false;
        in.connectionTimeout = 15000;
        in.autoReconnect = true;
        in.reconnectInterval = 10000;

        m_dlg->setConnectionParams(in);
        const ConnectionParams out = m_dlg->getConnectionParams();

        QCOMPARE(out.host, in.host);
        QCOMPARE(out.port, in.port);
        QCOMPARE(out.hostname, in.hostname);
        QCOMPARE(out.accessCode, in.accessCode);
        QCOMPARE(out.rememberAccessCode, in.rememberAccessCode);
        QCOMPARE(out.colorDepth, in.colorDepth);
        QCOMPARE(out.fullScreen, in.fullScreen);
        QCOMPARE(out.imageQuality, in.imageQuality);
        QCOMPARE(out.viewOnly, in.viewOnly);
        QCOMPARE(out.shareClipboard, in.shareClipboard);
        QCOMPARE(out.showCursor, in.showCursor);
        QCOMPARE(out.connectionTimeout, in.connectionTimeout);
        QCOMPARE(out.autoReconnect, in.autoReconnect);
        QCOMPARE(out.reconnectInterval, in.reconnectInterval);
    }

    void onlyConfiguredEndpointReceivesCode()
    {
        auto* host = m_dlg->findChild<QLineEdit*>("hostLineEdit");
        auto* code = m_dlg->findChild<QLineEdit*>("accessCodeLineEdit");
        auto* remember = m_dlg->findChild<QCheckBox*>("rememberAccessCodeCheckBox");
        QVERIFY(host && code && remember);
        connect(m_dlg, &ConnectionDialog::endpointChanged, this, [this](const QString& address, int port) {
            if (address == "desktop" && port == 5921) m_dlg->setAccessCode("savedcode234", true);
        });
        host->setText("desktop");
        QCOMPARE(code->echoMode(), QLineEdit::Password);
        QCOMPARE(code->text(), QStringLiteral("savedcode234"));
        QVERIFY(remember->isChecked());
        host->setText("desktop:5922");
        QVERIFY(code->text().isEmpty());
        QVERIFY(!remember->isChecked());
        QString error;
        QVERIFY(!m_dlg->validateConnectionInfo(error));
        m_dlg->setAccessCode("SavedCode234", true);
        QVERIFY(code->text().isEmpty());
        QVERIFY(!remember->isChecked());
        code->setText("customtest23");
        QVERIFY(m_dlg->validateConnectionInfo(error));
        QCOMPARE(m_dlg->getConnectionParams().accessCode, QStringLiteral("customtest23"));
        host->setText("desktop.example:5921");
        QVERIFY(code->text().isEmpty());
        QVERIFY(!remember->isChecked());
    }

    void requiresValidAccessCodeWithoutTruncation()
    {
        auto* host = m_dlg->findChild<QLineEdit*>("hostLineEdit");
        auto* code = m_dlg->findChild<QLineEdit*>("accessCodeLineEdit");
        QVERIFY(host && code);
        host->setText("desktop");
        QVERIFY(code->placeholderText().contains("12"));
        QString error;
        for (const auto* input : {"testcode234", "testcode23456", "Testcode2345",
                                  "testcode2340", "testcode2341", "testcode234l",
                                  "testcode234!", "testcode2345 ", " testcode2345",
                                  "abcdefghijkm", "234567892345", "   "}) {
            code->clear();
            code->insert(QString::fromLatin1(input));
            QCOMPARE(code->text(), QString::fromLatin1(input));
            QVERIFY(!m_dlg->validateConnectionInfo(error));
            QVERIFY(error.contains("12"));
        }
        code->setText("testcode2345");
        QVERIFY(m_dlg->validateConnectionInfo(error));
    }

    void onlyWindowsSelfHostsSkipCode()
    {
        auto* host = m_dlg->findChild<QLineEdit*>("hostLineEdit");
        auto* code = m_dlg->findChild<QLineEdit*>("accessCodeLineEdit");
        auto* remember = m_dlg->findChild<QCheckBox*>("rememberAccessCodeCheckBox");
        QVERIFY(host && code && remember);
        QString error;
        for (const auto& endpoint : {"127.0.0.1:5921", "localhost", "LOCALHOST", "::1", "[::1]:6201"}) {
            host->setText(endpoint);
#ifdef Q_OS_WIN
            QVERIFY(!code->isEnabled() && !remember->isEnabled());
            m_dlg->setAccessCode("testcode2345", true);
            QVERIFY(m_dlg->getConnectionParams().accessCode.isEmpty());
            QVERIFY(!m_dlg->getConnectionParams().rememberAccessCode);
            QVERIFY(m_dlg->validateConnectionInfo(error));
#else
            QVERIFY(code->isEnabled() && remember->isEnabled());
            QVERIFY(!m_dlg->validateConnectionInfo(error));
#endif
        }
        for (const auto& endpoint : {"127.0.0.2", "localhost.example", "10.0.0.1", "100.64.0.1", "[2001:db8::1]:5921"}) {
            host->setText(endpoint);
            QVERIFY(code->isEnabled() && remember->isEnabled());
            QVERIFY(!m_dlg->validateConnectionInfo(error));
            code->setText("testcode2345");
            QVERIFY(m_dlg->validateConnectionInfo(error));
        }
    }

    void invalidPortOrIpv6DoesNotFallBack()
    {
        auto* host = m_dlg->findChild<QLineEdit*>("hostLineEdit");
        QVERIFY(host);
        QString error;
        for (const auto& endpoint : {"host:0", "host:65536", "host:", "host:abc", "[::1]other", "[::1", ":5921"}) {
            host->setText(endpoint);
            m_dlg->setAccessCode("testcode2345", false);
            QVERIFY(!m_dlg->validateConnectionInfo(error));
        }
    }

    void resetToDefaults_clearsAll()
    {
        ConnectionParams custom;
        custom.host = "evil.com";
        custom.accessCode = "testcode2345";
        custom.rememberAccessCode = true;
        m_dlg->setConnectionParams(custom);

        m_dlg->resetToDefaults();

        const ConnectionParams reset = m_dlg->getConnectionParams();
        QCOMPARE(reset.host, QString());
        QVERIFY(reset.accessCode.isEmpty());
        QVERIFY(!reset.rememberAccessCode);
        QCOMPARE(reset.colorDepth, 32);
        QCOMPARE(reset.imageQuality, 85);
        QCOMPARE(reset.fullScreen, false);
    }
};

QTEST_MAIN(ConnectionDialogTest)
#include "test_connectiondialog.moc"
