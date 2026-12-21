#pragma once

#include <cstddef>

#include <windows.h>

#include <QtCore/QByteArray>
#include <QtCore/QDir>
#include <QtCore/QString>
#include <QtCore/QStringList>

#include "UpdatePolicy.h"

namespace Unattended::ProviderUpdate {

inline constexpr char Provider[] = "UltraDesktopCredentialProvider.dll";
inline constexpr char Pending[] = "UltraDesktopCredentialProvider.dll.pending";
enum class State { Normal, Scheduled, InvalidRecord, MissingStagedFile, DifferentPackage, InvalidQueue };

// PendingFileRenameOperations 由源和目标交替组成，删除操作的目标为空，不能按空字符串截断。
inline bool checkQueue(const QDir& directory, const QString& operations, bool& found) {
    if (operations.isEmpty()) return true;
    if (!operations.endsWith(QChar{})) return false;
    const auto source = QStringLiteral("\\??\\") + QDir::toNativeSeparators(directory.filePath(Pending));
    const auto target = QStringLiteral("\\??\\") + QDir::toNativeSeparators(directory.filePath(Provider));
    const auto fields = operations.split(QChar{});
    for (qsizetype i = 0; i < fields.size(); i += 2) {
        const auto& from = fields[i];
        if (from.isEmpty()) {
            // 仅允许最后的字符串终止符及 REG_MULTI_SZ 终止符。
            return i + 1 == fields.size() || (i + 2 == fields.size() && fields.back().isEmpty());
        }
        if (i + 1 >= fields.size()) return false;
        const auto& to = fields[i + 1];
        const bool replace = to.startsWith('!');
        const auto path = replace ? to.sliced(1) : to;
        if (from.compare(source, Qt::CaseInsensitive) == 0) {
            if (found || !replace || path.compare(target, Qt::CaseInsensitive) != 0) return false;
            found = true;
        } else if (from.compare(target, Qt::CaseInsensitive) == 0
                   || path.compare(source, Qt::CaseInsensitive) == 0
                   || path.compare(target, Qt::CaseInsensitive) == 0) {
            return false;
        }
    }
    return false;
}

inline bool hasReplacement(const QDir& directory, const QString& first, const QString& second = {}) {
    bool found = false;
    return checkQueue(directory, first, found) && checkQueue(directory, second, found) && found;
}

// 仅在待重启文件和登记信息都通过校验后读取系统队列。队列变化或不可读时不推断登记成功。
inline bool readQueue(const wchar_t* value, QString& queue) {
    constexpr auto key = LR"(SYSTEM\CurrentControlSet\Control\Session Manager)";
    DWORD bytes{};
    const auto status = RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_MULTI_SZ, nullptr, nullptr, &bytes);
    if (status == ERROR_FILE_NOT_FOUND) return true;
    if (status != ERROR_SUCCESS || !bytes || bytes > 1024 * 1024 || bytes % sizeof(wchar_t)) return false;
    queue.resize(bytes / sizeof(wchar_t) + 2);
    bytes = static_cast<DWORD>(queue.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_MULTI_SZ, nullptr, queue.data(), &bytes) != ERROR_SUCCESS
        || bytes % sizeof(wchar_t)) return false;
    queue.truncate(bytes / sizeof(wchar_t));
    return true;
}

inline bool registeredReplacement(const QDir& directory) {
    QString first, second;
    return readQueue(L"PendingFileRenameOperations", first)
        && readQueue(L"PendingFileRenameOperations2", second)
        && hasReplacement(directory, first, second);
}

// 三段登记信息为兼容协议摘要、新 DLL 摘要和允许保留的旧 DLL 摘要。
// 重启完成后旧摘要只作历史记录，普通更新仍按整包策略判定。
template<std::size_t Count>
inline State inspect(const QDir& directory, const char* const (&files)[Count], const QByteArray& expected,
                     const QByteArray& contract, const QString& record, auto&& queued) {
    const auto pending = directory.filePath(Pending);
    const auto native = QDir::toNativeSeparators(pending).toStdWString();
    const auto attributes = GetFileAttributesW(native.c_str());
    const bool staged = attributes != INVALID_FILE_ATTRIBUTES;
    if (!staged && GetLastError() != ERROR_FILE_NOT_FOUND) return State::InvalidRecord;
    if (!staged && record.isEmpty()) return State::Normal; // 旧版尚未登记
    const auto fields = record.toLower().split(':');
    if (fields.size() != 2 && fields.size() != 3) return State::InvalidRecord;
    for (const auto& field : fields) {
        const auto hex = field.toLatin1();
        if (hex.size() != 64 || QByteArray::fromHex(hex).toHex() != hex) return State::InvalidRecord;
    }
    if (fields.size() == 2) return staged ? State::InvalidRecord : State::Normal;
    const auto installed = UpdatePolicy::frontendDigest(directory.filePath(Provider)).toHex();
    if (!staged) return installed == fields[1].toLatin1() ? State::Normal : State::MissingStagedFile;
    if (attributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)
        || fields[1] == fields[2] || installed != fields[2].toLatin1()
        || UpdatePolicy::frontendDigest(pending).toHex() != fields[1].toLatin1())
        return State::InvalidRecord;

    // 仅替换清单中的固定登录组件名，按现有严格规则核验所有文件及路径。
    const char* stagedFiles[Count]{};
    bool substituted = false;
    for (std::size_t i = 0; i < Count; ++i) {
        const bool provider = QLatin1StringView(files[i]) == QLatin1StringView(Provider);
        stagedFiles[i] = provider ? Pending : files[i];
        substituted = substituted || provider;
    }
    if (!substituted || fields[0].toLatin1() != contract.toLower() || expected.size() != 64
        || UpdatePolicy::digest(directory, stagedFiles) != expected) return State::DifferentPackage;
    return queued(directory) ? State::Scheduled : State::InvalidQueue;
}

} // namespace Unattended::ProviderUpdate
