#pragma once

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#include "Manifest.h"
#include "Transaction.h"

namespace Native {
inline bool exists(const wstring& path)
{
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return true;
    const DWORD code = GetLastError();
    if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND) fail(L"无法读取路径\r\n" + path, code);
    return false;
}

inline bool trusted(PSID sid)
{
    if (!sid) return false;
    if (IsWellKnownSid(sid, WinBuiltinAdministratorsSid) || IsWellKnownSid(sid, WinLocalSystemSid)) return true;
    PSID ti{};
    if (!ConvertStringSidToSidW(L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464", &ti)) return false;
    const bool result = EqualSid(sid, ti);
    LocalFree(ti);
    return result;
}

enum class Policy { Desktop, Service, Data, Private, Registration };

// Only for the public machine-wide product and preview registrations.
// A UAC token may use a personal SID as the default owner. Access2 remains
// private and never uses this descriptor.
class PublicRegistrationSecurity {
    std::unique_ptr<void, decltype(&LocalFree)> descriptor{nullptr, LocalFree};
public:
    SECURITY_ATTRIBUTES attributes{};
    PublicRegistrationSecurity()
    {
        PSECURITY_DESCRIPTOR sd{};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"O:BAG:BAD:P(A;;KA;;;SY)(A;;KA;;;BA)(A;;KR;;;BU)", SDDL_REVISION_1, &sd, nullptr))
            fail(L"无法保护应用安装记录。", GetLastError());
        descriptor.reset(sd);
        attributes = {sizeof(SECURITY_ATTRIBUTES), sd, FALSE};
    }
};

inline void checkSecurity(HANDLE handle, const wstring& path, Policy policy)
{
    if (policy == Policy::Desktop) return;
    const bool key = policy == Policy::Registration;
    const bool data = policy == Policy::Data;
    PSECURITY_DESCRIPTOR sd{};
    PSID owner{};
    PACL acl{};
    const auto status = GetSecurityInfo(handle, key ? SE_REGISTRY_KEY : SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | (data ? 0 : DACL_SECURITY_INFORMATION), &owner, nullptr, &acl, nullptr, &sd);
    std::unique_ptr<void, decltype(&LocalFree)> cleanup(sd, LocalFree);
    if (status) fail(L"无法核对受保护的路径\r\n" + path, status);
    if (!trusted(owner) || (data && !IsWellKnownSid(owner, WinBuiltinAdministratorsSid)
                           && !IsWellKnownSid(owner, WinLocalSystemSid)))
        fail(L"无法确认系统组件或身份数据归属\r\n" + path, ERROR_ACCESS_DENIED);
    if (data) return; // Existing identity data does not require a DACL template.
    if (!acl) fail(L"系统组件缺少访问控制列表\r\n" + path);
    const DWORD unsafe = GENERIC_ALL | GENERIC_WRITE | DELETE | WRITE_DAC | WRITE_OWNER |
        (key ? KEY_SET_VALUE | KEY_CREATE_SUB_KEY | KEY_CREATE_LINK :
               FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD);
    for (DWORD i = 0; i < acl->AceCount; ++i) {
        void* item{};
        if (!GetAce(acl, i, &item)) fail(L"无法读取系统组件权限\r\n" + path);
        auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(item);
        if (ace->Header.AceFlags & INHERIT_ONLY_ACE || ace->Header.AceType == ACCESS_DENIED_ACE_TYPE) continue;
        if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE ||
            ((ace->Mask & unsafe) && !trusted(&ace->SidStart))) fail(L"系统组件可被普通账户修改\r\n" + path);
    }
}

inline Handle pinFolder(const wstring& path, Policy policy)
{
    const DWORD access = FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY | (policy == Policy::Desktop ? 0 : READ_CONTROL);
    const auto raw = CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE) fail(L"无法固定目录\r\n" + path, GetLastError());
    Handle held(raw, CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(raw, &info) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) fail(L"目录无效或含有链接\r\n" + path);
    checkSecurity(raw, path, policy);
    return held;
}

inline wstring fileId(HANDLE handle)
{
    FILE_ID_INFO id{};
    if (!GetFileInformationByHandleEx(handle, FileIdInfo, &id, sizeof(id))) fail(L"无法读取目录标识。", GetLastError());
    return hex({reinterpret_cast<const BYTE*>(&id), sizeof(id)});
}

inline void createDirectory(const wstring& path, Policy policy)
{
    PSECURITY_DESCRIPTOR sd{};
    const wchar_t* sddl = policy == Policy::Private || policy == Policy::Data
        ? L"O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)"
        : L"O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;GRGX;;;BU)";
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, nullptr))
        fail(L"无法创建受保护目录。", GetLastError());
    std::unique_ptr<void, decltype(&LocalFree)> cleanup(sd, LocalFree);
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), sd, FALSE};
    if (!CreateDirectoryW(path.c_str(), &attributes)) fail(L"无法创建目录\r\n" + path, GetLastError());
}

class Workspace {
    Handle parent{nullptr, CloseHandle}, held{nullptr, CloseHandle};
    wstring path;
public:
    explicit Workspace(const wstring& base, bool isolated = false)
    {
        parent = pinFolder(base, isolated ? Policy::Desktop : Policy::Service);
        path = base + L"\\UD-" + nonce();
        if (isolated) {
            if (!CreateDirectoryW(path.c_str(), nullptr)) fail(L"无法创建测试目录。", GetLastError());
        } else createDirectory(path, Policy::Private);
        held = pinFolder(path, isolated ? Policy::Desktop : Policy::Private);
    }
    const wstring& root() const { return path; }
    ~Workspace()
    {
        WIN32_FIND_DATAW item{};
        HANDLE search = FindFirstFileW((path + L"\\*").c_str(), &item);
        if (search != INVALID_HANDLE_VALUE) {
            do {
                if (item.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
                const wstring name(item.cFileName);
                if (name == L"payload.cab" || name == L"shortcut.lnk" || (name.size() == 5 && name[0] == L'F'
                    && name.find_first_not_of(L"0123456789", 1) == name.npos))
                    DeleteFileW((path + L"\\" + name).c_str());
            } while (FindNextFileW(search, &item));
            FindClose(search);
        }
        held.reset();
        RemoveDirectoryW(path.c_str());
    }
};

class Directories {
    struct Folder { wstring path; Handle handle; bool created; bool clean; };
    std::vector<Folder> folders;
    bool done = false;
public:
    ~Directories() { if (!done) close(false); }

    HANDLE hold(const wstring& path, Policy protect, bool create = true, bool clean = true)
    {
        for (auto& item : folders)
            if (InstallPath::same(item.path, path)) return item.handle.get();
        const bool missing = !exists(path);
        if (missing && !create) return nullptr;
        if (missing) createDirectory(path, protect);
        auto held = pinFolder(path, protect);
        folders.push_back({path, std::move(held), missing, clean});
        return folders.back().handle.get();
    }
    void parents(const wstring& path, bool create)
    {
        for (auto end = path.find(L'\\', 3); end != path.npos; end = path.find(L'\\', end + 1))
            hold(path.substr(0, end), Policy::Desktop, create, false);
    }
    void close(bool success, bool remove = false)
    {
        for (auto it = folders.rbegin(); it != folders.rend(); ++it) {
            if (it->handle && ((!success && it->created) || (success && remove && it->clean))) {
                // Parents remain pinned. Release our delete-sharing lock,
                // then require the same file ID before removing an empty leaf.
                FILE_ID_INFO before{}, after{};
                if (!GetFileInformationByHandleEx(it->handle.get(), FileIdInfo, &before, sizeof(before))) {
                    it->handle.reset();
                    continue;
                }
                it->handle.reset();
                const auto raw = CreateFileW(it->path.c_str(), DELETE | FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                if (raw != INVALID_HANDLE_VALUE) {
                    FILE_DISPOSITION_INFO info{TRUE};
                    if (GetFileInformationByHandleEx(raw, FileIdInfo, &after, sizeof(after))
                        && !memcmp(&before, &after, sizeof(before)))
                        SetFileInformationByHandle(raw, FileDispositionInfo, &info, sizeof(info));
                    CloseHandle(raw);
                }
            }
            it->handle.reset();
        }
        done = true;
    }
};

// Move installed files aside on the same volume. Rollback never replaces
// an intervening file. No directory tree is recursively removed.
class FileTransaction {
    struct Change {
        wstring path, id;
        Handle backup{nullptr, CloseHandle};
        wstring temporary{};
        Handle detached{nullptr, CloseHandle};
    };
    static bool rename(HANDLE file, const wstring& path)
    {
        const auto bytes = static_cast<DWORD>(path.size() * sizeof(wchar_t));
        std::vector<BYTE> storage(sizeof(FILE_RENAME_INFO) + bytes);
        auto* info = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
        info->FileNameLength = bytes;
        memcpy(info->FileName, path.data(), bytes);
        return SetFileInformationByHandle(file, FileRenameInfo, info, static_cast<DWORD>(storage.size())) != FALSE;
    }
    std::vector<Change> changes;
    bool done = false;
public:
    FileTransaction() = default;
    FileTransaction(const FileTransaction&) = delete;
    ~FileTransaction() { if (!done) rollback(); }

    void replace(const wstring& path, const wstring& source, const Entry* entry, bool owned, bool service)
    {
        const bool present = exists(path);
        if (present && !owned) fail(L"拒绝覆盖不属于本产品的文件\r\n" + path, ERROR_ALREADY_EXISTS);
        if (!present && !entry) return;
        const auto parent = path.substr(0, path.find_last_of(L'\\'));
        changes.push_back({path, {}});
        auto& change = changes.back();
        if (present) {
            auto old = openFile(path, DELETE | FILE_READ_ATTRIBUTES | (service ? READ_CONTROL : 0), FILE_SHARE_READ);
            if (service) checkSecurity(old.get(), path, Policy::Service);
            if (!rename(old.get(), parent + L"\\ud-" + nonce() + L".bak"))
                fail(L"无法备份原文件\r\n" + path, GetLastError());
            change.backup = std::move(old);
        }
        if (!entry) return;
        // Create directly in the destination so service files inherit only
        // its protected ACL. CREATE_NEW prevents following a substituted link.
        auto input = openFile(source);
        auto output = openFile(path, GENERIC_READ | GENERIC_WRITE | (service ? WRITE_OWNER : 0), 0, CREATE_NEW);
        change.id = fileId(output.get());
        if (service) {
            BYTE admins[SECURITY_MAX_SID_SIZE]{};
            DWORD length = sizeof(admins);
            if (!CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admins, &length))
                fail(L"无法获取管理员组标识。", GetLastError());
            const auto status = SetSecurityInfo(output.get(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
                                                admins, nullptr, nullptr, nullptr);
            if (status) fail(L"无法保护新建的服务文件\r\n" + path, status);
        }
        std::array<BYTE, 65536> buffer{};
        DWORD count{};
        for (;;) {
            if (!ReadFile(input.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr))
                fail(L"无法读取安装文件\r\n" + source, GetLastError());
            if (!count) break;
            writeAll(output.get(), {buffer.data(), count});
        }
        if (hashFile(output.get(), entry->size) != entry->hash) fail(L"写入后校验失败\r\n" + path, ERROR_CRC);
        if (service) checkSecurity(output.get(), path, Policy::Service);
    }

    FileRollback rollback() noexcept
    {
        return rollback([](HANDLE file) noexcept -> DWORD {
            FILE_DISPOSITION_INFO discard{TRUE};
            if (SetFileInformationByHandle(file, FileDispositionInfo, &discard, sizeof(discard)))
                return ERROR_SUCCESS;
            const auto error = GetLastError();
            return error ? error : ERROR_GEN_FAILURE;
        }, [](DWORD ms) noexcept { Sleep(ms); });
    }

    FileRollback rollback(auto dispose, auto pause) noexcept
    {
        static_assert(noexcept(dispose(HANDLE{})) && noexcept(pause(DWORD{})));
        FileRollback result;
        for (auto it = changes.rbegin(); it != changes.rend(); ++it) {
            try {
                if (!it->id.empty() && exists(it->path)) {
                    auto replacement = openFile(it->path, DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ);
                    if (fileId(replacement.get()) != it->id) { result.restored = false; continue; }
                    // Delete-on-close can leave the original name occupied while a
                    // shared reader holds the file. Free it first, by verified handle.
                    const auto parent = it->path.substr(0, it->path.find_last_of(L'\\'));
                    it->temporary = parent + L"\\ud-" + nonce() + L".tmp";
                    if (!rename(replacement.get(), it->temporary)) {
                        result.restored = false;
                        continue;
                    }
                    it->detached = std::move(replacement);
                }
                if (it->backup && !rename(it->backup.get(), it->path)) result.restored = false;
            } catch (...) { result.restored = false; }
        }

        // Restore all original names before waiting. Share one delay budget
        // across the whole transaction and never reopen a temporary pathname.
        constexpr std::array<DWORD, 6> delays{0, 20, 50, 100, 200, 300};
        for (size_t attempt = 0; attempt < delays.size(); ++attempt) {
            if (attempt) pause(delays[attempt]);
            bool retry = false;
            for (auto& change : changes) {
                if (!change.detached) continue;
                const DWORD error = dispose(change.detached.get());
                const bool busy = error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION
                    || error == ERROR_USER_MAPPED_FILE || error == ERROR_ACCESS_DENIED || error == ERROR_BUSY;
                if (busy && attempt + 1 < delays.size()) {
                    retry = true;
                    continue;
                }
                if (error) result.leftover(change.temporary, error);
                change.detached.reset();
            }
            if (!retry) break;
        }
        changes.clear();
        done = true;
        return result;
    }

    bool commit() noexcept
    {
        done = true;
        bool restart = false;
        FILE_DISPOSITION_INFO info{TRUE};
        for (const auto& change : changes)
            if (change.backup && !SetFileInformationByHandle(change.backup.get(), FileDispositionInfo,
                                                              &info, sizeof(info))) restart = true;
        changes.clear();
        return restart;
    }
};
} // namespace Native
