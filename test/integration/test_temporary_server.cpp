#include <atomic>
#include <utility>

#include <QtCore/QCryptographicHash>
#include <QtCore/QList>
#include <QtCore/QPointer>
#include <QtCore/QTemporaryDir>
#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>

#include "app/ConnectionDialog.h"
#include "client/network/ConnectionManager.h"
#include "client/network/LocalServiceClient.h"
#include "client/network/ServerTrustStore.h"
#include "common/config/RuntimeProfile.h"
#include "common/config/SettingsManager.h"
#include "common/platform/DeviceIdentity.h"
#include "common/platform/LoopbackIdentity.h"
#include "common/threading/ThreadManager.h"
#include "server/dataflow/QueueManager.h"
#include "server/service/ServerService.h"
#include "server/session/ServerSession.h"
#include "server/simulator/InputSimulator.h"
#include "server/simulator/KeyboardSimulator.h"
#include "server/simulator/MouseSimulator.h"

// 不查询真实桌面、不访问服务管道、不使用个人配置。TLS、识别码和工作线程均为生产实现。
namespace {
std::atomic_bool unlocked{true};
std::atomic_bool serviceQueried{false};
std::atomic_int mouseMoves{0};
std::atomic_int keyPresses{0};
}

// 测试可执行文件不链接系统输入后端，所有输入仅计数。
InputSimulator::InputSimulator(QObject* parent) : QObject(parent), m_initialized(true) {}
InputSimulator::~InputSimulator() = default;
bool InputSimulator::initialize() { return true; }
bool InputSimulator::simulateMouseMove(int, int) { ++mouseMoves; return true; }
bool InputSimulator::simulateMousePress(int, int, Qt::MouseButton) { return true; }
bool InputSimulator::simulateMouseRelease(int, int, Qt::MouseButton) { return true; }
bool InputSimulator::simulateMouseDoubleClick(int, int, Qt::MouseButton) { return true; }
bool InputSimulator::simulateMouseWheel(int, int, int) { return true; }
bool InputSimulator::simulateKeyPress(int, Qt::KeyboardModifiers) { ++keyPresses; return true; }
bool InputSimulator::simulateKeyRelease(int, Qt::KeyboardModifiers) { return true; }

bool LocalDesktop::temporaryDesktopAvailable() { return unlocked.load(); }

namespace LocalServiceClient {
bool isService(DWORD) { serviceQueried = true; return false; }
QSslCertificate certificate(quint16, const QByteArray&) { serviceQueried = true; return QSslCertificate(); }
bool authorize(quint16, quint16, const QByteArray&, const QByteArray&) { serviceQueried = true; return false; }
}

QString Unattended::identityPath()
{
    static QTemporaryDir location;
    return location.isValid() ? location.filePath("identity.bin") : QString{};
}

class TemporaryServerTest : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        QVERIFY(QGuiApplication::platformName() == "offscreen");
        QCoreApplication::setApplicationVersion("5.0.0");
        QVERIFY(RuntimeProfile::temporary());
        QVERIFY(ConnectionDialog::requiresAccessCode("127.0.0.1"));
    }

    void init() { unlocked = true; mouseMoves = 0; keyPresses = 0; }
    void cleanup() { QVERIFY(!serviceQueried); }

    void stopDuringAccept()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        SettingsManager settings(temp.filePath("server.json"));
        QVERIFY(settings.load());
        settings.setString("fileTransfer.downloadDir", temp.path());
        QVERIFY(settings.initializeAccessCode());
        ThreadManager threads;
        QueueManager queues;
        QVERIFY(queues.initialize());
        ServerService service(&threads, &queues, &settings);
        connect(&service, &ServerService::clientConnected, this, [&] { service.stop(); });
        for (int i = 0; i < 3; ++i) {
            QVERIFY(service.start(0));
            QTRY_VERIFY_WITH_TIMEOUT(service.isRunning(), 10000);
            const auto port = service.port();
            QPointer<Worker> listener = threads.getWorker("TcpListener");
            QVERIFY(listener);
            QTcpSocket client;
            client.connectToHost(QHostAddress::LocalHost, port);
            QTRY_VERIFY_WITH_TIMEOUT(!service.isRunning(), 10000);
            QTRY_VERIFY_WITH_TIMEOUT(client.state() == QAbstractSocket::UnconnectedState, 5000);
            QVERIFY(threads.getThreadNames().isEmpty());
            QVERIFY(listener.isNull());
            QTcpServer probe;
            QVERIFY(probe.listen(QHostAddress::LocalHost, port));
        }
    }

    void conflictAndRetry()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        SettingsManager settings(temp.filePath("server.json"));
        QVERIFY(settings.load());
        settings.setString("fileTransfer.downloadDir", temp.path());
        QVERIFY(settings.initializeAccessCode());
        ThreadManager threads;
        QueueManager queues;
        QVERIFY(queues.initialize());
        ServerService service(&threads, &queues, &settings);
        QTcpServer owner;
        QVERIFY(owner.listen(QHostAddress::LocalHost, 0));
        QSignalSpy failure(&service, &ServerService::errorOccurred);
        QVERIFY(service.start(owner.serverPort()));
        QTRY_VERIFY_WITH_TIMEOUT(!failure.isEmpty(), 10000);
        QVERIFY(owner.isListening());
        QVERIFY(!service.isRunning());
        QVERIFY(threads.getThreadNames().isEmpty());
        QVERIFY(service.start(0));
        QTRY_VERIFY_WITH_TIMEOUT(service.isRunning(), 10000);
        QVERIFY(service.port() && service.port() != owner.serverPort());
        service.stop();
        QVERIFY(threads.getThreadNames().isEmpty());
    }

    void temporarySession()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        SettingsManager settings(temp.filePath("server.json"));
        QVERIFY(settings.load());
        settings.setString("fileTransfer.downloadDir", temp.path());
        QVERIFY(settings.initializeAccessCode());
        const auto code = settings.accessCode();
        QVERIFY(code && code->size() == 12);
        SettingsManager clientSettings(temp.filePath("client.json"));
        QVERIFY(clientSettings.load());
        ThreadManager threads;
        QueueManager queues;
        QVERIFY(queues.initialize());
        ServerService service(&threads, &queues, &settings);
        unlocked = false;
        QVERIFY(service.start(0));
        QVERIFY(!service.isRunning());
        QVERIFY(threads.getThreadNames().isEmpty());
        unlocked = true;
        QTRY_VERIFY_WITH_TIMEOUT(service.isRunning(), 10000);
        const auto port = service.port();
        QVERIFY(port);
        QVERIFY(!settings.getString("Server/protectedTlsKey").isEmpty());
        QVERIFY(settings.getString("Server/tlsKeyPem").isEmpty());
        QSignalSpy sessions(&service, &ServerService::clientAuthenticated);
        const QString host = QStringLiteral("127.0.0.1");
        const ServerTrustStore trust(clientSettings);
        const auto endpoint = ServerTrustStore::endpointFor(host, port);
        {
            ConnectionManager wrong(nullptr, &clientSettings);
            wrong.setAutoReconnect(false);
            wrong.setAccessCode(*code == "testcode2345" ? "testcode2346" : "testcode2345");
            bool rejected = false;
            connect(&wrong, &ConnectionManager::authenticationFailed, this, [&] { rejected = true; });
            wrong.connectToHost(host, port);
            QTRY_VERIFY_WITH_TIMEOUT(rejected, 10000);
            QVERIFY(!wrong.isAuthenticated());
            QVERIFY(sessions.isEmpty());
            QVERIFY(Unattended::serverPin(host, port).isEmpty());
            QVERIFY(!trust.storedCertificate(endpoint));
        }

        ConnectionManager client(nullptr, &clientSettings);
        client.setAutoReconnect(false);
        client.setAccessCode(*code);
        client.setViewOnly(true);
        client.setClipboardEnabled(true);
        bool clipboardActive = false;
        connect(&client, &ConnectionManager::clipboardActiveChanged, this,
                [&](bool active) { clipboardActive = active; });
        client.connectToHost(host, port);
        QTRY_VERIFY_WITH_TIMEOUT(client.isAuthenticated() && sessions.size() == 1, 10000);
        QVERIFY(!client.isSelfConnection() && !client.isUnattended() && !client.consolePreview());
        QVERIFY(!clipboardActive);
        const auto digest = client.peerDigest();
        QCOMPARE(digest.size(), 32);
        const auto certificate = trust.storedCertificate(endpoint);
        QVERIFY(certificate);
        QCOMPARE(certificate->digest(QCryptographicHash::Sha256), digest);
        QVERIFY(Unattended::serverPin(host, port).isEmpty());

        const auto sendInput = [&] {
            MouseEvent mouse{};
            mouse.eventType = MouseEventType::MOVE;
            mouse.x = 3;
            mouse.y = 2;
            client.sendMessage(MessageType::MOUSE_EVENT, mouse);
            KeyboardEvent key{};
            key.eventType = KeyboardEventType::KEY_PRESS;
            key.keyCode = Qt::Key_A;
            key.text = QStringLiteral("a");
            client.sendMessage(MessageType::KEYBOARD_EVENT, key);
            key.keyCode = Qt::Key_F1;
            key.text.clear();
            client.sendMessage(MessageType::KEYBOARD_EVENT, key);
        };
        sendInput();
        // 从合成像素开始，验证编码、发送和接收，不触碰实际显示器。
        bool received = false;
        bool cursorReceived = false;
        connect(&client, &ConnectionManager::messageReceived, this,
                [&](MessageType type, const QByteArray& data) {
            ScreenData screen;
            CursorMessage cursor;
            if (type == MessageType::CURSOR_SHAPE && cursor.decode(data))
                cursorReceived = cursor.posX == 7 && cursor.posY == 9;
            if (type == MessageType::SCREEN_DATA && screen.decode(data))
                received = screen.width == 64 && screen.height == 48 && !screen.imageData.isEmpty();
        });
        QImage image(64, 48, QImage::Format_RGB32);
        image.fill(Qt::green);
        for (const auto& name : threads.getThreadNames()) {
            auto* session = qobject_cast<ServerSession*>(threads.getWorker(name));
            if (session && session->sessionId() == sessions.front().front().toString()) {
                QVERIFY(QMetaObject::invokeMethod(session, [session, image] {
                    session->enqueueFrame(CapturedFrame(image, 1));
                    emit session->cursorUpdateReady(CursorMessage(7, 9, 0, 0, 1, 1, QByteArray(4, 'x')));
                }, Qt::QueuedConnection));
                break;
            }
        }
        QTRY_VERIFY_WITH_TIMEOUT(received && cursorReceived, 5000);
        QCOMPARE(mouseMoves.load(), 0);
        QCOMPARE(keyPresses.load(), 0);
        unlocked = false;
        QTRY_VERIFY_WITH_TIMEOUT(!service.isRunning() && !client.isConnected(), 10000);
        QVERIFY(threads.getThreadNames().isEmpty());
        QTcpServer probe;
        QVERIFY(probe.listen(QHostAddress::LocalHost, port));
        probe.close();

        unlocked = true;
        QTRY_VERIFY_WITH_TIMEOUT(service.isRunning(), 10000);
        QCOMPARE(service.port(), port);
        client.setViewOnly(false);
        client.connectToHost(host, port);
        QTRY_VERIFY_WITH_TIMEOUT(client.isAuthenticated() && sessions.size() == 2, 10000);
        QCOMPARE(client.peerDigest(), digest);
        QVERIFY(clipboardActive);
        sendInput();
        QTRY_COMPARE(mouseMoves.load(), 1);
        QTRY_COMPARE(keyPresses.load(), 2);
        const QString text = QStringLiteral("isolated clipboard");
        client.sendMessage(MessageType::CLIPBOARD_DATA, ClipboardMessage(text));
        QTRY_COMPARE(QGuiApplication::clipboard()->text(), text);

        QTcpSocket pending;
        QSignalSpy accepted(&service, &ServerService::clientConnected);
        pending.connectToHost(QHostAddress::LocalHost, port);
        QTRY_VERIFY(!accepted.isEmpty());
        QList<QPointer<Worker>> workers;
        for (const auto& name : threads.getThreadNames())
            workers.append(QPointer<Worker>(threads.getWorker(name)));
        service.stop();
        QVERIFY(threads.getThreadNames().isEmpty());
        for (const auto& worker : std::as_const(workers)) QVERIFY(worker.isNull());
        QTRY_VERIFY(!client.isConnected() && pending.state() == QAbstractSocket::UnconnectedState);
        QVERIFY(probe.listen(QHostAddress::LocalHost, port));
    }
};

QTEST_MAIN(TemporaryServerTest)
#include "test_temporary_server.moc"
