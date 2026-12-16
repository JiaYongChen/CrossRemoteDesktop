#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QDialog>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QWidget>

#include "client/window/ConnectionLifecycle.h"

/// 信任确认、失败提示和重连期间的窗口生命周期。
class ConnectionLifecycleTest : public QObject {
    Q_OBJECT
private slots:
    void trustDialogDismissedWhenStateLeavesConnecting();
    void rejectWhilePendingClosesWindow();
    void acceptWhilePendingProceedsWithoutClosing();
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
    QVERIFY(!box->button(QMessageBox::Retry));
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

void ConnectionLifecycleTest::trustDialogDismissedWhenStateLeavesConnecting() {
    ConnectionLifecycle lc;
    QWidget window;
    lc.manage(&window);
    lc.setHostName(QStringLiteral("host"));
    window.show();

    lc.onConnecting();   // 进入挂起期（信任验证期间状态保持 Connecting）
    lc.showTrustWarning(QStringLiteral("h:1"), QStringLiteral("fpOld"), QStringLiteral("fpNew"));
    QVERIFY(window.findChild<QDialog*>() != nullptr);

    // 连接转入重连/恢复 → 状态离开挂起态 → 陈旧 MITM 警告必须被关闭，
    // 否则滞留对话框上的过期「取消」点击会关掉已恢复的健康窗口
    lc.onReconnecting();
    QTRY_VERIFY_WITH_TIMEOUT(window.findChild<QDialog*>() == nullptr, 1000);
    QVERIFY(window.isVisible());   // 窗口健康，不得被连带关闭
}

void ConnectionLifecycleTest::rejectWhilePendingClosesWindow() {
    ConnectionLifecycle lc;
    QWidget window;
    lc.manage(&window);
    lc.setHostName(QStringLiteral("host"));
    window.show();

    lc.onConnecting();   // 挂起期
    QSignalSpy decisions(&lc, &ConnectionLifecycle::trustDecision);
    lc.showTrustWarning(QStringLiteral("h:1"), QStringLiteral("fpOld"), QStringLiteral("fpNew"));
    auto* dialog = window.findChild<QDialog*>();
    QVERIFY(dialog != nullptr);

    dialog->reject();   // 用户点击「取消」（决策有效：仍处挂起态）

    QCOMPARE(decisions.count(), 1);
    QCOMPARE(decisions.at(0).at(0).toBool(), false);
    QTRY_VERIFY_WITH_TIMEOUT(window.isHidden(), 1000);   // 拒绝生效 → 关闭窗口
}

void ConnectionLifecycleTest::acceptWhilePendingProceedsWithoutClosing() {
    ConnectionLifecycle lc;
    QWidget window;
    lc.manage(&window);
    lc.setHostName(QStringLiteral("host"));
    window.show();

    lc.onConnecting();   // 挂起期
    QSignalSpy decisions(&lc, &ConnectionLifecycle::trustDecision);
    lc.showTrustWarning(QStringLiteral("h:1"), QStringLiteral("fpOld"), QStringLiteral("fpNew"));
    auto* dialog = window.findChild<QDialog*>();
    QVERIFY(dialog != nullptr);

    dialog->accept();   // 用户点击「信任」（决策有效：仍处挂起态）

    QCOMPARE(decisions.count(), 1);
    QCOMPARE(decisions.at(0).at(0).toBool(), true);
    QTest::qWait(50);
    QVERIFY(window.isVisible());   // 接受 → 继续连接，窗口不得关闭
}

QTEST_MAIN(ConnectionLifecycleTest)
#include "test_connectionlifecycle.moc"
