#include <string>

#include <windows.h>
#include <msiquery.h>
#include <shlobj.h>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace {
struct Options {
    bool removing{}, existing{}, repair{}, erase{};
    wchar_t path[MAX_PATH]{};
};

bool property(MSIHANDLE session, const wchar_t* name, const wchar_t* expected)
{
    wchar_t text[256]{};
    DWORD count = 256;
    return MsiGetPropertyW(session, name, text, &count) == ERROR_SUCCESS && wcscmp(text, expected) == 0;
}

INT_PTR CALLBACK dialog(HWND window, UINT message, WPARAM event, LPARAM data)
{
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(window, DWLP_USER, data);
        const auto& options = *reinterpret_cast<Options*>(data);
        if (options.removing) {
            CheckDlgButton(window, 105, BST_UNCHECKED);
        } else {
            SendDlgItemMessageW(window, 102, EM_SETLIMITTEXT, 200, 0);
            SetDlgItemTextW(window, 102, options.path);
            if (options.existing) {
                SetWindowTextW(window, options.repair ? L"修复极域桌面" : L"升级极域桌面");
                SetDlgItemTextW(window, 101, L"当前安装目录");
                SetDlgItemTextW(window, 104, L"将沿用当前目录，并保留设备身份、授权和个人数据。");
                SetDlgItemTextW(window, IDOK, options.repair ? L"修复" : L"升级");
                SendDlgItemMessageW(window, 102, EM_SETREADONLY, TRUE, 0);
                EnableWindow(GetDlgItem(window, 103), FALSE);
            }
        }
        return TRUE;
    }
    if (message == WM_CLOSE) { EndDialog(window, IDCANCEL); return TRUE; }
    if (message != WM_COMMAND) return FALSE;
    auto& options = *reinterpret_cast<Options*>(GetWindowLongPtrW(window, DWLP_USER));
    switch (LOWORD(event)) {
    case 103: {
        if (options.existing || options.removing) return TRUE;
        BROWSEINFOW browse{};
        browse.hwndOwner = window;
        browse.lpszTitle = L"选择极域桌面安装目录";
        browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
        if (auto selection = SHBrowseForFolderW(&browse)) {
            wchar_t path[MAX_PATH]{};
            if (SHGetPathFromIDListW(selection, path)) SetDlgItemTextW(window, 102, path);
            CoTaskMemFree(selection);
        }
        return TRUE;
    }
    case IDOK:
        if (options.removing) {
            options.erase = IsDlgButtonChecked(window, 105) == BST_CHECKED;
        } else if (!options.existing) {
            GetDlgItemTextW(window, 102, options.path, MAX_PATH);
            if (wcslen(options.path) < 4 || options.path[1] != L':' || options.path[2] != L'\\'
                || wcspbrk(options.path, L"\"*?<>;|") || wcsstr(options.path, L"..")) {
                MessageBoxW(window, L"请填写有效的本地安装目录。", L"极域桌面", MB_ICONWARNING);
                return TRUE;
            }
        }
        EndDialog(window, IDOK);
        return TRUE;
    case IDCANCEL:
        EndDialog(window, IDCANCEL);
        return TRUE;
    default:
        return FALSE;
    }
}
} // namespace

extern "C" __declspec(dllexport) UINT __stdcall ShowOptions(MSIHANDLE session)
{
    Options options{};
    options.removing = property(session, L"REMOVE", L"ALL");
    options.existing = property(session, L"UDExisting", L"1");
    options.repair = property(session, L"Installed", L"1");
    DWORD count = MAX_PATH;
    if (MsiGetTargetPathW(session, L"INSTALLDIR", options.path, &count) != ERROR_SUCCESS)
        return ERROR_INSTALL_FAILURE;
    const auto hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const auto result = DialogBoxParamW(reinterpret_cast<HMODULE>(&__ImageBase),
        MAKEINTRESOURCEW(options.removing ? 202 : 201), nullptr, dialog,
        reinterpret_cast<LPARAM>(&options));
    if (SUCCEEDED(hr)) CoUninitialize();
    if (result != IDOK) return result == IDCANCEL ? ERROR_INSTALL_USEREXIT : ERROR_INSTALL_FAILURE;
    if (options.removing) return MsiSetPropertyW(session, L"UDERASE", options.erase ? L"1" : L"");
    if (options.repair) return MsiSetPropertyW(session, L"REINSTALL", L"ALL");
    return MsiSetTargetPathW(session, L"INSTALLDIR", options.path);
}
