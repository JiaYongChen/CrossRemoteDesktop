#pragma once

#include <algorithm>
#include <array>
#include <set>
#include <string>

#include <windows.h>
#include <setupapi.h>

#include "common/Manifest.h"

namespace Native {
inline Bytes resource(HMODULE module, WORD id)
{
    const auto entry = FindResourceExW(module, RT_RCDATA, MAKEINTRESOURCEW(id), 0);
    if (!entry) return {};
    const auto data = LoadResource(module, entry);
    const auto* bytes = data ? static_cast<const BYTE*>(LockResource(data)) : nullptr;
    return bytes ? Bytes(bytes, SizeofResource(module, entry)) : Bytes{};
}

struct Payload {
    Bytes cabinet, list;
    Manifest manifest;

    static Payload load(Bytes cab, Bytes cabHash, Bytes raw, Bytes listHash)
    {
        if (cab.size() < 36 || memcmp(cab.data(), "MSCF", 4) || cabHash.size() != 32
            || listHash.size() != 32 || sha(cab) != hex(cabHash) || sha(raw) != hex(listHash))
            fail(L"内嵌安装文件损坏或缺失，请重新下载。", ERROR_CRC);
        return {cab, raw, Manifest::parse(raw)};
    }
    static Payload load(HMODULE module)
    {
        return load(resource(module, 201), resource(module, 202), resource(module, 203), resource(module, 204));
    }
};

// The CAB sees flat numeric IDs only. Names, final paths and sizes come from
// the independently checked manifest, never from cabinet directory entries.
class Cabinet {
    const Manifest& manifest;
    wstring root;
    std::set<wstring> seen;
    DWORD error{};

    UINT accept(UINT event, UINT_PTR data)
    {
        switch (event) {
        case SPFILENOTIFY_CABINETINFO:
            return NO_ERROR;
        case SPFILENOTIFY_FILEINCABINET: {
            auto& file = *reinterpret_cast<FILE_IN_CABINET_INFO_W*>(data);
            for (const auto& item : manifest.entries) {
                if (item.id != file.NameInCabinet) continue;
                const auto output = root + L"\\" + item.id;
                if (file.FileSize == item.size && output.size() < MAX_PATH && seen.insert(item.id).second
                    && GetFileAttributesW(output.c_str()) == INVALID_FILE_ATTRIBUTES
                    && GetLastError() == ERROR_FILE_NOT_FOUND && !wcscpy_s(file.FullTargetName, output.c_str()))
                    return FILEOP_DOIT;
                break;
            }
            error = ERROR_INVALID_DATA;
            return FILEOP_ABORT;
        }
        case SPFILENOTIFY_FILEEXTRACTED:
            error = reinterpret_cast<FILEPATHS_W*>(data)->Win32Error;
            return error;
        default: // Reject multi-volume cabinets and unexpected operations.
            error = ERROR_INVALID_DATA;
            return FILEOP_ABORT;
        }
    }
    static UINT CALLBACK callback(void* context, UINT event, UINT_PTR data, UINT_PTR)
    {
        auto& self = *static_cast<Cabinet*>(context);
        try { return self.accept(event, data); }
        catch (...) { self.error = ERROR_OUTOFMEMORY; return FILEOP_ABORT; }
    }

public:
    Cabinet(const Manifest& files, const wstring& workspace) : manifest(files), root(workspace) {}
    void extract(Bytes cab)
    {
        const auto path = root + L"\\payload.cab";
        writeAll(openFile(path, GENERIC_WRITE, 0, CREATE_NEW).get(), cab);
        auto held = openFile(path);
        if (!SetupIterateCabinetW(path.c_str(), 0, callback, this) || error || seen.size() != manifest.entries.size())
            fail(L"无法完整解压安装文件。", error ? error : GetLastError());
        for (const auto& item : manifest.entries) item.verify(root + L"\\" + item.id);
    }
};
} // namespace Native
