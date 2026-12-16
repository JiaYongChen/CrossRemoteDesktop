#include <QtWidgets/QCheckBox>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QPushButton>
#include <QtCore/QCoreApplication>
#include <QtCore/QPointer>
#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QWidget>
#include <QtGui/QPainter>
#include <QtGui/QPixmap>
#include <QtGui/QFontMetrics>
#include "client/window/ClientRemoteWindow.h"
#include "client/window/ConnectionLifecycle.h"
#include "client/session/ProtocolSession.h"
#include "client/session/DecodePipeline.h"
#include "client/session/RemoteDesktopSession.h"
#include "client/network/ConnectionManager.h"
#include "common/config/SettingsManager.h"
#include "common/error/RdError.h"

namespace {
ClientRemoteWindow* sessionWindow() {
    for (auto* widget : QApplication::topLevelWidgets()) {
        auto* window = qobject_cast<ClientRemoteWindow*>(widget);
        if (window && !window->isClosing()) return window;
    }
    return nullptr;
}
} // namespace

/**
 * @brief ClientRemoteWindow 组件的单元测试
 *
 * 主要验证：
 * 1. 窗口标题根据连接状态动态更新
 * 2. 默认窗口大小设置正确
 */
class TestClientRemoteWindow : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();

    void testDefaultWindowSize();
    void testWindowTitleUpdate();
    void testConnectionErrorReportedOnce();
    void testDedicatedDialog_data();
    void testDedicatedDialog();
    void testLoginNoticeDoesNotCoverDesktop();
    void testLoginNoticeExpiresOnce();
    void testRestrictedDesktopState() {
        m_window->restrictToViewing();
        m_window->setInputEnabled(true);
        QVERIFY(!m_window->isInputEnabled());
        const auto text = QStringLiteral("Waiting for Windows");
        m_window->setDesktopStatus(text);
        auto* status = m_window->findChild<QLabel*>(QStringLiteral("desktopStatus"));
        QVERIFY(status && !status->isHidden());
        QCOMPARE(status->text(), text);
        QCOMPARE(status->geometry(), m_window->rect());
        m_window->setDesktopStatus(QString());
        QVERIFY(status->isHidden());
        QVERIFY(status->text().isEmpty());
        QVERIFY(!m_window->isInputEnabled());
    }

private:
    QApplication *m_app = nullptr;
    ClientRemoteWindow *m_window = nullptr;
    QWidget *m_parentWidget = nullptr;
    ConnectionManager *m_connectionManager = nullptr;
    DecodePipeline *m_decodePipeline = nullptr;
    ProtocolSession *m_protocolSession = nullptr;
};

void TestClientRemoteWindow::initTestCase()
{
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0.0"));
    // 创建 QApplication 实例（如果尚未存在）
    if (!QApplication::instance()) {
        int argc = 0;
        char **argv = nullptr;
        m_app = new QApplication(argc, argv);
    }
}

void TestClientRemoteWindow::cleanupTestCase()
{
    if (m_app) {
        delete m_app;
        m_app = nullptr;
    }
}

void TestClientRemoteWindow::init()
{
    // 为每个测试创建干净的 ClientRemoteWindow 实例
    m_parentWidget = new QWidget();

    // 创建 ProtocolSession 依赖组件
    QString testConnectionId = "test-connection-id";
    m_connectionManager = new ConnectionManager(m_parentWidget);
    m_decodePipeline = new DecodePipeline(testConnectionId, m_parentWidget);
    m_protocolSession = new ProtocolSession(m_connectionManager, m_decodePipeline, m_parentWidget);

    // 创建 ClientRemoteWindow，传入 ProtocolSession
    m_window = new ClientRemoteWindow(m_protocolSession, m_parentWidget);

    // 设置一个合理的窗口大小以便测试绘制功能
    m_window->resize(800, 600);
    m_parentWidget->resize(800, 600);
}

void TestClientRemoteWindow::cleanup()
{
    if (m_window) {
        delete m_window;
        m_window = nullptr;
    }
    // ProtocolSession 作为父对象会自动级联删除 ConnectionManager 和 DecodePipeline
    // 但为确保顺序，先显式删除 ProtocolSession（Qt 父子关系会自动清理子对象）
    if (m_protocolSession) {
        delete m_protocolSession;
        m_protocolSession = nullptr;
        m_connectionManager = nullptr;
        m_decodePipeline = nullptr;
    }
    if (m_parentWidget) {
        delete m_parentWidget;
        m_parentWidget = nullptr;
    }
}

void TestClientRemoteWindow::testLoginNoticeDoesNotCoverDesktop()
{
    m_window->setViewOnly(true);
    const auto noticeText = QStringLiteral("Login cancelled");
    const auto fault = QStringLiteral("Display unavailable");
    m_window->setDesktopStatus({});
    m_window->setLoginNotice(noticeText);
    auto* notice = m_window->findChild<QLabel*>(QStringLiteral("loginNotice"));
    QVERIFY(notice && !notice->isHidden());
    QCOMPARE(notice->text(), noticeText);
    QVERIFY(notice->testAttribute(Qt::WA_TransparentForMouseEvents));
    QVERIFY(notice->geometry().isValid());
    QVERIFY(m_window->rect().contains(notice->geometry()));
    QVERIFY(notice->y() > m_window->height() / 2);

    m_window->setDesktopStatus(fault);
    m_window->setDesktopStatus(fault);
    auto* status = m_window->findChild<QLabel*>(QStringLiteral("desktopStatus"));
    QVERIFY(status && !status->isHidden());
    QCOMPARE(m_window->findChildren<QLabel*>(QStringLiteral("desktopStatus")).size(), 1);
    QCOMPARE(status->geometry(), m_window->rect());
    QVERIFY(notice->isHidden());
    m_window->setLoginNotice(noticeText);
    QVERIFY(notice->isHidden());
    QCOMPARE(status->text(), fault);

    m_window->setDesktopStatus({});
    m_window->setLoginNotice(noticeText);
    QVERIFY(status->isHidden());
    QVERIFY(!notice->isHidden());
    m_window->setLoginNotice({});
    QVERIFY(notice->isHidden());
}

void TestClientRemoteWindow::testLoginNoticeExpiresOnce()
{
    const auto text = QStringLiteral("Login cancelled");
    m_window->setLoginNotice(text);
    auto* notice = m_window->findChild<QLabel*>(QStringLiteral("loginNotice"));
    QVERIFY(notice && !notice->isHidden());
    m_window->setLoginNotice(text);
    QTRY_VERIFY_WITH_TIMEOUT(notice->isHidden(), 3500);
    m_window->setDesktopStatus({});
    m_window->setLoginNotice(text);
    QVERIFY(notice->isHidden());
    QCOMPARE(m_window->findChildren<QLabel*>(QStringLiteral("loginNotice")).size(), 1);
    m_window->setLoginNotice({});
    m_window->setLoginNotice(text);
    QVERIFY(!notice->isHidden());
}

void TestClientRemoteWindow::testDefaultWindowSize()
{
    // 测试默认窗口大小是否为 1600x900 (16:9 宽高比)
    // 注意：由于在 init() 中我们手动设置了窗口大小为 800x600，
    // 我们需要创建一个新的窗口实例来测试默认大小
    
    QWidget *testParent = new QWidget();
    QString testConnectionId = "test-window-size-connection-id";
    auto* connMgr = new ConnectionManager(testParent);
    auto* pipeline = new DecodePipeline(testConnectionId, testParent);
    auto* proto = new ProtocolSession(connMgr, pipeline, testParent);
    ClientRemoteWindow *testWindow = new ClientRemoteWindow(proto, testParent);

    // 验证默认窗口大小 (1600x900, 符合现代显示器的 16:9 比例)
    QSize expectedSize(1600, 900);
    QSize actualSize = testWindow->size();

    QCOMPARE(actualSize.width(), expectedSize.width());
    QCOMPARE(actualSize.height(), expectedSize.height());

    // 验证最小窗口大小 (400x225, 保持 16:9 比例)
    QSize expectedMinSize(400, 225);
    QSize actualMinSize = testWindow->minimumSize();

    QCOMPARE(actualMinSize.width(), expectedMinSize.width());
    QCOMPARE(actualMinSize.height(), expectedMinSize.height());

    // 清理测试对象（Proto 作为父对象会自动级联删除 connMgr 和 pipeline）
    delete testWindow;
    delete proto;
    delete testParent;
}

void TestClientRemoteWindow::testWindowTitleUpdate()
{
    // 测试窗口标题根据连接状态自动更新
    QVERIFY(m_window != nullptr);
    
    // 设置一个主机名用于测试
    QString testHost = "192.168.1.100";
    m_window->updateWindowTitle(testHost);
    
    // 验证窗口标题包含主机名
    QVERIFY(m_window->windowTitle().contains(testHost));
    
    // 测试不同连接状态下的窗口标题
    // 注意：updateWindowTitle() 将主机名注入 ConnectionLifecycle，
    // 状态经其事件槽（onConnecting/onConnected/...）驱动标题更新

    // Connecting 状态
    m_window->connectionLifecycle()->onConnecting();
    QString title = m_window->windowTitle();
    // 标题应该包含主机名和状态信息
    QVERIFY(!title.isEmpty());

    // Connected 状态
    m_window->connectionLifecycle()->onConnected();
    title = m_window->windowTitle();
    QVERIFY(!title.isEmpty());

    // Error 状态（ConnectionLifecycle 不管理认证状态，认证成功不驱动标题）
    m_window->connectionLifecycle()->onErrorOccurred(
        RdError(ErrorCode::NetworkConnectionFailed, QStringLiteral("test"), QStringLiteral("test")));
    title = m_window->windowTitle();
    QVERIFY(!title.isEmpty());
}

// 使用真实会话的信号连接，不建立网络连接，也不接触用户配置和凭据。
void TestClientRemoteWindow::testConnectionErrorReportedOnce()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    SettingsManager settings(dir.filePath("client.json"));
    ConnectionParams params;
    params.host = QStringLiteral("127.0.0.1");
    params.port = 15921;
    RemoteDesktopSession session(params, QStringLiteral("tls-test"), settings);
    auto* manager = session.findChild<ConnectionManager*>();
    QPointer<ClientRemoteWindow> window = sessionWindow();
    QVERIFY(manager && window);
    QSignalSpy errors(&session, &RemoteDesktopSession::errorOccurred);
    QSignalSpy finished(&session, &RemoteDesktopSession::finished);
    const RdError error(ErrorCode::NetworkTlsError, QStringLiteral("证书不匹配"), QStringLiteral("TcpClient"));
    emit manager->connecting();
    emit manager->errorOccurred(error);
    emit manager->disconnected();
    QCOMPARE(errors.count(), 1);
    QCOMPARE(errors.first().first().value<RdError>().message, error.message);
    QTRY_VERIFY(!window || window->findChild<QMessageBox*>());
    QVERIFY(window);
    QCOMPARE(window->findChildren<QMessageBox*>().size(), 1);
    auto* box = window->findChild<QMessageBox*>();
    QVERIFY(box->text().contains(QStringLiteral("127.0.0.1:15921")));
    QVERIFY(box->informativeText().contains(error.message));
    box->accept();
    QCOMPARE(finished.count(), 1);
    emit manager->errorOccurred(error);
    QCOMPARE(errors.count(), 1);
}

void TestClientRemoteWindow::testDedicatedDialog_data()
{
    QTest::addColumn<QString>("expectedTitle");
    QTest::newRow("invalid credentials") << QStringLiteral("认证失败");
    QTest::newRow("access denied") << QStringLiteral("登录已锁定");
    QTest::newRow("version mismatch") << QStringLiteral("版本不兼容");
}

void TestClientRemoteWindow::testDedicatedDialog()
{
    QFETCH(QString, expectedTitle);
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    SettingsManager settings(dir.filePath("client.json"));
    ConnectionParams params;
    params.host = QStringLiteral("127.0.0.1");
    RemoteDesktopSession session(params, QStringLiteral("dialog-test"), settings);
    auto* manager = session.findChild<ConnectionManager*>();
    QPointer<ClientRemoteWindow> window = sessionWindow();
    QVERIFY(manager && window);
    QSignalSpy finished(&session, &RemoteDesktopSession::finished);
    emit manager->connecting();
    emit manager->connected();
    if (expectedTitle == QStringLiteral("版本不兼容")) {
        emit manager->versionMismatched(QStringLiteral("2.0.0"), QStringLiteral("1.0.0"));
    } else {
        const auto result = expectedTitle == QStringLiteral("登录已锁定")
            ? AuthResult::ACCESS_DENIED : AuthResult::INVALID_CREDENTIALS;
        emit manager->authenticationFailed(result, QStringLiteral("认证未通过"));
    }
    emit manager->disconnected();
    QTest::qWait(200); // 超过通用断连弹窗的延时，专用对话框仍应保持唯一。
    QCOMPARE(finished.count(), 0);
    QVERIFY(window);
    const auto dialogs = window->findChildren<QDialog*>();
    QCOMPARE(dialogs.size(), 1);
    QCOMPARE(dialogs.front()->windowTitle(), expectedTitle);
    if (expectedTitle == QStringLiteral("认证失败")) {
        auto* dialog = dialogs.front();
        QCOMPARE(dialog->findChildren<QLineEdit*>().size(), 1);
        auto* code = dialog->findChild<QLineEdit*>("accessCodeEdit");
        QVERIFY(code);
        QCOMPARE(code->echoMode(), QLineEdit::Password);
        QVERIFY(code->text().isEmpty());
        QVERIFY(dialog->findChild<QCheckBox*>());
        auto* retry = dialog->findChild<QPushButton*>();
        QVERIFY(retry);
        QCOMPARE(retry->text(), QStringLiteral("重试"));
        QVERIFY(!retry->isEnabled());
        QVERIFY(code->placeholderText().contains("12"));
        for (const auto* input : {"  ", "testcode234", "testcode23456", "Testcode2345",
                                  "testcode2340", "testcode2341", "testcode234l"}) {
            code->setText(QString::fromLatin1(input));
            QCOMPARE(code->text(), QString::fromLatin1(input));
            QVERIFY(!retry->isEnabled());
        }
        code->setText("testcode2345");
        QVERIFY(retry->isEnabled());
        code->insert(QStringLiteral("6"));
        QVERIFY(!retry->isEnabled());
    }
    dialogs.front()->reject();
    QCOMPARE(finished.count(), 1);
}

QTEST_MAIN(TestClientRemoteWindow)
#include "test_clientremotewindow.moc"
