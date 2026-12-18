#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QWidget>

#include "client/window/ConnectionLifecycle.h"

/// 连接失败、取消和重连期间的窗口生命周期。
class ConnectionLifecycleTest : public QObject {
    Q_OBJECT
private slots:
    void initialTlsFailureShownOnce();
    void reconnectDefersDialogAndManualRetryKeepsWindow();
    void recoveryDismissesStaleDialog();
    void userCancellationAndAuthDialogsSuppressErrors();
};

void ConnectionLifecycleTest::initialTlsFailureShownOnce() {
    ConnectionLifecycle lc;
    QWidget window;
    lc.manage(&window);
    lc.setEndpoint(QStringLiteral("user:secret@127.0.0.1"), 5921);
    window.show();
    lc.onConnecting();
    const RdError error(ErrorCode::NetworkTlsError, QStringLiteral("证书不匹配"), QStringLiteral("TcpClient"));
    lc.onErrorOccurred(error);
    lc.onErrorOccurred({ErrorCode::NetworkConnectionFailed, QStringLiteral("连接已关闭")});
    lc.onDisconnected();
    QTRY_VERIFY_WITH_TIMEOUT(window.findChild<QMessageBox*>(), 1000);
    auto* box = window.findChild<QMessageBox*>();
    QCOMPARE(box->windowTitle(), QStringLiteral("远程连接失败"));
    QCOMPARE(box->textFormat(), Qt::PlainText);
    QVERIFY(box->text().contains(QStringLiteral("127.0.0.1:5921")));
    QVERIFY(!box->text().contains(QStringLiteral("secret")));
    QVERIFY(box->informativeText().contains(error.message));
    QVERIFY(box->detailedText().contains(error.logLabel()));
    QVERIFY(!box->detailedText().contains(QStringLiteral("secret")));
    // TLS 失败只能关闭提示，不能在此绕过校验或重试连接。
    QCOMPARE(box->standardButtons(), QMessageBox::StandardButtons(QMessageBox::Ok));
    lc.onErrorOccurred(error);
    lc.onDisconnected();
    QTest::qWait(150);
    QCOMPARE(window.findChildren<QMessageBox*>().size(), 1);
    QVERIFY(window.isVisible());
    QVERIFY(box->button(QMessageBox::Ok));
    box->button(QMessageBox::Ok)->click();
    QTRY_VERIFY_WITH_TIMEOUT(window.isHidden(), 1000);
}

void ConnectionLifecycleTest::reconnectDefersDialogAndManualRetryKeepsWindow() {
    ConnectionLifecycle lc;
    QWidget window;
    lc.manage(&window);
    lc.setEndpoint(QStringLiteral("::1"), 5921);
    QSignalSpy retries(&lc, &ConnectionLifecycle::retryRequested);
    connect(&lc, &ConnectionLifecycle::retryRequested, &lc, &ConnectionLifecycle::onConnecting);
    window.show();
    lc.onConnecting();
    lc.onConnected();
    lc.onAuthenticated();
    lc.onErrorOccurred({ErrorCode::NetworkHeartbeatTimeout, QStringLiteral("心跳超时")});
    lc.onReconnecting();
    QTest::qWait(150);
    QVERIFY(!window.findChild<QMessageBox*>());
    lc.onErrorOccurred({ErrorCode::NetworkConnectionFailed, QStringLiteral("连接被拒绝")});
    lc.onDisconnected();
    QTRY_VERIFY_WITH_TIMEOUT(window.findChild<QMessageBox*>(), 1000);
    auto* box = window.findChild<QMessageBox*>();
    QCOMPARE(box->windowTitle(), QStringLiteral("连接已断开"));
    QVERIFY(box->text().contains(QStringLiteral("[::1]:5921")));
    QVERIFY(box->informativeText().contains(QStringLiteral("连接被拒绝")));
    QVERIFY(!box->informativeText().contains(QStringLiteral("心跳超时")));
    QVERIFY(box->button(QMessageBox::Retry));
    box->button(QMessageBox::Retry)->click();
    QCOMPARE(retries.count(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(!window.findChild<QMessageBox*>(), 1000);
    QVERIFY(window.isVisible());
}

void ConnectionLifecycleTest::recoveryDismissesStaleDialog() {
    ConnectionLifecycle lc;
    QWidget window;
    lc.manage(&window);
    lc.setEndpoint(QStringLiteral("localhost"), 5921);
    window.show();
    lc.onConnecting();
    lc.onConnected();  // 仅完成 TLS，尚未通过认证。
    lc.onDisconnected();
    QTRY_VERIFY_WITH_TIMEOUT(window.findChild<QMessageBox*>(), 1000);
    QCOMPARE(window.findChild<QMessageBox*>()->windowTitle(), QStringLiteral("远程连接失败"));
    lc.onReconnecting();
    lc.onConnected();
    lc.onAuthenticated();
    QTRY_VERIFY_WITH_TIMEOUT(!window.findChild<QMessageBox*>(), 1000);
    QVERIFY(window.isVisible());
}

void ConnectionLifecycleTest::userCancellationAndAuthDialogsSuppressErrors() {
    ConnectionLifecycle lc;
    QWidget window;
    lc.manage(&window);
    window.show();
    lc.onConnecting();
    lc.onConnected();
    lc.setAuthRetryPending(true);
    lc.onDisconnected();
    QTest::qWait(150);
    QVERIFY(!window.findChild<QMessageBox*>());
    QVERIFY(window.isVisible());
    lc.setAuthRetryPending(false);
    lc.onConnecting();
    lc.onErrorOccurred({ErrorCode::NetworkConnectionFailed, QStringLiteral("连接超时")});
    lc.onUserDisconnect();
    lc.onDisconnected();
    QTest::qWait(150);
    QVERIFY(!window.findChild<QMessageBox*>());
}

QTEST_MAIN(ConnectionLifecycleTest)
#include "test_connectionlifecycle.moc"
