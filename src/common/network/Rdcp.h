#pragma once

#include <QtCore/QString>
#include <QtCore/QtGlobal>

#include "AppVersion.h"

// 远程握手的兼容性约定。独立于产品版本、Windows 本地管道和安装包校验。
namespace Rdcp {

// 历史帧头曾使用 v3。新版只在 TLS 内的版本交换载荷中协商，不回退旧格式。
inline constexpr quint16 Version = 4;
inline constexpr quint32 OfferMagic = 0x50434452; // 小端字节 "RDCP"
inline constexpr AppVersion MinimumSafeApp{5, 0, 0};

inline constexpr quint32 MutualProof = 1u << 0;
inline constexpr quint32 AccessIntent = 1u << 1;
inline constexpr quint32 DesktopState = 1u << 2;
inline constexpr quint32 Clipboard = 1u << 3; // 包括剪贴板文件和分块传输
inline constexpr quint32 WindowsLogin = 1u << 4;
inline constexpr quint32 EncodePrefs = 1u << 5;
inline constexpr quint32 NativeSignIn = 1u << 6; // 只读系统登录窗口及撤销当前登录挑战
inline constexpr quint32 RdpRecovery = 1u << 7; // 恢复已断开的 Windows RDP 会话
inline constexpr quint32 Required = MutualProof | AccessIntent;
inline constexpr quint32 ClientCapabilities = Required | DesktopState | Clipboard | EncodePrefs
#ifdef Q_OS_WIN
    | WindowsLogin | NativeSignIn | RdpRecovery
#endif
    ;

struct Offer {
    quint16 version = Version;
    quint32 supported = ClientCapabilities;
    quint32 required = Required;
};

[[nodiscard]] constexpr Offer serverOffer() {
    return {Version, Required | Clipboard | EncodePrefs, Required};
}

[[nodiscard]] constexpr Offer serviceOffer() {
    return {Version, Required | DesktopState | Clipboard | WindowsLogin | NativeSignIn | RdpRecovery,
            Required | DesktopState};
}

enum class Status : quint8 {
    Ok = 0,
    Malformed = 1,
    Incompatible = 2,
    MissingCapability = 3,
    UnsafeVersion = 4
};

// 双方都用自己的编译期约束验证对方声明，失败时不保留上次协商结果。
// 版本和能力只用于决定是否继续认证，不赋予访问、控制或登录权限。
[[nodiscard]] inline Status negotiate(const QString& peerApp, const Offer& peer,
                                      const QString& localApp, const Offer& local, quint32& negotiated) {
    negotiated = 0;
    const auto remote = AppVersion::parse(peerApp);
    const auto current = AppVersion::parse(localApp);
    if (!remote || !current) return Status::Malformed;
    if (peer.version != Version || local.version != Version) return Status::Incompatible;
    if (*remote < MinimumSafeApp || *current < MinimumSafeApp) return Status::UnsafeVersion;

    // 先移除依赖不完整的可选能力，再检查双方的必需项，禁止强制能力被静默降级。
    quint32 common = local.supported & peer.supported;
    if ((common & (WindowsLogin | DesktopState)) != (WindowsLogin | DesktopState))
        common &= ~NativeSignIn;
    if (!(common & NativeSignIn)) common &= ~RdpRecovery;
    const quint32 required = Required | local.required | peer.required;
    if ((common & required) != required || (peer.required & Required) != Required
        || (local.required & Required) != Required) return Status::MissingCapability;
    negotiated = common;
    return Status::Ok;
}

} // namespace Rdcp
