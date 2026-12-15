#include <QtCore/QCoreApplication>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QLabel>
#include <QtWidgets/QWidget>
#include <QtGui/QPainter>
#include <QtGui/QPixmap>
#include <QtGui/QFontMetrics>
#include "client/window/ClientRemoteWindow.h"
#include "client/window/ConnectionLifecycle.h"
#include "client/session/ProtocolSession.h"
#include "client/session/DecodePipeline.h"
#include "client/network/ConnectionManager.h"
#include "common/error/RdError.h"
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
    void testRestrictedDesktopState() {
        m_window->restrictToViewing();
        m_window->setInputEnabled(true);
        QVERIFY(!m_window->isInputEnabled());
        const auto text = QStringLiteral("Waiting for Windows");
        m_window->setDesktopStatus(text);
        QLabel* status = nullptr;
        for (auto* label : m_window->findChildren<QLabel*>()) {
            if (label->text() == text) status = label;
        }
        QVERIFY(status && !status->isHidden());
        QCOMPARE(status->geometry(), m_window->rect());
        m_window->setDesktopStatus(QString());
        QVERIFY(status->isHidden());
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

QTEST_MAIN(TestClientRemoteWindow)
#include "test_clientremotewindow.moc"
