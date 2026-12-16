#include "FileTransferManager.h"

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QRegularExpression>

#include "common/logging/LoggingCategories.h"

namespace {
bool safeDownloadName(const QString& name) {
    if (name.isEmpty() || name == QStringLiteral(".") || name == QStringLiteral("..")
        || name.contains(QChar::Null) || name.contains('/') || name.contains('\\')) return false;
#ifdef Q_OS_WIN
    // Windows 设备名即使带扩展名也有特殊含义，冒号还可指向 NTFS 备用数据流。
    static const QRegularExpression reserved(
        QStringLiteral(R"(^(CON|PRN|AUX|NUL|CONIN\$|CONOUT\$|COM[0-9¹²³]|LPT[0-9¹²³]) *($|\.))"),
        QRegularExpression::CaseInsensitiveOption);
    if (name.contains(':') || name.endsWith('.') || name.endsWith(' ')
        || reserved.match(name).hasMatch()) return false;
#endif
    return true;
}
}

FileTransferManager::FileTransferManager(const QString& downloadDir, QObject* parent)
    : QObject(parent)
    , m_downloadDir(downloadDir) {
}

void FileTransferManager::handleFileRequest(int fileIndex, const ClipboardFileList& fileList,
                                            const QString& sourcePath) {
    if (fileIndex < 0 || fileIndex >= static_cast<int>(fileList.files.size())) {
        qCWarning(lcTransfer) << "handleFileRequest - 文件索引越界:" << fileIndex;
        emit transferError(fileIndex, QStringLiteral("文件索引越界"));
        return;
    }

    const ClipboardFileInfo& info = fileList.files.at(fileIndex);
    if (info.isDirectory) {
        qCWarning(lcTransfer) << "handleFileRequest - 暂不支持传输目录:" << info.fileName;
        emit transferError(fileIndex, QStringLiteral("暂不支持传输目录: %1").arg(info.fileName));
        return;
    }

    if (m_transfers.contains(fileIndex)) {
        qCWarning(lcTransfer) << "handleFileRequest - 传输已在进行中:" << fileIndex;
        emit transferError(fileIndex, QStringLiteral("该文件传输已在进行中"));
        return;
    }

    if (info.fileSize <= kSmallFileThreshold) {
        // 小文件：整读 + 单块发送（lastChunk = true）
        QFile file(sourcePath);
        if (!file.open(QIODevice::ReadOnly)) {
            qCWarning(lcTransfer) << "handleFileRequest - 无法打开源文件:" << sourcePath;
            emit transferError(fileIndex, QStringLiteral("无法打开源文件: %1").arg(sourcePath));
            return;
        }
        // 源文件可能在发布清单后变化，按原始大小再多读一个字节即可检测增长。
        const QByteArray data = file.read(static_cast<qint64>(info.fileSize) + 1);
        file.close();

        if (static_cast<quint64>(data.size()) != info.fileSize) {
            qCWarning(lcTransfer) << "handleFileRequest - 源文件大小与元数据不符:"
                                  << info.fileName << "expected" << info.fileSize << "actual" << data.size();
            emit transferError(fileIndex, QStringLiteral("源文件大小与元数据不符: %1").arg(info.fileName));
            return;
        }

        qCDebug(lcTransfer) << "小文件读取完成，单块发送:" << info.fileName << data.size();
        emit fileChunkReady(fileIndex, data, 0, true);
        emit transferComplete(fileIndex, sourcePath);
    } else {
        // 大文件：打开源文件进入分块发送状态机，先填充初始滑动窗口
        auto* file = new QFile(sourcePath, this);
        if (!file->open(QIODevice::ReadOnly)) {
            qCWarning(lcTransfer) << "handleFileRequest - 无法打开源文件:" << sourcePath;
            emit transferError(fileIndex, QStringLiteral("无法打开源文件: %1").arg(sourcePath));
            file->deleteLater();
            return;
        }
        if (file->size() != static_cast<qint64>(info.fileSize)) {
            qCWarning(lcTransfer) << "handleFileRequest - 源文件大小与元数据不符:"
                                  << info.fileName << "expected" << info.fileSize << "actual" << file->size();
            file->close();
            file->deleteLater();
            emit transferError(fileIndex, QStringLiteral("源文件大小与元数据不符: %1").arg(info.fileName));
            return;
        }

        TransferContext ctx;
        ctx.fileInfo = info;
        ctx.sourcePath = sourcePath;
        ctx.fileHandle = file;
        ctx.isActive = true;
        ctx.lastActivityMs = QDateTime::currentMSecsSinceEpoch();
        m_transfers.insert(fileIndex, ctx);

        qCDebug(lcTransfer) << "大文件开始分块发送:" << info.fileName << info.fileSize;
        for (int i = 0; i < kWindowSize; ++i) {
            sendNextChunk(fileIndex);
        }
    }
}

void FileTransferManager::sendNextChunk(int fileIndex) {
    auto it = m_transfers.find(fileIndex);
    if (it == m_transfers.end() || !it.value().isActive || !it.value().fileHandle) return;

    TransferContext& ctx = it.value();
    if (ctx.sendComplete) return;

    QFile* file = ctx.fileHandle;
    const QByteArray data = file->read(static_cast<qint64>(kChunkSize));
    if (data.isEmpty() && !file->atEnd()) {
        // 非 EOF 空读 = 读取失败
        qCCritical(lcTransfer) << "sendNextChunk - 读取源文件失败:" << ctx.sourcePath;
        const QString srcPath = ctx.sourcePath;
        file->close();
        file->deleteLater();
        ctx.fileHandle = nullptr;
        m_transfers.erase(it);
        emit transferError(fileIndex, QStringLiteral("读取源文件失败: %1").arg(srcPath));
        return;
    }

    const quint32 seq = static_cast<quint32>(ctx.currentSeq++);
    ctx.bytesTransferred += static_cast<quint64>(data.size());
    emit fileChunkReady(fileIndex, data, seq, false);  // 大文件通道无 lastChunk 标志
    emit transferProgress(fileIndex, ctx.bytesTransferred, ctx.fileInfo.fileSize);

    if (file->atEnd()) {
        // 文件已全部读出：保留上下文，待最终 ACK 清空窗口后由 handleAck 收尾
        ctx.sendComplete = true;
        file->close();
        file->deleteLater();
        ctx.fileHandle = nullptr;
    }
}

// 已知限制：大文件通道无超时机制。
// 源文件在打开校验后被截断变小 → 接收侧字节数永不达 fileSize，上下文永久悬挂。
// 对端消失不回 ACK → 发送窗口停滞。超时需由 FileTransferAckTimeoutMs 定时器兜底（待实现）。

void FileTransferManager::handleAck(int fileIndex, quint32 ackSeq) {
    auto it = m_transfers.find(fileIndex);
    if (it == m_transfers.end()) return;

    TransferContext& ctx = it.value();
    if (!ctx.isActive) return;

    // 拒绝超出已发范围的 ACK（异常/恶意 ACK 不会让 inflight 变负导致流控失效）
    if (static_cast<int>(ackSeq) >= ctx.currentSeq) return;
    if (static_cast<int>(ackSeq) <= ctx.lastAckedSeq) return;  // 过期 ACK 忽略

    ctx.lastAckedSeq = static_cast<int>(ackSeq);
    ctx.lastActivityMs = QDateTime::currentMSecsSinceEpoch();

    // 窗口推进：补发至窗口满或文件读完
    if (!ctx.sendComplete) {
        const int inflight = ctx.currentSeq - (ctx.lastAckedSeq + 1);
        for (int i = inflight; i < kWindowSize; ++i) {
            sendNextChunk(fileIndex);
            // sendNextChunk 同步发射信号可递归调用本方法并清除上下文 → 迭代器失效，必须重新查找
            it = m_transfers.find(fileIndex);
            if (it == m_transfers.end()) return;
            if (it.value().sendComplete) break;
        }
    }

    // 重新查找：递归路径可能已清除上下文
    it = m_transfers.find(fileIndex);
    if (it == m_transfers.end()) return;

    // 发送完成且所有块已确认 → 传输结束
    if (it.value().sendComplete && it.value().currentSeq - (it.value().lastAckedSeq + 1) <= 0) {
        const QString sourcePath = it.value().sourcePath;
        m_transfers.erase(it);
        qCInfo(lcTransfer) << "大文件分块发送完成:" << sourcePath;
        emit transferComplete(fileIndex, sourcePath);
    }
}

void FileTransferManager::requestRemoteFile(int fileIndex, const ClipboardFileList& fileList) {
    if (fileIndex < 0 || fileIndex >= static_cast<int>(fileList.files.size())) {
        qCWarning(lcTransfer) << "requestRemoteFile - 文件索引越界:" << fileIndex;
        emit transferError(fileIndex, QStringLiteral("文件索引越界"));
        return;
    }

    const ClipboardFileInfo& info = fileList.files.at(fileIndex);

    // 文件名消毒：拒绝路径分隔符和目录穿越，仅允许裸文件名
    if (!safeDownloadName(info.fileName)) {
        qCWarning(lcTransfer) << "requestRemoteFile - 文件名包含非法字符:" << info.fileName;
        emit transferError(fileIndex, QStringLiteral("文件名包含非法字符: %1").arg(info.fileName));
        return;
    }

    if (info.isDirectory) {
        qCWarning(lcTransfer) << "requestRemoteFile - 暂不支持接收目录:" << info.fileName;
        emit transferError(fileIndex, QStringLiteral("暂不支持接收目录: %1").arg(info.fileName));
        return;
    }

    if (m_transfers.contains(fileIndex)) {
        qCWarning(lcTransfer) << "requestRemoteFile - 传输已在进行中:" << fileIndex;
        emit transferError(fileIndex, QStringLiteral("该文件传输已在进行中"));
        return;
    }

    const QString destPath = resolveCollision(m_downloadDir, info.fileName);
    QFile* file = new QFile(destPath, this);
    if (!file->open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        qCWarning(lcTransfer) << "requestRemoteFile - 无法创建目标文件:" << destPath;
        emit transferError(fileIndex, QStringLiteral("无法创建目标文件: %1").arg(destPath));
        file->deleteLater();
        return;
    }

    TransferContext ctx;
    ctx.fileInfo = info;
    ctx.destPath = destPath;
    ctx.fileHandle = file;
    ctx.isActive = true;
    ctx.isIncoming = true;
    ctx.lastActivityMs = QDateTime::currentMSecsSinceEpoch();
    m_transfers.insert(fileIndex, ctx);

    qCDebug(lcTransfer) << "开始接收远端文件:" << info.fileName << "→" << destPath;
}

void FileTransferManager::handleIncomingChunk(int fileIndex, const QByteArray& chunk, bool lastChunk,
                                              quint32 seq) {
    auto it = m_transfers.find(fileIndex);
    if (it == m_transfers.end()) {
        qCWarning(lcTransfer) << "handleIncomingChunk - 未找到进行中的传输:" << fileIndex;
        emit transferError(fileIndex, QStringLiteral("未找到进行中的传输"));
        return;
    }

    TransferContext& ctx = it.value();
    if (!ctx.isIncoming) {
        qCWarning(lcTransfer) << "handleIncomingChunk - 拒绝入站块命中发送侧上下文:"
                              << fileIndex;
        return;
    }
    // 已完成（截断/精确匹配后）：上下文保留以排空发送方残余块，静默 ACK 不写入
    if (!ctx.isActive) {
        emit fileChunkAckNeeded(fileIndex, seq);
        return;
    }
    if (!ctx.fileHandle || !ctx.fileHandle->isOpen()) {
        qCWarning(lcTransfer) << "handleIncomingChunk - 目标文件未打开:" << ctx.destPath;
        emit transferError(fileIndex, QStringLiteral("目标文件未打开: %1").arg(ctx.destPath));
        return;
    }

    const qint64 written = ctx.fileHandle->write(chunk);
    if (written != chunk.size()) {
        qCCritical(lcTransfer) << "handleIncomingChunk - 写入失败:" << ctx.destPath;
        const QString destPath = ctx.destPath;
        ctx.fileHandle->close();
        ctx.fileHandle->deleteLater();
        ctx.fileHandle = nullptr;
        QFile::remove(destPath);
        m_transfers.erase(it);
        emit transferError(fileIndex, QStringLiteral("写入失败: %1").arg(destPath));
        return;
    }

    ctx.bytesTransferred += static_cast<quint64>(chunk.size());
    ctx.lastActivityMs = QDateTime::currentMSecsSinceEpoch();
    emit transferProgress(fileIndex, ctx.bytesTransferred, ctx.fileInfo.fileSize);

    // 大文件通道无 lastChunk 标志：以接收字节数达到元数据大小判定完成
    const bool transferDone = lastChunk || ctx.bytesTransferred >= ctx.fileInfo.fileSize;
    if (transferDone) {
        ctx.fileHandle->close();
        ctx.fileHandle->deleteLater();
        ctx.fileHandle = nullptr;

        const QString savedPath = ctx.destPath;
        const bool sizeOk = (ctx.bytesTransferred == ctx.fileInfo.fileSize);

        if (sizeOk || ctx.bytesTransferred > ctx.fileInfo.fileSize) {
            if (ctx.bytesTransferred > ctx.fileInfo.fileSize) {
                qCWarning(lcTransfer) << "接收数据超过元数据大小（源文件增长），截断:"
                                      << savedPath << "expected" << ctx.fileInfo.fileSize
                                      << "got" << ctx.bytesTransferred;
                QFile(savedPath).resize(ctx.fileInfo.fileSize);
            }
            // 回调可立即开始下一份清单，发信号后不能再访问原上下文。
            ctx.isActive = false;
            if (!lastChunk)
                emit fileChunkAckNeeded(fileIndex, seq);
            qCInfo(lcTransfer) << "文件接收完成:" << savedPath;
            emit transferComplete(fileIndex, savedPath);
        } else {
            qCWarning(lcTransfer) << "接收不完整（数据不足），删除:" << savedPath;
            QFile::remove(savedPath);
            m_transfers.erase(it);
            emit transferError(fileIndex, QStringLiteral("接收不完整: %1").arg(savedPath));
        }
    } else {
        // 常规块：立即回发 ACK 推进发送方滑动窗口
        emit fileChunkAckNeeded(fileIndex, seq);
    }
}

void FileTransferManager::cancelTransfer(int fileIndex) {
    auto it = m_transfers.find(fileIndex);
    if (it == m_transfers.end()) {
        qCDebug(lcTransfer) << "cancelTransfer - 无进行中的传输:" << fileIndex;
        return;
    }

    TransferContext& ctx = it.value();
    if (ctx.fileHandle) {
        ctx.fileHandle->close();
        ctx.fileHandle->deleteLater();
        ctx.fileHandle = nullptr;
    }
    // 已完成传输（上下文保留排空残余块）不删除已保存文件
    if (!ctx.isActive) {
        m_transfers.erase(it);
        return;
    }
    if (!ctx.destPath.isEmpty()) {
        QFile::remove(ctx.destPath);
    }
    m_transfers.erase(it);

    qCInfo(lcTransfer) << "传输已取消并清理:" << fileIndex;
    emit transferError(fileIndex, QStringLiteral("传输已取消"));
}

void FileTransferManager::releaseCompletedDownloads() {
    m_transfers.removeIf([](const auto& it) {
        return it.value().isIncoming && !it.value().isActive;
    });
}

void FileTransferManager::cancelAllTransfers() {
    const QList<int> keys = m_transfers.keys();
    for (int key : keys) {
        cancelTransfer(key);
    }
}

void FileTransferManager::checkTimeouts() {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QList<int> timedOut;
    for (auto it = m_transfers.begin(); it != m_transfers.end(); ++it) {
        if (it.value().lastActivityMs > 0
            && now - it.value().lastActivityMs > kTransferTimeoutMs) {
            timedOut.append(it.key());
        }
    }
    for (int idx : timedOut) {
        qCWarning(lcTransfer) << "传输超时, 自动取消: fileIndex=" << idx;
        cancelTransfer(idx);
    }
}

void FileTransferManager::setDownloadDirectory(const QString& path) {
    m_downloadDir = path;
}

QString FileTransferManager::downloadDirectory() const {
    return m_downloadDir;
}

QString FileTransferManager::resolveCollision(const QString& dir, const QString& fileName) const {
    const QFileInfo fi(fileName);
    const QString baseName = fi.completeBaseName();
    const QString suffix = fi.suffix();

    const auto join = [&dir](const QString& name) {
        return dir + QDir::separator() + name;
    };

    QString path = join(fileName);
    if (!QFile::exists(path)) return path;

    for (int i = 1; i <= 999; ++i) {
        const QString numberedName = suffix.isEmpty()
            ? QStringLiteral("%1 (%2)").arg(baseName).arg(i)
            : QStringLiteral("%1 (%2).%3").arg(baseName).arg(i).arg(suffix);
        path = join(numberedName);
        if (!QFile::exists(path)) return path;
    }
    // 兜底：1..999 全部冲突 → 用毫秒时间戳后缀避免覆盖已有文件
    const QString tsName = suffix.isEmpty()
        ? QStringLiteral("%1_%2").arg(baseName).arg(QDateTime::currentMSecsSinceEpoch())
        : QStringLiteral("%1_%2.%3").arg(baseName).arg(QDateTime::currentMSecsSinceEpoch()).arg(suffix);
    return join(tsName);
}
