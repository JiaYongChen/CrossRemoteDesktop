#include "Products.h"
#include <msiquery.h>
#include <sddl.h>
#include <array>
#include <filesystem>
#include <string_view>
#include <vector>

#include "ActionInputs.h"
#include "BuildVersion.h"
#include "UpdateManifest.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace {
using std::wstring;
using namespace Unattended;

UINT fail(MSIHANDLE install, const wchar_t* message)
{
    PMSIHANDLE record = MsiCreateRecord(0);
    MsiRecordSetStringW(record, 0, message);
    MsiProcessMessage(install, INSTALLMESSAGE_ERROR, record);
    return ERROR_INSTALL_FAILURE;
}

wstring get(MSIHANDLE install, const wchar_t* name)
{
    wchar_t value[2048]{};
    DWORD n = static_cast<DWORD>(std::size(value));
    if (MsiGetPropertyW(install, name, value, &n) != ERROR_SUCCESS) throw ERROR_INVALID_DATA;
    return value;
}

wstring wide(std::string_view text)
{
    return {text.begin(), text.end()};
}

wstring guid()
{
    GUID id{};
    wchar_t text[40]{};
    if (CoCreateGuid(&id) != S_OK || !StringFromGUID2(id, text, 40)) throw ERROR_INVALID_DATA;
    wstring result;
    for (const auto ch : text) if (iswxdigit(ch)) result += ch;
    return result;
}

struct ScriptDirectory {
    wstring root;
    std::vector<wstring> files;

    ScriptDirectory()
    {
        wchar_t windows[MAX_PATH]{};
        if (!GetSystemWindowsDirectoryW(windows, MAX_PATH)) throw ERROR_PATH_NOT_FOUND;
        root = wstring(windows) + L"\\Installer\\ud-" + guid();
        SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)", SDDL_REVISION_1,
                &sa.lpSecurityDescriptor, nullptr)) throw ERROR_ACCESS_DENIED;
        const bool created = CreateDirectoryW(root.c_str(), &sa) != FALSE;
        LocalFree(sa.lpSecurityDescriptor);
        if (!created) throw ERROR_ACCESS_DENIED;
    }

    void extract(int id, const wchar_t* name)
    {
        const auto module = reinterpret_cast<HMODULE>(&__ImageBase);
        const auto resource = FindResourceW(module, MAKEINTRESOURCEW(id), RT_RCDATA);
        if (!resource) throw ERROR_RESOURCE_DATA_NOT_FOUND;
        const auto source = LockResource(LoadResource(module, resource));
        const DWORD length = SizeofResource(module, resource);
        if (!source || !length) throw ERROR_RESOURCE_DATA_NOT_FOUND;
        files.push_back(root + L"\\" + name);
        HANDLE output = CreateFileW(files.back().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
        if (output == INVALID_HANDLE_VALUE) throw ERROR_ACCESS_DENIED;
        DWORD written{};
        const bool ok = WriteFile(output, source, length, &written, nullptr) && written == length;
        CloseHandle(output);
        if (!ok) throw ERROR_WRITE_FAULT;
    }

    ~ScriptDirectory()
    {
        for (const auto& file : files) DeleteFileW(file.c_str());
        RemoveDirectoryW(root.c_str());
    }
};

UINT run(MSIHANDLE install, const wchar_t* action)
{
    try {
        const auto data = get(install, L"CustomActionData");
        const auto end = data.find(L'|');
        if (end == wstring::npos || end < 4 || data.find_first_of(L"\"\r\n") != wstring::npos)
            throw ERROR_INVALID_DATA;
        const auto directory = data.substr(0, end);
        const auto transaction = data.substr(end + 1, 32);
        if (transaction.size() != 32 || transaction.find_first_not_of(L"0123456789abcdefABCDEF") != wstring::npos)
            throw ERROR_INVALID_DATA;
        const bool removing = data.at(end + 33) == L'U';
        const bool erase = removing && data.at(end + 34) == L'1';
        const auto sid = data.substr(end + 35);
        if (!sid.starts_with(L"S-1-") || sid.find_first_not_of(L"S0123456789-") != wstring::npos)
            throw ERROR_INVALID_DATA;
        PSID parsed{};
        if (!ConvertStringSidToSidW(sid.c_str(), &parsed)) throw ERROR_INVALID_SID;
        const auto validSid = IsValidSid(parsed);
        LocalFree(parsed);
        if (!validSid) throw ERROR_INVALID_SID;

        ScriptDirectory temp;
        temp.extract(101, L"Maintenance.ps1");
        temp.extract(102, L"ServiceLifecycle.ps1");
        temp.extract(103, L"Manage-Unattended.ps1");
        wchar_t system[MAX_PATH]{};
        if (!GetSystemDirectoryW(system, MAX_PATH)) throw ERROR_PATH_NOT_FOUND;
        const auto exe = wstring(system) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
        auto command = L"\"" + exe + L"\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \""
            + temp.files.front() + L"\" -Action " + action
            + L" -Operation " + (removing ? L"Uninstall" : L"Install")
            + L" -InstallDir \"" + directory + L"\" -Transaction " + transaction
            + L" -UserSid " + sid + (erase ? L" -Erase" : L"")
            + L" -ExpectedVersion " + wide(APP_VERSION_STR)
            + L" -FullVersion " + wide(UD_FULL_VERSION_STR)
            + L" -ReleaseVersion " + wide(UD_RELEASE_VERSION_STR)
            + L" -FrontendHash " + wide(FrontendHash)
            + L" -ProviderHash " + wide(ProviderHash)
            + L" -PackageDigest " + wide(Package::Digest)
            + L" -ProviderContract " + wide(Package::ProviderContract);
        STARTUPINFOW startup{sizeof(STARTUPINFOW)};
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, temp.root.c_str(), &startup, &process)) throw ERROR_ACCESS_DENIED;
        CloseHandle(process.hThread);
        DWORD result = ERROR_INSTALL_FAILURE;
        if (WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0)
            GetExitCodeProcess(process.hProcess, &result);
        CloseHandle(process.hProcess);
        if (result == ERROR_SUCCESS_REBOOT_REQUIRED) {
            MsiSetMode(install, MSIRUNMODE_REBOOTATEND, TRUE);
            return ERROR_SUCCESS;
        }
        if (result != ERROR_SUCCESS) {
            const auto message = wstring(L"极域桌面安装维护失败（") + action + L"，错误码 "
                + std::to_wstring(result) + L"）。请检查安装路径、服务归属、版本及登录组件占用情况。";
            return fail(install, message.c_str());
        }
        return ERROR_SUCCESS;
    } catch (...) {
        return fail(install, L"无法验证或启动安装维护操作。");
    }
}
} // namespace

#define ACTION(name) extern "C" __declspec(dllexport) UINT __stdcall name(MSIHANDLE install)

ACTION(ResolveDirectory)
{
    Products::Registration existing;
    if (!Products::installed(existing)) return fail(install, L"无法唯一核验已有安装，已停止操作。");
    if (existing.product.empty()) return ERROR_SUCCESS;
    const auto path = std::filesystem::path(existing.launcher).parent_path().wstring();
    if (path.empty()) return ERROR_INSTALL_FAILURE;
    if (MsiSetPropertyW(install, L"UDExisting", L"1") != ERROR_SUCCESS) return ERROR_INSTALL_FAILURE;
    return MsiSetPropertyW(install, L"INSTALLDIR", path.c_str());
}

ACTION(Plan)
{
    try {
        auto directory = get(install, L"INSTALLDIR");
        while (!directory.empty() && directory.back() == L'\\') directory.pop_back();
        if (directory.size() < 4 || directory.size() > 200 ||
            directory.find_first_of(L"\";|\r\n") != wstring::npos) throw ERROR_INVALID_NAME;
        const bool removing = get(install, L"REMOVE") == L"ALL";
        // An unattended/basic uninstall always keeps user files.
        const bool erase = removing && get(install, L"UILevel") == L"5" &&
                           get(install, L"UDERASE") == L"1";
        const auto data = directory + L"|" + guid() + (removing ? L"U" : L"I")
            + (erase ? L"1" : L"0") + get(install, L"UserSID");
        for (const auto name : {L"UDPrepare", L"UDApply", L"UDRemove", L"UDRollback",
                                L"UDStopNew", L"UDCommit"}) {
            if (MsiSetPropertyW(install, name, data.c_str()) != ERROR_SUCCESS) throw ERROR_INVALID_DATA;
        }
        return ERROR_SUCCESS;
    } catch (...) {
        return fail(install, L"无效的安装路径或安装参数。");
    }
}

ACTION(Prepare)  { return run(install, L"Prepare"); }
ACTION(Apply)    { return run(install, L"Apply"); }
ACTION(Rollback) { return run(install, L"Rollback"); }
ACTION(StopNew)  { return run(install, L"StopNew"); }
ACTION(Commit)   { return run(install, L"Commit"); }
