#pragma once

#include <functional>
#include <map>
#include <utility>

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QObject>

#include "common/clipboard/ClipboardManager.h"
#include "core/transfer/FileTransferManager.h"
#include "AgentPacket.h"
#include "LocalProtocol.h"

namespace Unattended {

// 仅由当前控制台用户的 Agent 创建。每个订阅独立维护可请求的文件和传输窗口。
class AgentClipboard {
    struct Session {
        FileTransferManager transfers{QString{}};
        ClipboardFileList offer;
        QVector<QString> paths;
    };
    using Sender = std::function<void(quint64, const QByteArray&)>;
    Sender send;
    ClipboardManager clipboard;
    std::map<quint64, Session> sessions;

    void cancel(quint64 id, quint32 index) {
        FileTransferCancel result;
        result.fileIndex = index;
        send(id, Protocol::createMessage(MessageType::FILE_TRANSFER_CANCEL, result));
    }

    void subscribe(quint64 id) {
        auto [it, inserted] = sessions.try_emplace(id);
        if (!inserted) return;
        auto& files = it->second.transfers;
        QObject::connect(&files, &FileTransferManager::fileChunkReady, &files,
            [this, id](int index, const QByteArray& bytes, quint32 seq, bool last) {
                if (last) {
                    ClipboardFileChunk chunk;
                    chunk.fileIndex = index;
                    chunk.flags = 1;
                    chunk.data = bytes;
                    send(id, Protocol::createMessage(MessageType::CLIPBOARD_FILE_CHUNK, chunk));
                } else {
                    FileTransferChunk chunk;
                    chunk.fileIndex = index;
                    chunk.seq = seq;
                    chunk.data = bytes;
                    send(id, Protocol::createMessage(MessageType::FILE_TRANSFER_CHUNK, chunk));
                }
            });
        QObject::connect(&files, &FileTransferManager::transferError, &files,
            [this, id](int index, const QString&) { cancel(id, index); });
        clipboard.setEnabled(true);
    }

    void publish(const ClipboardMessage& message) {
        const auto packet = Protocol::createMessage(MessageType::CLIPBOARD_DATA, message);
        for (auto& [id, session] : sessions) {
            session.offer = {};
            session.paths.clear();
            if (packet.size() > AgentPacket::MaxSharedSize) continue;
            if (message.isFileList()) {
                session.offer = message.fileList();
                for (int i = 0; i < session.offer.files.size(); ++i)
                    session.paths.append(clipboard.lastFilePath(i));
            }
            send(id, packet);
        }
    }

    static bool matches(const QString& path, const ClipboardFileInfo& entry) {
        // 不接收客户端传来的路径，也不跟随快捷方式、重解析点或网络共享。
        if (entry.isDirectory || path.size() < 4 || !path.at(0).isLetter()
            || path.mid(1, 2) != QStringLiteral(":/") || path.indexOf(':', 2) >= 0) return false;
        const auto native = QDir::toNativeSeparators(path).toStdWString();
        const auto drive = GetDriveTypeW(native.substr(0, 3).c_str());
        if (drive != DRIVE_FIXED && drive != DRIVE_REMOVABLE) return false;
        const DWORD attributes = GetFileAttributesW(native.c_str());
        const QFileInfo file(path);
        return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT)
            && file.isFile() && !file.isSymLink() && file.fileName() == entry.fileName
            && file.canonicalFilePath().compare(path, Qt::CaseInsensitive) == 0
            && file.size() >= 0 && static_cast<quint64>(file.size()) == entry.fileSize
            && file.lastModified().toMSecsSinceEpoch() == entry.modifyTimeMs;
    }

public:
    explicit AgentClipboard(Sender sender) : send(std::move(sender)) {
        QObject::connect(&clipboard, &ClipboardManager::clipboardTextChanged, &clipboard,
            [this](const QString& text) { publish(ClipboardMessage(text)); });
        QObject::connect(&clipboard, &ClipboardManager::clipboardImageChanged, &clipboard,
            [this](const QByteArray& image, quint32 width, quint32 height) {
                publish(ClipboardMessage(image, width, height));
            });
        QObject::connect(&clipboard, &ClipboardManager::clipboardFilesChanged, &clipboard,
            [this](const ClipboardFileList& list) { publish(ClipboardMessage(list)); });
    }

    void checkTimeouts() {
        for (auto& entry : sessions) entry.second.transfers.checkTimeouts();
    }

    void receive(quint64 id, MessageType type, const QByteArray& payload) {
        if (!id) return;
        if (type == MessageType::CLIPBOARD_SUBSCRIBE) {
            if (payload == QByteArray(1, char(1))) subscribe(id);
            else if (payload == QByteArray(1, char(0))) {
                sessions.erase(id);
                if (sessions.empty()) clipboard.setEnabled(false);
            }
            return;
        }
        auto it = sessions.find(id);
        if (it == sessions.end()) return;
        auto& session = it->second;
        if (type == MessageType::CLIPBOARD_DATA) {
            ClipboardMessage message;
            if (!AgentPacket::clipboard(payload, message)) return;
            for (auto& entry : sessions) {
                entry.second.offer = {};
                entry.second.paths.clear();
            }
            if (message.isText()) clipboard.applyRemoteText(message.text());
            else if (message.isImage()) clipboard.applyRemoteImage(message.imageData());
            else clipboard.applyRemoteFiles(message.fileList());
        } else if (type == MessageType::CLIPBOARD_FILE_REQUEST || type == MessageType::FILE_TRANSFER_INIT) {
            ClipboardFileRequest request;
            if (!request.decode(payload)) return;
            const auto index = request.fileIndex;
            if (index >= session.offer.files.size()) { cancel(id, index); return; }
            const auto& entry = session.offer.files.at(index);
            const auto& path = session.paths.at(index);
            const bool large = entry.fileSize > FileTransferManager::kSmallFileThreshold;
            if (large != (type == MessageType::FILE_TRANSFER_INIT)
                || session.transfers.hasTransfer(index) || !matches(path, entry)) {
                cancel(id, index);
                return;
            }
            session.transfers.handleFileRequest(index, session.offer, path);
        } else if (type == MessageType::FILE_TRANSFER_ACK) {
            FileTransferAck ack;
            if (ack.decode(payload) && ack.fileIndex < ProtocolConstants::MaxFileListCount)
                session.transfers.handleAck(ack.fileIndex, ack.ackSeq);
        } else if (type == MessageType::FILE_TRANSFER_CANCEL) {
            FileTransferCancel stop;
            if (stop.decode(payload) && stop.fileIndex < ProtocolConstants::MaxFileListCount)
                session.transfers.cancelTransfer(stop.fileIndex);
        }
    }
};
}
