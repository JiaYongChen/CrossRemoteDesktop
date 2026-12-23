#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>
#include <bcrypt.h>
#include <objbase.h>

#include "Error.h"
#include "installer/InstallPath.h"

namespace Native {
using std::wstring;
using std::wstring_view;
using Bytes = std::span<const BYTE>;
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;

[[noreturn]] inline void fail(const wstring& what, DWORD code = ERROR_INVALID_DATA)
{
    throw Error{code ? code : ERROR_GEN_FAILURE, what};
}

inline wstring hex(Bytes data)
{
    constexpr wchar_t alphabet[] = L"0123456789abcdef";
    wstring result;
    result.reserve(data.size() * 2);
    for (BYTE c : data) {
        result += alphabet[c >> 4];
        result += alphabet[c & 15];
    }
    return result;
}

inline wstring sha(Bytes bytes)
{
    std::array<BYTE, 32> hash{};
    if (bytes.size() > MAXDWORD || BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
        const_cast<PUCHAR>(bytes.data()), static_cast<ULONG>(bytes.size()), hash.data(), 32))
        fail(L"文件摘要计算失败。");
    return hex(hash);
}

inline wstring nonce()
{
    GUID id{};
    if (FAILED(CoCreateGuid(&id))) fail(L"无法创建安装事务标识。");
    return hex({reinterpret_cast<const BYTE*>(&id), sizeof(id)});
}

inline Handle openFile(const wstring& path, DWORD access = GENERIC_READ, DWORD share = FILE_SHARE_READ,
                       DWORD disposition = OPEN_EXISTING)
{
    HANDLE raw = CreateFileW(path.c_str(), access, share, nullptr, disposition,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (raw == INVALID_HANDLE_VALUE) fail(L"无法打开文件\r\n" + path, GetLastError());
    Handle file(raw, CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(raw) != FILE_TYPE_DISK || !GetFileInformationByHandle(raw, &info)
        || (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        || info.nNumberOfLinks != 1) fail(L"文件不是独立的普通文件\r\n" + path);
    return file;
}

inline void writeAll(HANDLE file, Bytes data)
{
    DWORD n{};
    if (data.size() > MAXDWORD || !WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &n, nullptr)
        || n != data.size()) fail(L"无法完整写入文件。", GetLastError());
}

inline wstring hashFile(HANDLE file, uint64_t length)
{
    LARGE_INTEGER actual{};
    if (!GetFileSizeEx(file, &actual) || actual.QuadPart < 1 || static_cast<uint64_t>(actual.QuadPart) != length
        || length > 512 * 1024 * 1024) fail(L"安装文件大小异常。", ERROR_FILE_INVALID);
    Handle mapping(CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr), CloseHandle);
    if (!mapping) fail(L"无法映射安装文件。", GetLastError());
    std::unique_ptr<const void, decltype(&UnmapViewOfFile)> view(
        MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, 0), UnmapViewOfFile);
    if (!view) fail(L"无法读取安装文件。", GetLastError());
    return sha({static_cast<const BYTE*>(view.get()), static_cast<size_t>(length)});
}

inline bool isHex(wstring_view value, size_t length = 64)
{
    return value.size() == length && value.find_first_not_of(L"0123456789abcdef") == value.npos;
}

inline std::array<unsigned, 4> version(wstring_view value, size_t parts)
{
    std::array<unsigned, 4> result{};
    for (size_t i = 0; i < parts; ++i) {
        const auto dot = value.find(L'.');
        const auto part = value.substr(0, dot);
        if (part.empty() || part.size() > 5 || (part.size() > 1 && part[0] == L'0')
            || part.find_first_not_of(L"0123456789") != part.npos || (dot == value.npos) != (i + 1 == parts))
            fail(L"版本信息无效。");
        for (wchar_t c : part) result.at(i) = result.at(i) * 10 + (c - L'0');
        if (result[i] > 65535) fail(L"版本号超出范围。");
        if (dot != value.npos) value.remove_prefix(dot + 1);
    }
    return result;
}

struct Entry {
    wstring id;
    bool service;
    wstring name;
    DWORD size;
    wstring hash;
    wstring key() const { return (service ? L"S:" : L"A:") + name; }
    void verify(const wstring& path) const
    {
        if (hashFile(openFile(path).get(), size) != hash) fail(L"安装文件校验失败\r\n" + path, ERROR_CRC);
    }
};

inline bool validName(wstring_view name, bool service)
{
    if (name.empty() || name.size() > 80 || name.find_first_not_of(
        L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-\\") != name.npos) return false;
    const auto slash = name.find(L'\\');
    if (slash != name.npos) {
        const auto folder = name.substr(0, slash);
        if (folder != L"platforms" && folder != L"tls" && (service || (folder != L"iconengines"
            && folder != L"imageformats" && folder != L"styles" && folder != L"translations"))) return false;
        name.remove_prefix(slash + 1);
        if (name.find(L'\\') != name.npos) return false;
        if (folder == L"translations") return name == L"zh_CN.qm" || name == L"en_US.qm" || name == L"qtbase_zh_CN.qm";
    } else if (name.ends_with(L".exe")) {
        return service ? (name == L"UltraDesktopService.exe" || name == L"UltraDesktopAgent.exe")
                       : (name == L"UltraDesktop.exe" || name == L"uninstall.exe");
    }
    return name.ends_with(L".dll") && name.front() != L'.' && name.find(L"..") == name.npos
        && InstallPath::validPath(L"C:\\" + wstring(name));
}

struct Manifest {
    wstring release, full, digest, contract;
    std::vector<Entry> entries;
    const Entry& find(bool service, wstring_view name) const
    {
        for (const auto& entry : entries)
            if (entry.service == service && entry.name == name) return entry;
        fail(L"安装清单缺少组件\r\n" + wstring(name));
    }

    static Manifest parse(Bytes raw)
    {
        if (raw.empty() || raw.size() > 65536 || raw.back() != '\n' ||
            std::any_of(raw.begin(), raw.end(), [](BYTE c) { return c != '\n' && (c < 33 || c > 126); }))
            fail(L"安装清单格式无效。");
        const wstring text(raw.begin(), raw.end());
        wstring_view rest(text);
        const auto next = [&rest](wchar_t delimiter) {
            const auto p = rest.find(delimiter);
            if (!p || p == rest.npos || rest.substr(0, p).find_first_of(L"|\n") != rest.npos)
                fail(L"安装清单字段缺失。");
            wstring field(rest.substr(0, p));
            rest.remove_prefix(p + 1);
            return field;
        };
        if (next(L'|') != L"UD1") fail(L"无法识别安装清单。");
        Manifest out{next(L'|'), next(L'|'), next(L'|'), next(L'\n'), {}};
        version(out.release, 3);
        version(out.full, 4);
        if (!isHex(out.digest) || !isHex(out.contract)) fail(L"服务摘要无效。");
        std::set<wstring> keys;
        while (!rest.empty()) {
            const auto id = next(L'|'), area = next(L'|'), name = next(L'|'), size = next(L'|'), hash = next(L'\n');
            const auto number = std::to_wstring(10001 + out.entries.size());
            if (out.entries.size() >= 256 || id != L"F" + number.substr(1) || (area != L"A" && area != L"S")
                || !validName(name, area == L"S") || size.size() > 9 || size.front() == L'0'
                || size.find_first_not_of(L"0123456789") != size.npos || !isHex(hash)) fail(L"安装清单包含无效项目。");
            auto key = area + name;
            CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
            if (!keys.insert(key).second) fail(L"安装清单包含重复路径。");
            out.entries.push_back({id, area == L"S", name, std::stoul(size), hash});
        }
        out.find(false, L"UltraDesktop.exe");
        out.find(false, L"uninstall.exe");
        out.find(true, L"UltraDesktopService.exe");
        out.find(true, L"UltraDesktopAgent.exe");
        out.find(true, L"UltraDesktopCredentialProvider.dll");
        return out;
    }
};
} // namespace Native
