#include <QtCore/QBuffer>
#include <QtCore/QMimeData>
#include <QtCore/QTemporaryDir>
#include <QtGui/QGuiApplication>
#include <QtTest/QTest>

#include "unattended/windows/AgentClipboard.h"

using namespace Unattended;

class AgentClipboardTest : public QObject {
    Q_OBJECT
    struct Packet {
        quint64 id;
        MessageType type;
        QByteArray payload;
    };
    QList<Packet> packets;
    AgentClipboard bridge{[this](quint64 id, const QByteArray& packet) {
        MessageHeader header;
        QByteArray payload;
        QCOMPARE(Protocol::parseMessage(packet, header, payload), packet.size());
        QVERIFY(AgentPacket::fromAgent(header.type, payload));
        packets.append({id, header.type, payload});
    }};

    void subscribe(quint64 id, bool on = true) {
        bridge.receive(id, MessageType::CLIPBOARD_SUBSCRIBE, QByteArray(1, static_cast<char>(on)));
    }
    static void copy(const QString& path) {
        auto* mime = new QMimeData;
        mime->setUrls({QUrl::fromLocalFile(path)});
        QGuiApplication::clipboard()->setMimeData(mime);
        QCoreApplication::processEvents();
    }

private slots:
    void initTestCase() {
        QCOMPARE(QGuiApplication::platformName(), QStringLiteral("offscreen"));
    }
    void cleanup() {
        subscribe(1, false);
        subscribe(2, false);
        packets.clear();
        QGuiApplication::clipboard()->clear();
    }
    void explicitSubscription() {
        auto* clipboard = QGuiApplication::clipboard();
        clipboard->setText("private");
        bridge.receive(1, MessageType::CLIPBOARD_DATA, ClipboardMessage(QStringLiteral("blocked")).encode());
        QCOMPARE(clipboard->text(), QStringLiteral("private"));
        subscribe(1);
        QVERIFY(packets.isEmpty());
        clipboard->setText("local");
        QCOMPARE(packets.size(), 1);
        QCOMPARE(packets.first().id, 1u);
        ClipboardMessage data;
        QVERIFY(data.decode(packets.first().payload));
        QCOMPARE(data.text(), QStringLiteral("local"));
        bridge.receive(1, MessageType::CLIPBOARD_DATA, ClipboardMessage(QStringLiteral("remote")).encode());
        QCOMPARE(clipboard->text(), QStringLiteral("remote"));
        QImage image(3, 3, QImage::Format_ARGB32);
        image.fill(Qt::red);
        QBuffer png;
        QVERIFY(png.open(QIODevice::WriteOnly));
        QVERIFY(image.save(&png, "PNG"));
        bridge.receive(1, MessageType::CLIPBOARD_DATA, ClipboardMessage(png.data(), 3, 3).encode());
        QCOMPARE(clipboard->image().pixelColor(0, 0), QColor(Qt::red));
        QCOMPARE(packets.size(), 1);
        image.fill(Qt::blue);
        clipboard->setImage(image);
        QCOMPARE(packets.size(), 2);
        QVERIFY(data.decode(packets.last().payload) && data.isImage());
        subscribe(1, false);
        clipboard->setText("hidden");
        QCOMPARE(packets.size(), 2);
    }
    void fileOfferIsLocalAndBoundToSubscriber() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile file(dir.filePath("example.dat"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("test"), 4);
        file.close();
        subscribe(1);
        copy(file.fileName());
        QCOMPARE(packets.size(), 1);
        QCOMPARE(packets.last().type, MessageType::CLIPBOARD_DATA);
        const auto offer = packets.last().payload;
        subscribe(2);
        const auto request = ClipboardFileRequest{}.encode();
        bridge.receive(2, MessageType::CLIPBOARD_FILE_REQUEST, request);
        QCOMPARE(packets.last().type, MessageType::FILE_TRANSFER_CANCEL);
        QCOMPARE(packets.last().id, 2u);
        bridge.receive(1, MessageType::FILE_TRANSFER_INIT, request);
        QCOMPARE(packets.last().type, MessageType::FILE_TRANSFER_CANCEL);
        bridge.receive(1, MessageType::CLIPBOARD_FILE_REQUEST, request);
        QCOMPARE(packets.last().type, MessageType::CLIPBOARD_FILE_CHUNK);
        QCOMPARE(packets.last().id, 1u);
        ClipboardFileChunk chunk;
        QVERIFY(chunk.decode(packets.last().payload));
        QCOMPARE(chunk.data, QByteArray("test"));
        QVERIFY(file.open(QIODevice::Append));
        QCOMPARE(file.write("new"), 3);
        file.close();
        bridge.receive(1, MessageType::CLIPBOARD_FILE_REQUEST, request);
        QCOMPARE(packets.last().type, MessageType::FILE_TRANSFER_CANCEL);
        bridge.receive(1, MessageType::CLIPBOARD_DATA, offer);
        bridge.receive(1, MessageType::CLIPBOARD_FILE_REQUEST, request);
        QCOMPARE(packets.last().type, MessageType::FILE_TRANSFER_CANCEL);
    }
    void slidingWindowIsPrivate() {
        QTemporaryDir dir;
        QFile file(dir.filePath("large.dat"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.resize(FileTransferManager::kSmallFileThreshold + 1));
        file.close();
        subscribe(1);
        subscribe(2);
        copy(file.fileName());
        QCOMPARE(packets.size(), 2);
        packets.clear();
        bridge.receive(1, MessageType::FILE_TRANSFER_INIT, FileTransferInit{}.encode());
        QCOMPARE(packets.size(), FileTransferManager::kWindowSize);
        bridge.receive(2, MessageType::FILE_TRANSFER_ACK, FileTransferAck{}.encode());
        QCOMPARE(packets.size(), FileTransferManager::kWindowSize);
        bridge.receive(1, MessageType::FILE_TRANSFER_ACK, FileTransferAck{}.encode());
        QCOMPARE(packets.size(), FileTransferManager::kWindowSize + 1);
        for (const auto& packet : packets) {
            QCOMPARE(packet.id, 1u);
            QCOMPARE(packet.type, MessageType::FILE_TRANSFER_CHUNK);
        }
        bridge.receive(1, MessageType::FILE_TRANSFER_CANCEL, FileTransferCancel{}.encode());
        QCOMPARE(packets.last().type, MessageType::FILE_TRANSFER_CANCEL);
        subscribe(1, false);
        subscribe(1);
        bridge.receive(1, MessageType::FILE_TRANSFER_INIT, FileTransferInit{}.encode());
        QCOMPARE(packets.last().type, MessageType::FILE_TRANSFER_CANCEL);
    }
    void packetBoundaries() {
        const auto data = ClipboardMessage(QString(100000, 'a')).encode();
        QVERIFY(AgentPacket::fromClient(MessageType::CLIPBOARD_DATA, data));
        QVERIFY(!AgentPacket::fromClient(MessageType::CLIPBOARD_DATA, data + 'x'));
        QVERIFY(!AgentPacket::fromClient(MessageType::CLIPBOARD_DATA, data.left(45)));
        QVERIFY(!AgentPacket::fromClient(MessageType::FILE_TRANSFER_CHUNK, FileTransferChunk{}.encode()));
        QVERIFY(!AgentPacket::fromAgent(MessageType::CLIPBOARD_FILE_REQUEST, ClipboardFileRequest{}.encode()));
        QVERIFY(!AgentPacket::fromAgent(MessageType::SCREEN_DATA, data));
        const auto wire = AgentPacket::wrap(4, data);
        quint32 length{};
        quint64 subscription{};
        QVERIFY(AgentPacket::readPrefix(wire.constData(), length, subscription, AgentPacket::MaxInputSize));
        QCOMPARE(length, data.size());
        QCOMPARE(subscription, 4u);
        QVERIFY(!AgentPacket::readPrefix(AgentPacket::wrap(0, data).constData(), length,
                                         subscription, AgentPacket::MaxInputSize));
    }
};

QTEST_MAIN(AgentClipboardTest)
#include "test_agentclipboard.moc"
