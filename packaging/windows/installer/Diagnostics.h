#pragma once

#include <charconv>
#include <optional>
#include <string>
#include <string_view>

#include <windows.h>

namespace InstallerDiagnostics {
// SCM service-specific codes (ServiceStartup.h) and the --check-update exit
// codes (ServiceHealth.h) have separate namespaces from Win32 errors.
inline std::wstring startupReason(DWORD code)
{
    switch (code) {
    case 4101: return L"服务注册信息或程序路径与本次部署不符。";
    case 4102: return L"服务无法建立本机通信管道。";
    case 4103: return L"服务无法验证安装事务标记或迁移方式。";
    case 4104: return L"无法核对主程序路径和安装目录标识。";
    case 4105: return L"主程序文件摘要校验失败。";
    case 4106: return L"无法读取原有的无人值守授权记录。";
    case 4107: return L"无法打开或核验服务身份数据目录。";
    case 4108: return L"无法打开或核验旧版 Data\\service 目录。";
    case 4109: return L"无法打开或核验旧服务的 LocalSystem 身份目录。";
    case 4110: return L"找不到需要迁移的旧服务身份文件。请保留原设备身份。";
    case 4111: return L"旧服务身份文件无法访问，或未通过所有者和链接检查。";
    case 4112: return L"旧服务身份文件无法解密或内容无效。";
    case 4113: return L"现有服务身份文件无法访问，或未通过所有者和链接检查。";
    case 4114: return L"现有服务身份文件无法解密或内容无效。";
    case 4115: return L"新旧服务的设备身份冲突，已停止迁移并保留原文件。";
    case 4116: return L"原有授权或迁移要求的服务身份文件缺失。";
    case 4117: return L"无法生成服务设备证书。";
    case 4118: return L"无法写入或复核服务身份文件。";
    case 4119: return L"无人值守服务在初始化或运行期间异常退出。";
    default: return L"无人值守服务返回了未识别的服务专用错误码。";
    }
}

inline std::wstring probeReason(DWORD code)
{
    switch (code) {
    case 2: return L"服务健康检查的参数无效。";
    case 3: return L"健康检查程序的技术版本与安装包不符。";
    case 4: return L"健康检查程序无法与本机服务通信。";
    case 5: return L"服务返回的健康检查响应无效。";
    case 6: return L"运行中的服务技术版本与安装包不符。";
    case 7: return L"服务未在配置的端口上监听。请检查该端口是否被其他程序占用。";
    default: return L"服务健康检查程序异常退出。";
    }
}

inline std::wstring reasonText(std::wstring_view reason, DWORD code = 0)
{
    // Only these local messages can appear in the UI or installer log. Never echo
    // PowerShell errors, command lines or unrecognized diagnostic fields.
    if (reason == L"INVALID_PATH") return L"请填写有效的本地绝对路径，长度不能超过 200 个字符。";
    if (reason == L"UNSUPPORTED_DRIVE") return L"请选择使用 NTFS 或 ReFS 的本地固定磁盘。";
    if (reason == L"NOT_VOLUME_ROOT") return L"此盘符映射到了目录，请使用实际的本地磁盘路径。";
    if (reason == L"PROTECTED_PATH") return L"请为主程序选择独立目录，避开系统、服务、用户和临时目录。";
    if (reason == L"SERVICE_PATH") return L"服务组件的安装位置与系统指定目录不符，已停止操作。";
    if (reason == L"PATH_ALIAS") return L"路径包含短名称或目录别名，请使用完整目录名称。";
    if (reason == L"DEDICATED_PATH") return L"请选择极域桌面专用的独立安装目录。";
    if (reason == L"UNTRUSTED_OWNER") return L"无法确认服务文件或目录的所有者。请核对所示路径的归属。";
    if (reason == L"MISSING_ACL") return L"目录缺少访问控制列表，无法保护程序文件。";
    if (reason == L"UNSAFE_ROOT") return L"磁盘根目录允许非管理员删除子项或更改访问权限，请改选安全的磁盘。";
    if (reason == L"UNSAFE_ANCESTOR") return L"非管理员可以修改父目录或删除受保护的子项，请改选其他目录。";
    if (reason == L"UNSAFE_INSTALL") return L"非管理员可以修改安装目录或程序组件，无法安全安装。";
    if (reason == L"REPARSE_POINT") return L"路径中包含符号链接、目录联接或其他重解析点。";
    if (reason == L"NOT_DIRECTORY") return L"安装路径中的一个目录名已被文件占用。";
    if (reason == L"FOREIGN_DIRECTORY") return L"无法确认此目录归极域桌面管理，请改选新的专用目录。";
    if (reason == L"MISSING_DIRECTORY") return L"找不到需要维护的安装目录或其父目录。";
    if (reason == L"CREATE_DIRECTORY") return L"无法创建受保护的程序目录，请检查磁盘空间和访问权限。";
    if (reason == L"INSPECT_DIRECTORY") return L"无法读取目录属性或访问权限。";
    if (reason == L"TARGET_PATH") return L"安装程序无法设置所选安装目录。";
    if (reason == L"DIRECTORY_CHANGED") return L"校验期间安装路径发生变化，已停止操作。请重新选择目录。";
    if (reason == L"DIRECTORY_PIN") return L"无法在安装期间保护主程序路径。请关闭占用目录的程序，或选择其他目录。";
    if (reason == L"SERVICE_CONFLICT") return L"已有服务、登录组件或授权记录与此安装不匹配。";
    if (reason == L"SERVICE_QUERY") return L"无法向 Windows 服务控制管理器查询服务状态。请查看安装日志。";
    if (reason == L"SERVICE_DELETING") return L"旧服务已标记为删除。请重启电脑后重试。";
    if (reason == L"SERVICE_KEY") return L"服务与注册表记录不一致，或记录含未知项。请先修复原安装。";
    if (reason == L"SERVICE_TYPE") return L"已有服务的账户、类型或状态异常。请先检查原服务配置。";
    if (reason == L"SERVICE_DEPLOYMENT") return L"已有服务属于开发版或其他部署。请先用原部署工具移除。";
    if (reason == L"FRONTEND_MISMATCH") return L"所选目录与已登记的主程序目录不同。请使用原安装目录。";
    if (reason == L"PROVIDER_REGISTRATION") return L"登录预览组件或 COM 注册信息不完整或不匹配。请先修复原安装。";
    if (reason == L"LEGACY_FILES") return L"旧服务目录仍有文件或无法核实。请先检查旧目录。";
    if (reason == L"STALE_GRANT") return L"无法确认能否安全保留原无人值守授权。请先核实授权归属。";
    if (reason == L"REGISTRATION_CHANGED") return L"安装期间服务或登录组件的注册信息已变化。请重新运行安装程序。";
    if (reason == L"SERVICE_CREATE") return L"无法创建无人值守服务。请检查服务管理权限和安装日志。";
    if (reason == L"REGISTRATION_READ") return L"无法读取已有注册信息。请检查注册表访问权限。";
    if (reason == L"SERVICE_VERSION") return L"无法验证已有服务版本，或当前安装包版本过低。";
    if (reason == L"SERVICE_BUSY") return L"服务或登录组件正在使用，或有尚未完成的更新。";
    if (reason == L"SERVICE_STORE") return L"无法确认无人值守服务的专用数据目录，目录可能缺失或含有不明文件。";
    if (reason == L"IDENTITY_INVALID") return L"无法验证服务身份文件。请检查文件是否缺失、损坏、被占用或包含硬链接。";
    if (reason == L"IDENTITY_CHECK") return L"安装程序无法核对服务身份或保存回滚记录。";
    if (reason == L"SERVICE_INIT") return startupReason(code);
    if (reason == L"SERVICE_START") {
        if (code == ERROR_ACCESS_DENIED) return L"Windows 拒绝了服务启动请求。";
        if (code == ERROR_SERVICE_DISABLED) return L"Windows 已禁用无人值守服务。";
        if (code == ERROR_SERVICE_REQUEST_TIMEOUT) return L"服务未及时响应 Windows 的启动请求。";
        if (code == ERROR_PROCESS_ABORTED) return L"服务进程在启动时意外终止。";
        return L"Windows 未能启动无人值守服务。请查看系统事件日志。";
    }
    if (reason == L"SERVICE_START_TIMEOUT") return L"等待无人值守服务进入运行状态超时。";
    if (reason == L"SERVICE_NOT_RUNNING") return L"开始健康检查时，服务已不在运行状态。";
    if (reason == L"SERVICE_PROBE") return probeReason(code);
    if (reason == L"PROBE_LAUNCH") return L"无法启动服务健康检查程序。";
    if (reason == L"PROBE_TIMEOUT") return L"服务健康检查程序未在 3 秒内返回结果。";
    if (reason == L"PROBE_NO_EXIT") return L"无法读取服务健康检查程序的退出码。";
    if (reason == L"PROBE_FAILED") return L"安装程序无法完成服务健康检查。";
    if (reason == L"PACKAGE_MISMATCH") return L"程序或服务组件未通过安装包完整性校验。";
    if (reason == L"TRANSACTION") return L"安装事务状态异常，无法安全继续维护操作。";
    if (reason == L"ROLLBACK_FAILED") return L"恢复原安装状态失败，请检查安装日志。";
    if (reason == L"ACCESS_DENIED") return L"访问被拒绝，请检查相关目录或系统组件的权限。";
    if (reason == L"FILE_IN_USE") return L"文件正被其他进程占用，无法完成操作。";
    if (reason == L"FILESYSTEM") return L"访问文件或目录时发生错误。";
    if (reason == L"ELEVATION") return L"此操作需要管理员权限。";
    if (reason == L"MAINTENANCE_FAILED") return L"安装程序执行失败，请检查安装日志。";
    return L"安装程序未返回可识别的失败原因。";
}

inline bool validPath(std::wstring_view path)
{
    if (path.size() < 3 || path.size() > 512 || path.substr(1, 2) != L":\\"
        || !((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z'))
        || path.find_first_of(L":;|\"*?<>/", 2) != path.npos) return false;
    for (const auto c : path) {
        if (c < 0x20 || (c >= 0x7f && c <= 0x9f) || (c >= 0x2028 && c <= 0x202e)
            || (c >= 0x2066 && c <= 0x2069) || c == 0xfeff) return false;
    }
    if (path.size() == 3) return true;
    for (size_t start = 3;;) {
        const auto end = path.find(L'\\', start);
        const auto name = path.substr(start, end - start);
        if (name.empty() || name.back() == L'.' || name.back() == L' ') return false;
        if (end == path.npos) return true;
        start = end + 1;
    }
}

} // namespace InstallerDiagnostics
