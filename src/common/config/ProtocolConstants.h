#pragma once

#include <QtCore/QtGlobal>

namespace ProtocolConstants {

// ---- 协议标识 ----
inline constexpr quint32 ProtocolMagic     = 0x52444350;   // "RDCP"
inline constexpr quint32 SerializedHeaderSize{4 * sizeof(quint32) + sizeof(quint64)}; // 24 bytes, brace init prevents narrowing

// 仅标识请求意图。两端都必须独立验证当前环回连接的本机身份。
inline constexpr char SelfClientName[] = "UltraDesktop Self";

// ---- 消息字段长度上限 ----
inline constexpr quint32 MaxAppVersionLength     = 32;  // 版本字符串线上长度上限
inline constexpr quint32 MaxUsernameLength       = 256; // 用户名长度上限（UTF-8 字节数）
inline constexpr quint32 MaxPasswordHashLength   = 512; // 密码哈希长度上限
inline constexpr quint32 MaxSessionIdLength      = 512; // 会话 ID 长度上限
inline constexpr quint32 MaxHostnameLength       = 1024; // 主机名长度上限（UTF-8 字节数）
inline constexpr quint32 MaxTextLength           = 64 * 1024; // 文本剪贴板长度上限（UTF-8 字节数）
inline constexpr quint32 MaxGenericStringLength  = 4096; // 通用字符串长度上限（UTF-8 字节数）
inline constexpr quint32 MaxClipboardPayloadSize = 10 * 1024 * 1024;  // 剪贴板消息载荷上限 10MB

// ---- 文件传输 ----
inline constexpr quint32 MaxFileListCount         = 100;            // 单次文件列表条目上限
// FileTransferChunkSize/WindowSize 实现在 FileTransferManager（kChunkSize/kWindowSize），
// FileTransferAckTimeoutMs 尚未实现超时机制

} // namespace ProtocolConstants
