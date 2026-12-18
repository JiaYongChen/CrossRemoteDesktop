#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QMetaType>
#include <QtCore/QString>
#include <QtCore/QtGlobal>
#include <QtCore/QVector>

#include "Rdcp.h"

// 取消Windows SDK中的宏定义,避免命名冲突
#ifdef _WIN32
#ifdef MOUSE_EVENT
#undef MOUSE_EVENT
#endif
#ifdef KEYBOARD_EVENT
#undef KEYBOARD_EVENT
#endif
#endif

// 消息类型枚举——按功能域分段编号，每域预留 0xNN01~0xNNFF 扩展空间。
// 低位域(0x00~0x30)为会话业务消息，高位域(0xF0)为传输层保活消息。
enum class MessageType : quint32 {
    // 连接与认证 (0x00xx)
    VERSION_EXCHANGE            = 0x0001,
    VERSION_EXCHANGE_RESPONSE   = 0x0002,   // 携带认证参数（salt/PBKDF2 参数）
    AUTHENTICATION_REQUEST      = 0x0003,
    AUTHENTICATION_RESPONSE     = 0x0004,
    ENCODE_PREFS                = 0x0005,   // 编码偏好（编码参数）单向通知：客户端 → 服务端

    DESKTOP_STATE               = 0x0006,
    LOGIN_CHALLENGE             = 0x0007,
    LOGIN_ENVELOPE              = 0x0008,
    LOGIN_RESULT                = 0x0009,
    // 0x000A 保留给旧版设备配对消息，不再使用。
    LOGIN_CANCEL                = 0x000B, // 取消尚未提交的本次挑战，不包含登录凭据
    LOGIN_REQUEST               = 0x000C, // 用户主动重新打开登录框，引用本连接撤销的挑战

    // 屏幕数据 (0x10xx)
    SCREEN_DATA             = 0x1001,
    CURSOR_SHAPE            = 0x1002,

    // 输入事件 (0x20xx)
    MOUSE_EVENT             = 0x2001,
    KEYBOARD_EVENT          = 0x2002,

    // 剪贴板 (0x30xx)
    CLIPBOARD_DATA          = 0x3001,

    // 剪贴板文件传输 (0x30xx) — 扩展
    CLIPBOARD_FILE_REQUEST   = 0x3002,       // 粘贴方 → 复制方：请求文件数据
    CLIPBOARD_FILE_CHUNK     = 0x3003,       // 复制方 → 粘贴方：文件数据块
    CLIPBOARD_SUBSCRIBE      = 0x3004,       // 已授权的无人值守连接，单字节 1 订阅，0 关闭

    // 文件传输 (0x40xx)
    FILE_TRANSFER_INIT       = 0x4001,       // 粘贴方 → 复制方：发起大文件传输
    FILE_TRANSFER_CHUNK      = 0x4002,       // 复制方 → 粘贴方：分块数据（64KB，带SEQ）
    FILE_TRANSFER_ACK        = 0x4003,       // 粘贴方 → 复制方：确认 + 滑动窗口
    FILE_TRANSFER_CANCEL     = 0x4004,       // 双向：取消传输

    // 心跳 (0xF0xx)——传输层保活，独立于会话业务消息
    HEARTBEAT               = 0xF001,
    HEARTBEAT_RESPONSE      = 0xF002
};

// 选项按连接协商，业务层仍需另外核验身份、控制权限和用户选择。
namespace Rdcp {
[[nodiscard]] constexpr bool allows(quint32 negotiated, MessageType type) {
    switch (type) {
    case MessageType::ENCODE_PREFS:
        return (negotiated & EncodePrefs) != 0;
    case MessageType::DESKTOP_STATE:
        return (negotiated & DesktopState) != 0;
    case MessageType::LOGIN_REQUEST:
    case MessageType::LOGIN_CANCEL:
        return (negotiated & (NativeSignIn | WindowsLogin | DesktopState))
            == (NativeSignIn | WindowsLogin | DesktopState);
    case MessageType::LOGIN_CHALLENGE:
    case MessageType::LOGIN_ENVELOPE:
    case MessageType::LOGIN_RESULT:
        return (negotiated & WindowsLogin) != 0;
    case MessageType::CLIPBOARD_DATA:
    case MessageType::CLIPBOARD_SUBSCRIBE:
    case MessageType::CLIPBOARD_FILE_REQUEST:
    case MessageType::CLIPBOARD_FILE_CHUNK:
    case MessageType::FILE_TRANSFER_INIT:
    case MessageType::FILE_TRANSFER_CHUNK:
    case MessageType::FILE_TRANSFER_ACK:
    case MessageType::FILE_TRANSFER_CANCEL:
        return (negotiated & Clipboard) != 0;
    default:
        return true;
    }
}
} // namespace Rdcp

// 鼠标事件类型
enum class MouseEventType : quint8 {
    MOVE = 0x01,
    LEFT_PRESS = 0x02,
    LEFT_RELEASE = 0x03,
    RIGHT_PRESS = 0x04,
    RIGHT_RELEASE = 0x05,
    MIDDLE_PRESS = 0x06,
    MIDDLE_RELEASE = 0x07,
    WHEEL_UP = 0x08,
    WHEEL_DOWN = 0x09,
    LEFT_DOUBLE_CLICK = 0x0A,
    RIGHT_DOUBLE_CLICK = 0x0B,
    MIDDLE_DOUBLE_CLICK = 0x0C
};

// 键盘事件类型
enum class KeyboardEventType : quint8 {
    KEY_PRESS = 0x01,
    KEY_RELEASE = 0x02
};

// 认证结果
enum class AuthResult : quint8 {
    SUCCESS             = 0x00,
    INVALID_CREDENTIALS = 0x01,
    ACCESS_DENIED       = 0x02,
};

// 编解码接口：仅负责消息打包与从缓冲区解包
class IMessageCodec {
public:
    virtual ~IMessageCodec() = default;

    // 将类型与载荷编码为可发送的数据帧
    [[nodiscard]] virtual QByteArray encode() const = 0;

    // 从接收缓冲区尝试解析一帧，成功则填充header与payload，并从buffer移除已消费字节
    [[nodiscard]] virtual bool decode(const QByteArray& dataBuffer) = 0;
};

// 消息头结构
struct MessageHeader : public IMessageCodec {
    quint32 magic;          // 魔数
    MessageType type;       // 消息类型
    quint32 length;         // 数据长度
    quint32 checksum;       // 校验和
    quint64 timestamp;      // 时间戳

    [[nodiscard]] QByteArray encode() const;
    [[nodiscard]] bool decode(const QByteArray& dataBuffer);
};

//基础数据
struct BaseMessage : public IMessageCodec {
    QByteArray data;

    [[nodiscard]] QByteArray encode() const;
    [[nodiscard]] bool decode(const QByteArray& dataBuffer);
};

enum class DesktopState : quint8 {
    Waiting, SigningIn, Unlocking, Manual, OtherUser, CaptureUnavailable,
    Ready, LoginFailed, SessionUnavailable, CaptureStarting, NativeSignIn, NativeUnavailable,
    RdpActive, RdpRecovering, RdpFailed // 仅协商 RdpRecovery 后可用
};

// 连接意图只能缩小权限，授权来自服务端。
struct VersionExchange : public IMessageCodec {
    QString appVersion;   // 用于诊断和最低安全版本检查
    Rdcp::Offer rdcp;
    QString clientName;
    QString clientOS;
    bool viewOnly = false;
    bool userInitiated = false;

    // 将当前结构体序列化为QByteArray（小端）
    [[nodiscard]] QByteArray encode() const;
    // 从QByteArray反序列化到当前结构体（小端）
    [[nodiscard]] bool decode(const QByteArray& dataBuffer);
};

// 版本交换响应数据（身份/应用版本 + 认证参数）
//
// PBKDF2 认证参数随版本交换响应下发：
// 外部连接必须使用识别码派生证明。仅经系统核验的本机自连允许空盐值。
struct VersionExchangeResponse : public IMessageCodec {
    QString appVersion;   // 用于诊断和最低安全版本检查
    Rdcp::Offer rdcp = Rdcp::serverOffer();
    Rdcp::Status status = Rdcp::Status::Ok;
    QString serverName;
    QString serverOS;

    // 认证参数（每连接动态生成）
    quint32 iterations = 0;   // PBKDF2 迭代次数，如 100000
    quint32 keyLength = 0;    // 派生密钥长度（字节），如 32
    QString saltHex;
    bool unattended = false;  // 无人值守角色，登录和剪贴板仍需单独协商

    [[nodiscard]] QByteArray encode() const;
    [[nodiscard]] bool decode(const QByteArray& dataBuffer);
};

// 编码偏好——认证成功后客户端单向通知服务端
struct EncodePrefs : public IMessageCodec {
    quint8 imageQuality;  // JPEG 质量 1-100
    quint8 colorDepth;    // 色深 16/24/32

    // 将当前结构体序列化为QByteArray（小端）
    [[nodiscard]] QByteArray encode() const;
    // 从QByteArray反序列化到当前结构体（小端）
    [[nodiscard]] bool decode(const QByteArray& dataBuffer);
};

// 认证请求数据
struct AuthenticationRequest : public IMessageCodec {
    QString passwordHash;    // 识别码与本次连接随机盐派生的 PBKDF2 证明

    [[nodiscard]] QByteArray encode() const;
    [[nodiscard]] bool decode(const QByteArray& dataBuffer);
};

// 认证响应数据
struct AuthenticationResponse : public IMessageCodec {
    AuthResult result;
    QString sessionId;
    QByteArray serverProof;

    [[nodiscard]] QByteArray encode() const;
    [[nodiscard]] bool decode(const QByteArray& dataBuffer);
};

// 鼠标事件数据
struct MouseEvent : public IMessageCodec {
    MouseEventType eventType;
    qint16 x;
    qint16 y;
    qint16 wheelDelta;

    [[nodiscard]] QByteArray encode() const;
    [[nodiscard]] bool decode(const QByteArray& dataBuffer);
};

// 键盘事件数据
struct KeyboardEvent : public IMessageCodec {
    KeyboardEventType eventType;
    quint32 keyCode;
    quint32 modifiers;
    QString text;

    [[nodiscard]] QByteArray encode() const;
    [[nodiscard]] bool decode(const QByteArray& dataBuffer);
};

// 屏幕数据压缩类型标志
enum class ScreenDataFlags : quint8 {
    NONE = 0x00,           ///< 无特殊标志（仅JPEG压缩）
    SCALED = 0x02          ///< 图像已缩放（需要客户端放大显示）
};

// 屏幕数据
struct ScreenData : public IMessageCodec {
    quint16 x;
    quint16 y;
    quint16 width;             ///< 当前图像宽度（可能是缩放后的）
    quint16 height;            ///< 当前图像高度（可能是缩放后的）
    quint16 originalWidth;     ///< 原始图像宽度（缩放前）
    quint16 originalHeight;    ///< 原始图像高度（缩放前）
    quint32 dataSize;
    quint8 flags;              ///< 压缩标志 (ScreenDataFlags)
    quint64 captureTimestamp;  ///< 服务端捕获时间戳 (ms since epoch)，用于端到端延迟测量
    QByteArray imageData;

    ScreenData() : x(0), y(0), width(0), height(0), originalWidth(0), originalHeight(0), dataSize(0), flags(0), captureTimestamp(0) {}

    [[nodiscard]] QByteArray encode() const; // 附带数据体
    [[nodiscard]] bool decode(const QByteArray& dataBuffer);
};

struct CursorMessage : public IMessageCodec {
    qint32 posX     = 0;    // 服务端屏幕绝对坐标（客户端需映射到视口）
    qint32 posY     = 0;
    qint32 hotX     = 0;
    qint32 hotY     = 0;
    qint32 width    = 0;    // 0×0 = OS 隐藏光标 / 无变化
    qint32 height   = 0;
    QByteArray pixels;      // RGBA 原始像素，size = width*height*4

    CursorMessage() = default;
    CursorMessage(qint32 px, qint32 py, qint32 hx, qint32 hy, qint32 w, qint32 h, const QByteArray& p)
        : posX(px), posY(py), hotX(hx), hotY(hy), width(w), height(h), pixels(p) {}

    QByteArray encode() const override;
    bool decode(const QByteArray& data) override;
};

Q_DECLARE_METATYPE(CursorMessage)

// 剪贴板数据类型
enum class ClipboardDataType : quint8 {
    TEXT = 0x01,    // 文本数据
    IMAGE = 0x02,   // 图片数据（PNG格式）
    FILE_LIST = 0x03    // 文件元数据列表
};

// ── 剪贴板文件传输数据结构 ──

struct ClipboardFileInfo {
    QString fileName;       // 仅文件名，无路径
    quint64 fileSize;       // 字节数
    qint64  modifyTimeMs;   // 最后修改时间（ms since epoch）
    bool    isDirectory;
};

struct ClipboardFileList {
    QVector<ClipboardFileInfo> files;
    quint8 flags = 0;       // bit 0 = dragSource
};
Q_DECLARE_METATYPE(ClipboardFileList)

// 统一的剪贴板消息
struct ClipboardMessage : public IMessageCodec {
    ClipboardDataType dataType;
    QByteArray data;           // 统一的数据存储（文本使用UTF-8编码，图片使用PNG格式）
    quint32 width;             // 图片宽度（仅图片类型时有效）
    quint32 height;            // 图片高度（仅图片类型时有效）

    ClipboardMessage();
    explicit ClipboardMessage(const QString& text);
    ClipboardMessage(const QByteArray& imageData, quint32 w, quint32 h);
    explicit ClipboardMessage(const ClipboardFileList& fileList);

    bool isText() const;
    bool isImage() const;
    QString text() const;
    QByteArray imageData() const;

    // ── FILE_LIST 便捷方法 ──
    bool isFileList() const;
    ClipboardFileList fileList() const;
    void setFileList(const ClipboardFileList& list);

    QByteArray encode() const override;
    bool decode(const QByteArray& dataBuffer) override;
};

Q_DECLARE_METATYPE(ClipboardMessage)

// ── 剪贴板文件请求 ──
struct ClipboardFileRequest : public IMessageCodec {
    quint32 fileIndex = 0;       // 文件在 FILE_LIST 中的索引

    [[nodiscard]] QByteArray encode() const override;
    [[nodiscard]] bool decode(const QByteArray& dataBuffer) override;
};

// ── 剪贴板文件数据块（≤2MB 小文件）──
struct ClipboardFileChunk : public IMessageCodec {
    quint32 fileIndex = 0;
    quint8  flags = 0;          // bit 0 = lastChunk
    QByteArray data;

    [[nodiscard]] QByteArray encode() const override;
    [[nodiscard]] bool decode(const QByteArray& dataBuffer) override;
};

// ── 大文件传输请求 ──
struct FileTransferInit : public IMessageCodec {
    quint32 fileIndex = 0;

    [[nodiscard]] QByteArray encode() const override;
    [[nodiscard]] bool decode(const QByteArray& dataBuffer) override;
};

// ── 大文件传输数据块 ──
struct FileTransferChunk : public IMessageCodec {
    quint32 fileIndex = 0;
    quint32 seq = 0;            // 块序号
    QByteArray data;

    [[nodiscard]] QByteArray encode() const override;
    [[nodiscard]] bool decode(const QByteArray& dataBuffer) override;
};

// ── 大文件传输确认 ──
struct FileTransferAck : public IMessageCodec {
    quint32 fileIndex = 0;
    quint32 ackSeq = 0;         // 已确认的最大 SEQ

    [[nodiscard]] QByteArray encode() const override;
    [[nodiscard]] bool decode(const QByteArray& dataBuffer) override;
};

// ── 大文件传输取消 ──
struct FileTransferCancel : public IMessageCodec {
    quint32 fileIndex = 0;

    [[nodiscard]] QByteArray encode() const override;
    [[nodiscard]] bool decode(const QByteArray& dataBuffer) override;
};

Q_DECLARE_METATYPE(ClipboardFileRequest)
Q_DECLARE_METATYPE(ClipboardFileChunk)
Q_DECLARE_METATYPE(FileTransferInit)
Q_DECLARE_METATYPE(FileTransferChunk)
Q_DECLARE_METATYPE(FileTransferAck)
Q_DECLARE_METATYPE(FileTransferCancel)

// 协议工具类（TLS负责传输层加密，协议层不再加密）
class Protocol {
public:
    // 创建消息
    [[nodiscard]] static QByteArray createMessage(MessageType type, const IMessageCodec& message);

    // 解析消息
    [[nodiscard]] static qsizetype parseMessage(const QByteArray& data, MessageHeader& header, QByteArray& payload);

private:
    // 验证接收数据的完整性（检查数据长度是否完整）
    // 参数：data - 接收缓冲区数据，header - 输出参数，数据完整时填充消息头信息
    // 返回值：-1 表示数据不完整需要等待更多数据，0 表示数据无效，>0 表示完整消息的总长度
    static qsizetype validateReceivedDataIntegrity(const QByteArray& data, MessageHeader& header);

    // 计算校验和
    static quint32 calculateChecksum(const QByteArray& data);
};

