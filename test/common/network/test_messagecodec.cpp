#include "common/network/AccessProof.h"
#include <QtTest/QTest>
#include <QtCore/QDataStream>
#include <QtCore/QIODevice>
#include "common/network/Protocol.h"
#include "common/config/ProtocolConstants.h"

class TestMessageCodec : public QObject {
    Q_OBJECT
private slots:
    // ── MessageHeader（24 字节帧头往返）──
    void messageHeader_roundtrip() {
        MessageHeader src;
        src.magic = ProtocolConstants::ProtocolMagic;
        src.type = MessageType::VERSION_EXCHANGE;
        src.length = 42;
        src.checksum = 0xDEADBEEF;
        src.timestamp = 1234567890123ULL;

        const QByteArray bytes = src.encode();
        QCOMPARE(bytes.size(), static_cast<qsizetype>(ProtocolConstants::SerializedHeaderSize));

        MessageHeader dst;
        QVERIFY(dst.decode(bytes));
        QCOMPARE(dst.magic, src.magic);
        QCOMPARE(dst.type, src.type);
        QCOMPARE(dst.length, src.length);
        QCOMPARE(dst.checksum, src.checksum);
        QCOMPARE(dst.timestamp, src.timestamp);
    }

    // ── Protocol::parseMessage（帧层解析行为）──
    void parseMessage_completeFrame_parses() {
        BaseMessage msg;
        msg.data = QByteArrayLiteral("hello");
        const QByteArray frame = Protocol::createMessage(MessageType::CLIPBOARD_DATA, msg);

        MessageHeader header;
        QByteArray payload;
        const qsizetype consumed = Protocol::parseMessage(frame, header, payload);
        QCOMPARE(consumed, static_cast<qsizetype>(frame.size()));
        QCOMPARE(header.type, MessageType::CLIPBOARD_DATA);
        QCOMPARE(payload, msg.data);
    }

    void parseMessage_incompleteFrame_returnsMinusOne() {
        BaseMessage msg;
        msg.data = QByteArrayLiteral("hello");
        const QByteArray frame = Protocol::createMessage(MessageType::CLIPBOARD_DATA, msg);

        MessageHeader header;
        QByteArray payload;
        QCOMPARE(Protocol::parseMessage(frame.left(frame.size() - 1), header, payload), qsizetype(-1));
    }

    void parseMessage_badMagic_returnsZero() {
        BaseMessage msg;
        msg.data = QByteArrayLiteral("hello");
        QByteArray frame = Protocol::createMessage(MessageType::CLIPBOARD_DATA, msg);
        frame[0] = char(0x00);   // 破坏魔数首字节（小端低位）

        MessageHeader header;
        QByteArray payload;
        QCOMPARE(Protocol::parseMessage(frame, header, payload), qsizetype(0));
    }

    void parseMessage_badChecksum_returnsZero() {
        BaseMessage msg;
        msg.data = QByteArrayLiteral("hello");
        QByteArray frame = Protocol::createMessage(MessageType::CLIPBOARD_DATA, msg);
        frame[static_cast<int>(ProtocolConstants::SerializedHeaderSize)] = char(0x00);   // 破坏载荷使校验和失配

        MessageHeader header;
        QByteArray payload;
        QCOMPARE(Protocol::parseMessage(frame, header, payload), qsizetype(0));
    }

    // ── EncodePrefs（认证成功后的编码偏好单向通知）──
    void encodePrefs_roundtrip() {
        EncodePrefs src;
        src.imageQuality = 75;
        src.colorDepth = 24;

        const QByteArray bytes = src.encode();
        EncodePrefs dst;
        QVERIFY(dst.decode(bytes));
        QCOMPARE(dst.imageQuality, src.imageQuality);
        QCOMPARE(dst.colorDepth, src.colorDepth);
    }

    void encodePrefs_decode_emptyBuffer_fails() {
        EncodePrefs prefs;
        QVERIFY(!prefs.decode(QByteArray()));
    }

    void encodePrefs_decode_truncatedBuffer_fails() {
        EncodePrefs src;
        src.imageQuality = 50;
        src.colorDepth = 16;
        const QByteArray bytes = src.encode();

        EncodePrefs dst;
        QVERIFY(!dst.decode(bytes.left(bytes.size() - 1))); // 截断一字节
    }

    // ── VersionExchange（身份/应用版本/OS）──
    void versionExchange_roundtrip() {
        for (bool view : {false, true}) {
            for (bool active : {false, true}) {
                VersionExchange hello;
                hello.viewOnly = view;
                hello.userInitiated = active;
                auto encoded = hello.encode();
                VersionExchange received;
                QVERIFY(received.decode(encoded));
                QCOMPARE(received.viewOnly, view);
                QCOMPARE(received.userInitiated, active);
                QVERIFY(!received.decode(encoded.chopped(1)));
                encoded[encoded.size() - 2] = 2;
                QVERIFY(!received.decode(encoded));
            }
        }
        VersionExchange src;
        src.appVersion = QStringLiteral("1.0.0");
        src.clientName = QStringLiteral("UltraDesktop Client");
        src.clientOS = QStringLiteral("Windows");

        const QByteArray bytes = src.encode();
        VersionExchange dst;
        QVERIFY(dst.decode(bytes));
        QCOMPARE(dst.appVersion, src.appVersion);
        QCOMPARE(dst.clientName, src.clientName);
        QCOMPARE(dst.clientOS, src.clientOS);
    }

    void versionExchange_rdcpWireContract() {
        VersionExchange request;
        request.appVersion = QStringLiteral("5.1.2");
        request.rdcp.supported = Rdcp::Required | Rdcp::DesktopState;
        const auto data = request.encode();
        // 固定小端序和字段偏移，防止编解码两边同步误改而往返测试仍通过。
        QCOMPARE(data, QByteArray::fromHex("05000000 352e312e32 00000000 00000000 "
                                           "52444350 0400 07000000 03000000 0000"));
        VersionExchange decoded;
        QVERIFY(decoded.decode(data));
        QCOMPARE(decoded.rdcp.version, Rdcp::Version);
        QCOMPARE(decoded.rdcp.supported, request.rdcp.supported);
        QCOMPARE(decoded.rdcp.required, Rdcp::Required);
        auto legacy = data;
        legacy.remove(17, 14);
        QVERIFY(!decoded.decode(legacy));
        auto corrupt = data;
        corrupt[17] = char(0);
        QVERIFY(!decoded.decode(corrupt));

        VersionExchangeResponse reply;
        reply.appVersion = QStringLiteral("5.0.0");
        reply.rdcp = Rdcp::serviceOffer();
        reply.status = Rdcp::Status::MissingCapability;
        reply.unattended = true;
        const auto response = reply.encode();
        VersionExchangeResponse result;
        QVERIFY(result.decode(response));
        QCOMPARE(result.rdcp.version, Rdcp::Version);
        QCOMPARE(result.rdcp.supported, reply.rdcp.supported);
        QCOMPARE(result.rdcp.required, reply.rdcp.required);
        QCOMPARE(result.status, Rdcp::Status::MissingCapability);
        QVERIFY(!result.decode(response.chopped(16))); // 4.x 响应没有协商区
        QVERIFY(!result.decode(response.chopped(15))); // 仅带服务角色的旧响应
        auto malformed = response;
        malformed[malformed.size() - 2] = '\xff';
        QVERIFY(!result.decode(malformed));
    }

    // ── VersionExchangeResponse（身份字段 + 认证参数）──
    void versionExchangeResponse_roundtrip_accessCode() {
        VersionExchangeResponse src;
        src.appVersion = QStringLiteral("1.0.0");
        src.serverName = QStringLiteral("UltraDesktop Server");
        src.serverOS = QStringLiteral("Windows");
        src.iterations = 100000;
        src.keyLength = 32;
        src.saltHex = QStringLiteral("0123456789abcdef0123456789abcdef");

        const QByteArray bytes = src.encode();
        VersionExchangeResponse dst;
        QVERIFY(dst.decode(bytes));
        QCOMPARE(dst.appVersion, src.appVersion);
        QCOMPARE(dst.serverName, src.serverName);
        QCOMPARE(dst.serverOS, src.serverOS);
        QCOMPARE(dst.iterations, src.iterations);
        QCOMPARE(dst.keyLength, src.keyLength);
        QCOMPARE(dst.saltHex, src.saltHex);
        QVERIFY(!dst.unattended);
        src.unattended = true;
        QVERIFY(dst.decode(src.encode()));
        QVERIFY(dst.unattended);
        auto malformed = src.encode();
        malformed.back() = char(2);
        QVERIFY(!dst.decode(malformed));
    }

    // 已核验的本机环回连接允许空盐
    void versionExchangeResponse_roundtrip_noPasswordMode() {
        VersionExchangeResponse src;
        src.appVersion = QStringLiteral("1.0.0");
        src.serverName = QStringLiteral("UltraDesktop Server");
        src.serverOS = QStringLiteral("Linux");

        const QByteArray bytes = src.encode();
        VersionExchangeResponse dst;
        QVERIFY(dst.decode(bytes));
        QCOMPARE(dst.iterations, quint32(0));
        QCOMPARE(dst.keyLength, quint32(0));
        QVERIFY(dst.saltHex.isEmpty());
    }

    // ── 负向用例：畸形长度前缀必须被拒绝（钉死协议健壮性契约）──
    void versionExchange_decode_oversizedNameLength_fails() {
        // clientName 长度前缀 = 0xFFFFFFFF（远超 MaxHostnameLength=1024）。
        // readPrefixedString 修复前对此只返回空串、不置流错误也不消费字符串数据，
        // 随后 clientOS 把 name 数据前 4 字节当长度前缀误解析，decode 假成功返回 true。
        // 修复后应置 ReadCorruptData，decode 返回 false。
        QByteArray payload;
        QDataStream out(&payload, QIODevice::WriteOnly);
        out.setByteOrder(QDataStream::LittleEndian);
        out << quint32(5);            // appVersion 长度=5
        out.writeRawData("1.0.0", 5); // appVersion 数据
        out << quint32(0xFFFFFFFF);   // clientName 长度前缀（超限）
        out << quint32(2);            // 会被误读为 clientOS 长度前缀
        out.writeRawData("AB", 2);    // 会被误读为 clientOS 数据

        VersionExchange req;
        QVERIFY(!req.decode(payload));   // 畸形包必须被拒绝
    }

    void versionExchange_decode_oversizedAppVersion_fails() {
        // appVersion 长度前缀 = MaxAppVersionLength+1（超限必须拒绝）
        QByteArray payload;
        QDataStream out(&payload, QIODevice::WriteOnly);
        out.setByteOrder(QDataStream::LittleEndian);
        out << quint32(ProtocolConstants::MaxAppVersionLength + 1);   // appVersion 长度前缀（超限）
        const QByteArray filler(static_cast<int>(ProtocolConstants::MaxAppVersionLength + 1), '1');
        out.writeRawData(filler.constData(), filler.size());

        VersionExchange req;
        QVERIFY(!req.decode(payload));
    }

    // ── ClipboardMessage（整数溢出防 DoS）──
    void clipboardMessage_textRoundtrip() {
        ClipboardMessage src(QStringLiteral("hello clipboard"));
        const QByteArray bytes = src.encode();

        ClipboardMessage dst;
        QVERIFY(dst.decode(bytes));
        QVERIFY(dst.isText());
        QCOMPARE(dst.text(), QStringLiteral("hello clipboard"));
    }

    void clipboardMessage_textDecode_oversizedDataSize_fails() {
        // TEXT 载荷声称 dataSize=0xFFFFFFFF（实际仅 5 字节）。修复前 static_cast<int>
        // 溢出回绕使边界校验失效，data.resize(0xFFFFFFFF) 分配约 4GiB（远程单包 DoS）；
        // 修复后以 qsizetype 比较，required 远超缓冲区，decode 在 resize 前返回 false。
        QByteArray payload;
        QDataStream out(&payload, QIODevice::WriteOnly);
        out.setByteOrder(QDataStream::LittleEndian);
        out << static_cast<quint8>(0x01);   // ClipboardDataType::TEXT
        out << quint32(0xFFFFFFFF);         // 超限 dataSize

        ClipboardMessage msg;
        QVERIFY(!msg.decode(payload));
    }

    void clipboardMessage_imageDecode_oversizedDataSize_fails() {
        // IMAGE 载荷声称 dataSize=0xFFFFFFFF，同 TEXT 分支的溢出路径。
        QByteArray payload;
        QDataStream out(&payload, QIODevice::WriteOnly);
        out.setByteOrder(QDataStream::LittleEndian);
        out << static_cast<quint8>(0x02);   // ClipboardDataType::IMAGE
        out << quint32(1920);               // width
        out << quint32(1080);               // height
        out << quint32(0xFFFFFFFF);         // 超限 dataSize

        ClipboardMessage msg;
        QVERIFY(!msg.decode(payload));
    }

    // ── CursorMessage（pixelSize 有符号溢出防绕过）──
    void cursorMessage_roundtrip() {
        CursorMessage src(10, 20, 1, 2, 2, 2, QByteArray(16, '\x42'));  // 2×2 RGBA = 16 字节
        const QByteArray bytes = src.encode();

        CursorMessage dst;
        QVERIFY(dst.decode(bytes));
        QCOMPARE(dst.posX, 10);
        QCOMPARE(dst.posY, 20);
        QCOMPARE(dst.width, 2);
        QCOMPARE(dst.height, 2);
        QCOMPARE(dst.pixels, QByteArray(16, '\x42'));
    }

    void cursorMessage_decode_oversizedPixelSize_fails() {
        // pixelSize=0x7FFFFFFF（声称约 2GiB 像素，实际仅 4 字节）。修复前 28+pixelSize
        // 有符号溢出回绕为负，dataBuffer.size()<负值 恒不成立使校验被绕过，decode 返回 true；
        // 修复后以 qsizetype 计算，28+0x7FFFFFFF 远超缓冲区，decode 返回 false。
        QByteArray payload;
        QDataStream out(&payload, QIODevice::WriteOnly);
        out.setByteOrder(QDataStream::LittleEndian);
        out << qint32(0) << qint32(0) << qint32(0) << qint32(0);  // posX/posY/hotX/hotY
        out << qint32(2) << qint32(2);                            // width/height
        out << qint32(0x7FFFFFFF);                                // 超限 pixelSize
        const QByteArray fakePixels(4, '\x42');
        out.writeRawData(fakePixels.constData(), fakePixels.size());

        CursorMessage cursor;
        QVERIFY(!cursor.decode(payload));
    }

    // ── 解码层纵深防御（非法 UTF-8 / 尾部垃圾）──
    void versionExchange_decode_invalidUtf8_fails() {
        // clientName 含非法 UTF-8 字节(0xFF)。修复前静默替换为 U+FFFD 并 decode 成功；
        // 修复后 readPrefixedString 校验 UTF-8，非法内容置错误态，decode 返回 false。
        QByteArray payload;
        QDataStream out(&payload, QIODevice::WriteOnly);
        out.setByteOrder(QDataStream::LittleEndian);
        out << quint32(5);                  // appVersion 长度=5
        out.writeRawData("1.0.0", 5);       // appVersion 数据
        out << quint32(1);                  // clientName 长度=1
        const QByteArray badUtf8(1, '\xFF');  // 非法 UTF-8 字节
        out.writeRawData(badUtf8.constData(), badUtf8.size());
        out << quint32(0);                  // clientOS 空

        VersionExchange req;
        QVERIFY(!req.decode(payload));
    }

    void versionExchange_decode_trailingBytes_fails() {
        // 合法版本交换包尾部追加垃圾字节。修复前忽略尾部垃圾 decode 成功；
        // 修复后 decode 末尾 atEnd 检查拒绝尾部多余字节。
        VersionExchange src;
        src.appVersion = QStringLiteral("1.0.0");
        src.clientName = QStringLiteral("UltraDesktop Client");
        src.clientOS = QStringLiteral("Windows");
        QByteArray payload = src.encode();
        payload.append('\x99');             // 尾部垃圾字节

        VersionExchange req;
        QVERIFY(!req.decode(payload));
    }

    // ── 合法多字节 UTF-8 必须解码成功（防 UTF-8 校验误杀；中文环境计算机名/用户名）──
    void versionExchange_roundtrip_multibyteUtf8() {
        VersionExchange src;
        src.appVersion = QStringLiteral("1.0.0");
        src.clientName = QStringLiteral("主机-电脑");   // CJK 多字节
        src.clientOS = QStringLiteral("Windows");
        const QByteArray bytes = src.encode();

        VersionExchange dst;
        QVERIFY(dst.decode(bytes));
        QCOMPARE(dst.clientName, QStringLiteral("主机-电脑"));
    }

    // ── 其余解码器 atEnd 尾部垃圾拒绝（per-decoder 覆盖）──
    void versionExchangeResponse_decode_trailingBytes_fails() {
        VersionExchangeResponse src;
        src.appVersion = QStringLiteral("1.0.0");
        src.serverName = QStringLiteral("UltraDesktop Server");
        src.serverOS = QStringLiteral("Windows");
        QByteArray payload = src.encode();
        payload.append('\x99');
        VersionExchangeResponse dst;
        QVERIFY(!dst.decode(payload));
    }

    void encodePrefs_decode_trailingBytes_fails() {
        EncodePrefs src;
        src.imageQuality = 75;
        src.colorDepth = 24;
        QByteArray payload = src.encode();
        payload.append('\x99');
        EncodePrefs dst;
        QVERIFY(!dst.decode(payload));
    }

    void authenticationRequest_containsOnlyProof() {
        AuthenticationRequest src;
        src.passwordHash = QString(64, 'a');
        const auto data = src.encode();
        QCOMPARE(data.size(), 4 + 64);
        AuthenticationRequest dst;
        QVERIFY(dst.decode(data));
        QCOMPARE(dst.passwordHash, src.passwordHash);
        QVERIFY(!dst.decode(QByteArray(4, 0) + data));  // 拒绝旧格式
    }

    void authenticationRequest_decode_trailingBytes_fails() {
        AuthenticationRequest src;
        src.passwordHash = QStringLiteral("0123456789abcdef");
        QByteArray payload = src.encode();
        payload.append('\x99');
        AuthenticationRequest dst;
        QVERIFY(!dst.decode(payload));
    }

    void serverProofIsBoundToCertificateAndDirection() {
        const QByteArray key(32, 'k'), certificate(32, 'a');
        AuthenticationResponse src{};
        src.result = AuthResult::SUCCESS;
        src.serverProof = AccessProof::server(key, certificate);
        QCOMPARE(src.serverProof.size(), 32);
        QVERIFY(src.serverProof != AccessProof::client(key, certificate));
        QVERIFY(src.serverProof != AccessProof::server(key, QByteArray(32, 'b')));
        QVERIFY(AccessProof::server({}, certificate).isEmpty());
        const auto raw = src.encode();
        AuthenticationResponse decoded{};
        QVERIFY(decoded.decode(raw));
        QCOMPARE(decoded.serverProof, src.serverProof);
        QVERIFY(!decoded.decode(raw.chopped(1)));
        QVERIFY(!decoded.decode(raw + 'x'));
        src.result = AuthResult::INVALID_CREDENTIALS;
        QVERIFY(src.encode().isEmpty());
    }

    void authenticationResponse_decode_trailingBytes_fails() {
        AuthenticationResponse src;
        src.result = AuthResult::SUCCESS;
        src.sessionId = QStringLiteral("session-abc");
        QByteArray payload = src.encode();
        payload.append('\x99');
        AuthenticationResponse dst;
        QVERIFY(!dst.decode(payload));
    }

    // ── 其余字符串解码器非法 UTF-8 拒绝 ──
    void versionExchangeResponse_decode_invalidUtf8_fails() {
        QByteArray payload;
        QDataStream out(&payload, QIODevice::WriteOnly);
        out.setByteOrder(QDataStream::LittleEndian);
        out << quint32(5);                 // appVersion 长度=5
        out.writeRawData("1.0.0", 5);      // appVersion 数据
        out << quint32(1);                 // serverName 长度=1
        const QByteArray badUtf8(1, '\xFF');
        out.writeRawData(badUtf8.constData(), badUtf8.size());
        out << quint32(0);                 // serverOS 空
        VersionExchangeResponse dst;
        QVERIFY(!dst.decode(payload));
    }

    void authenticationRequest_decode_invalidUtf8_fails() {
        QByteArray payload;
        QDataStream out(&payload, QIODevice::WriteOnly);
        out.setByteOrder(QDataStream::LittleEndian);
        out << quint32(1);                 // 识别码证明长度=1
        const QByteArray badUtf8(1, '\xFF');
        out.writeRawData(badUtf8.constData(), badUtf8.size());
        AuthenticationRequest dst;
        QVERIFY(!dst.decode(payload));
    }

    void authenticationResponse_decode_invalidUtf8_fails() {
        QByteArray payload;
        QDataStream out(&payload, QIODevice::WriteOnly);
        out.setByteOrder(QDataStream::LittleEndian);
        out << static_cast<quint8>(AuthResult::SUCCESS);  // result
        out << quint32(1);                 // sessionId 长度=1
        const QByteArray badUtf8(1, '\xFF');
        out.writeRawData(badUtf8.constData(), badUtf8.size());
        AuthenticationResponse dst;
        QVERIFY(!dst.decode(payload));
    }

    // 版本交换响应携带认证参数后，saltHex 非法 UTF-8 同样必须拒绝
    void versionExchangeResponse_decode_invalidUtf8Salt_fails() {
        QByteArray payload;
        QDataStream out(&payload, QIODevice::WriteOnly);
        out.setByteOrder(QDataStream::LittleEndian);
        out << quint32(5);                 // appVersion 长度=5
        out.writeRawData("1.0.0", 5);      // appVersion 数据
        out << quint32(0);                 // serverName 空
        out << quint32(0);                 // serverOS 空
        out << quint32(100000);            // iterations
        out << quint32(32);                // keyLength
        out << quint32(1);                 // saltHex 长度=1
        const QByteArray badUtf8(1, '\xFF');
        out.writeRawData(badUtf8.constData(), badUtf8.size());
        VersionExchangeResponse dst;
        QVERIFY(!dst.decode(payload));
    }

    // ── ClipboardMessage 文件列表（FILE_LIST 载荷往返 + 负向用例）──
    void testClipboardMessageFileListRoundTrip() {
        ClipboardFileList list;
        list.files.append({"report.pdf", 1048576, 1690000000000LL, false});
        list.files.append({"image.png", 512000, 1690000001000LL, false});
        list.flags = 1;

        ClipboardMessage msg(list);
        QCOMPARE(msg.isFileList(), true);
        QCOMPARE(msg.isText(), false);
        QCOMPARE(msg.isImage(), false);

        QByteArray encoded = msg.encode();
        QVERIFY(!encoded.isEmpty());

        ClipboardMessage decoded;
        QVERIFY(decoded.decode(encoded));
        QCOMPARE(decoded.isFileList(), true);

        ClipboardFileList dl = decoded.fileList();
        QCOMPARE(dl.files.size(), 2);
        QCOMPARE(dl.files[0].fileName, QString("report.pdf"));
        QCOMPARE(dl.files[0].fileSize, static_cast<quint64>(1048576));
        QCOMPARE(dl.files[0].modifyTimeMs, 1690000000000LL);
        QCOMPARE(dl.files[0].isDirectory, false);
        QCOMPARE(dl.files[1].fileName, QString("image.png"));
        QCOMPARE(dl.flags, static_cast<quint8>(1));
    }

    void testClipboardMessageFileListEmpty() {
        ClipboardFileList list;
        ClipboardMessage msg(list);
        QByteArray encoded = msg.encode();

        ClipboardMessage decoded;
        QVERIFY(decoded.decode(encoded));
        QCOMPARE(decoded.fileList().files.size(), 0);
    }

    void testClipboardMessageFileListRejectsInvalid() {
        QByteArray bad(2, '\0');
        ClipboardMessage msg;
        QVERIFY(!msg.decode(bad));

        QByteArray badType;
        QDataStream s(&badType, QIODevice::WriteOnly);
        s.setByteOrder(QDataStream::LittleEndian);
        s << static_cast<quint8>(0xFF);
        QVERIFY(!msg.decode(badType));
    }
};

QTEST_MAIN(TestMessageCodec)
#include "test_messagecodec.moc"
