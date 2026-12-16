#pragma once

#include <cstring>

#include <QtCore/QByteArray>

#include "common/config/ProtocolConstants.h"
#include "common/network/Protocol.h"
#include "core/transfer/FileTransferManager.h"

namespace Unattended::AgentPacket {
// 仅在已核验进程身份的本机管道中使用。0 为公共画面/输入，其他值为服务分配的订阅。
inline constexpr quint32 PrefixSize = sizeof(quint32) + sizeof(quint64);
inline constexpr quint32 MaxSharedSize = ProtocolConstants::MaxClipboardPayloadSize
    + ProtocolConstants::SerializedHeaderSize;
inline constexpr quint32 MaxFrameSize = 25 * 1024 * 1024;
inline constexpr quint32 MaxInputSize = 8192;

inline QByteArray wrap(quint64 subscription, QByteArray packet) {
    const auto length = static_cast<quint32>(packet.size());
    packet.prepend(reinterpret_cast<const char*>(&subscription), sizeof(subscription));
    packet.prepend(reinterpret_cast<const char*>(&length), sizeof(length));
    return packet;
}

inline bool readPrefix(const char* bytes, quint32& length, quint64& subscription, quint32 untaggedMax) {
    std::memcpy(&length, bytes, sizeof(length));
    std::memcpy(&subscription, bytes + sizeof(length), sizeof(subscription));
    return length >= ProtocolConstants::SerializedHeaderSize
        && length <= (subscription ? MaxSharedSize : untaggedMax);
}

inline bool clipboard(const QByteArray& payload, ClipboardMessage& message) {
    if (payload.size() > ProtocolConstants::MaxClipboardPayloadSize || !message.decode(payload)
        || payload.size() != message.data.size() + (message.isImage() ? 13 : 5)) return false;
    if (message.isFileList()) return !message.fileList().files.isEmpty();
    return message.isText() || (message.isImage() && !message.data.isEmpty() && message.width && message.height);
}

// 沿用普通服务的传输方向。文件只能按剪贴板索引从桌面用户进程读取，服务不解析文件路径。
inline bool fromClient(MessageType type, const QByteArray& payload) {
    switch (type) {
    case MessageType::CLIPBOARD_DATA: {
        ClipboardMessage message;
        return clipboard(payload, message);
    }
    case MessageType::CLIPBOARD_FILE_REQUEST: return ClipboardFileRequest{}.decode(payload);
    case MessageType::FILE_TRANSFER_INIT: return FileTransferInit{}.decode(payload);
    case MessageType::FILE_TRANSFER_ACK: return FileTransferAck{}.decode(payload);
    case MessageType::FILE_TRANSFER_CANCEL: return FileTransferCancel{}.decode(payload);
    default: return false;
    }
}
inline bool fromAgent(MessageType type, const QByteArray& payload) {
    switch (type) {
    case MessageType::CLIPBOARD_DATA: {
        ClipboardMessage message;
        return clipboard(payload, message);
    }
    case MessageType::CLIPBOARD_FILE_CHUNK: {
        ClipboardFileChunk chunk;
        return chunk.decode(payload) && chunk.flags == 1
            && static_cast<quint64>(chunk.data.size()) <= FileTransferManager::kSmallFileThreshold;
    }
    case MessageType::FILE_TRANSFER_CHUNK: {
        FileTransferChunk chunk;
        return chunk.decode(payload) && chunk.data.size() <= FileTransferManager::kChunkSize;
    }
    case MessageType::FILE_TRANSFER_CANCEL: return FileTransferCancel{}.decode(payload);
    default: return false;
    }
}
}
