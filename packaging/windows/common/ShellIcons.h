#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>

#include "Manifest.h"

namespace Native {
// AppIcon.rc declares RT_GROUP_ICON 101. Negative locations select a resource ID.
inline constexpr int shortcutIconIndex = -101;
inline constexpr wchar_t shortcutSuffix[] = L"\\UltraDesktop.lnk";

inline wstring displayIcon(const wstring& directory)
{
    return L"\"" + directory + L"\\UltraDesktop.exe\"," + std::to_wstring(shortcutIconIndex);
}

enum class ShortcutChange : LONG {
    None = 0, Created = SHCNE_CREATE, Updated = SHCNE_UPDATEITEM, Removed = SHCNE_DELETE
};

struct ShellImage {
    wstring source;
    int resource;
    UINT flags;
    int slot;
};

struct WindowsShell {
    // Query only local, ordinary files. Never invalidate a shared class icon
    // or follow an icon handler's reference to some other application.
    static std::optional<ShellImage> location(const wstring& path, const wstring& exe)
    {
        using Microsoft::WRL::ComPtr;
        const auto folder = path.substr(0, path.rfind(L'\\'));
        if (path.size() >= MAX_PATH || !InstallPath::validPath(folder) ||
            GetDriveTypeW(path.substr(0, 3).c_str()) != DRIVE_FIXED ||
            InstallPath::walk(folder, [](const wstring& dir, InstallPath::Scope scope) {
                return InstallPath::inspect(dir, scope == InstallPath::Scope::Install ?
                                            InstallPath::Scope::Ancestor : scope, false);
            })) return {};
        const auto file = openFile(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE);
        ComPtr<IShellItem> item;
        ComPtr<IExtractIconW> icon;
        if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item))) ||
            FAILED(item->BindToHandler(nullptr, BHID_SFUIObject, IID_PPV_ARGS(&icon)))) return {};
        wchar_t source[MAX_PATH]{};
        int resource{};
        UINT flags{};
        if (icon->GetIconLocation(GIL_FORSHELL, source, MAX_PATH, &resource, &flags) != S_OK ||
            (flags & GIL_PERCLASS) || !InstallPath::same(source, exe)) return {};
        return ShellImage{source, resource, flags, -1};
    }

    static std::optional<ShellImage> lookup(const wstring& path, const wstring& exe)
    {
        auto image = location(path, exe);
        if (!image) return {};
        SHFILEINFOW info{};
        if (!SHGetFileInfoW(path.c_str(), 0, &info, sizeof(info), SHGFI_SYSICONINDEX) ||
            info.iIcon <= 0) return {};
        image->slot = info.iIcon;
        return image;
    }

    static void update(const ShellImage& image) noexcept
    {
        // Preserve the handler's opaque icon key, even for GIL_NOTFILENAME.
        // It is independent of the image-list slot and the shortcut resource ID.
        SHUpdateImageW(image.source.c_str(), image.resource, image.flags, image.slot);
    }

    static void notify(const wstring& path, ShortcutChange change) noexcept
    {
        SHChangeNotify(static_cast<LONG>(change), SHCNF_PATHW | SHCNF_FLUSHNOWAIT, path.c_str(), nullptr);
    }
};

// Image-list slots belong to the calling Shell session. Never transfer them
// between the elevated worker and the user who launched Setup.
template<class Shell = WindowsShell>
class ShellIconChanges {
    struct Pending {
        wstring path, exe;
        ShortcutChange change;
        std::optional<ShellImage> previous;
    };
    Shell shell;
    std::vector<Pending> pending;

    std::optional<ShellImage> lookup(const wstring& path, const wstring& exe) noexcept
    {
        try { return shell.lookup(path, exe); }
        catch (...) { return {}; } // A cache miss must not affect maintenance.
    }

public:
    explicit ShellIconChanges(Shell backend = {}) : shell(std::move(backend)) {}

    void prepare(const wstring& app, const wstring& service, bool installed, bool removing)
    {
        const auto watch = [&](const wstring& path) {
            const bool present = installed && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
            if (removing && !present) return;
            const auto change = removing ? ShortcutChange::Removed :
                                present ? ShortcutChange::Updated : ShortcutChange::Created;
            pending.push_back({path, path, change, present ? lookup(path, path) : std::nullopt});
        };
        watch(app + L"\\UltraDesktop.exe");
        watch(app + L"\\uninstall.exe");
        watch(service + L"\\UltraDesktopService.exe");
        watch(service + L"\\UltraDesktopAgent.exe");
        watch(service + L"\\uninstall.exe");
    }

    void link(const wstring& folder, const wstring& app, ShortcutChange change)
    {
        if (!folder.empty() && change != ShortcutChange::None)
            pending.push_back({folder + shortcutSuffix, app + L"\\UltraDesktop.exe", change, {}});
    }

    void publish() noexcept
    {
        for (auto& item : pending) {
            // Reinstalling into a previously removed folder can still hit a cached
            // image at the same path. Find its current slot before notifying Explorer.
            if (!item.previous && item.change != ShortcutChange::Removed)
                item.previous = lookup(item.path, item.exe);
            if (item.previous) shell.update(*item.previous);
            shell.notify(item.path, item.change);
        }
        pending.clear();
    }
};
} // namespace Native
