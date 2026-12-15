#pragma once

#include "LocalProtocol.h"

namespace Unattended {

struct Binding {
    Request data;
    wchar_t sid[192]{};
    bool enabled = false;
    bool suspended = false;
};

// 仅服务进程调用，整条绑定记录作为单个 DPAPI 密文原子更新。
[[nodiscard]] DWORD saveBinding(const Binding& value);
[[nodiscard]] DWORD readBinding(Binding& value);
[[nodiscard]] DWORD deleteBinding();
[[nodiscard]] DWORD verifyAccount(const Request& request, Binding& value);
[[nodiscard]] bool accountMatches(const Binding& value);

}
