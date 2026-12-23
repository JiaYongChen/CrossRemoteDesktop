#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <type_traits>

#include <windows.h>

#include "Manifest.h"

namespace Native::Pending {
namespace Detail {

inline void validatePath(const wstring& provider, const wstring& root)
{
    if (root.empty() || !InstallPath::same(provider, root + L"\\UltraDesktopCredentialProvider.dll"))
        fail(L"登录预览组件不在正式服务目录中。", ERROR_INVALID_NAME);
}

// Preserve embedded empty strings. A delete is a pair with a blank target,
// including when other pending file operations follow it in the same value.
inline wstring readValue(const wchar_t* name, auto& query)
{
    DWORD bytes{}, type{};
    auto status = query(name, &type, nullptr, &bytes);
    if (status == ERROR_FILE_NOT_FOUND) return {};
    if (status) fail(L"无法读取系统重启文件队列。", status);
    if (type != REG_MULTI_SZ || !bytes || bytes > 1024 * 1024 || bytes % sizeof(wchar_t))
        fail(L"系统重启文件队列格式无效。");
    wstring data(bytes / sizeof(wchar_t), L'\0');
    const auto expected = bytes;
    status = query(name, &type, data.data(), &bytes);
    if (status) fail(L"无法读取系统重启文件队列。", status);
    if (type != REG_MULTI_SZ || bytes != expected)
        fail(L"读取时系统重启文件队列已变化。", ERROR_BUSY);
    return data;
}

inline bool touches(wstring_view path, const wstring& provider, const wstring& staged)
{
    while (path.starts_with(L'!')) path.remove_prefix(1);
    if (path.starts_with(L"\\??\\") || path.starts_with(L"\\\\?\\")) path.remove_prefix(4);
    return InstallPath::same(path, provider) || InstallPath::same(path, staged);
}

inline void verify(const wstring& provider, bool scheduled, auto& query)
{
    const auto staged = provider + L".pending";
    const auto source = L"\\??\\" + staged;
    const auto target = L"!\\??\\" + provider;
    bool found = false;
    for (const auto* name : {L"PendingFileRenameOperations", L"PendingFileRenameOperations2"}) {
        const auto data = readValue(name, query);
        wstring_view rest(data);
        if (rest.size() <= 2 && rest.find_first_not_of(L'\0') == rest.npos) continue;
        const auto take = [&rest] {
            const auto end = rest.find(L'\0');
            if (end == rest.npos) fail(L"系统重启文件队列不完整。");
            const auto field = rest.substr(0, end);
            rest.remove_prefix(end + 1);
            return field;
        };
        while (!rest.empty()) {
            const auto from = take();
            if (from.empty()) {
                if (!rest.empty()) fail(L"系统重启文件队列中存在空源路径。");
                break;
            }
            const auto to = take();
            if (!touches(from, provider, staged) && !touches(to, provider, staged)) continue;
            // Only a unique native replace operation counts as confirmation.
            if (!scheduled || found || !InstallPath::same(from, source) || !InstallPath::same(to, target))
                fail(L"登录预览组件已有冲突的重启操作，请重启后重试。\r\n" + provider, ERROR_BUSY);
            found = true;
        }
    }
    if (scheduled && !found) fail(L"未能确认登录预览组件的重启替换操作。\r\n" + provider);
}

inline void enqueue(const wstring& provider, auto& query, auto move)
{
    // A different installer could have queued work since the pre-stop check.
    verify(provider, false, query);
    const auto error = move(provider + L".pending", provider,
                            MOVEFILE_DELAY_UNTIL_REBOOT | MOVEFILE_REPLACE_EXISTING);
    if (error) fail(L"无法安排重启替换登录预览组件。\r\n" + provider, error);
    // Never rewrite the shared registry queue to undo a failed verification.
    verify(provider, true, query);
}

class Registry {
    std::unique_ptr<std::remove_pointer_t<HKEY>, decltype(&RegCloseKey)> key{nullptr, RegCloseKey};
public:
    Registry()
    {
        HKEY raw{};
        const auto status = RegOpenKeyExW(HKEY_LOCAL_MACHINE,
            LR"(SYSTEM\CurrentControlSet\Control\Session Manager)", 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &raw);
        if (status) fail(L"无法打开系统重启文件队列。", status);
        key.reset(raw);
    }
    LSTATUS operator()(const wchar_t* name, DWORD* type, void* data, DWORD* bytes) const
    {
        // Read exact bytes, without adding terminators to a truncated pair.
        return RegQueryValueExW(key.get(), name, nullptr, type, static_cast<BYTE*>(data), bytes);
    }
};
} // namespace Detail

inline void ensureClear(const std::wstring& provider)
{
    Detail::validatePath(provider, InstallPath::serviceRoot());
    const Detail::Registry registry;
    Detail::verify(provider, false, registry);
}

inline void schedule(const std::wstring& provider)
{
    Detail::validatePath(provider, InstallPath::serviceRoot());
    const Detail::Registry registry;
    Detail::enqueue(provider, registry, [](const wstring& from, const wstring& to, DWORD flags) -> DWORD {
        if (MoveFileExW(from.c_str(), to.c_str(), flags)) return ERROR_SUCCESS;
        const auto code = GetLastError();
        return code ? code : ERROR_GEN_FAILURE;
    });
}
} // namespace Native::Pending
