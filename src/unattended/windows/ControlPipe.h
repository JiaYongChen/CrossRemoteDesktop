#pragma once
#include "Console.h"

namespace Unattended {

// 本机交互用户可提交管理请求，服务还须校验控制台会话和调用者令牌。
// 客户端在读完答复后关闭连接，先等待 EOF 再 Disconnect，避免丢失答复。
class ControlPipe {
    Pipe pipe;
    ULONGLONG started{};
    bool replied = false;
public:
    bool start() {
        return pipe.open(Channel, L"D:P(A;;GA;;;SY)(A;;GRGW;;;IU)(A;;GRGW;;;BA)", 16384);
    }
    template<typename Callback>
    void poll(Callback callback) {
        if (!pipe.ready()) {
            if (!pipe.listening) (void)start();
            return;
        }
        if (!started) started = GetTickCount64();
        DWORD bytes{};
        if (!PeekNamedPipe(pipe.handle.value, nullptr, 0, nullptr, &bytes, nullptr)
            || GetTickCount64() - started > 3000 || bytes > sizeof(Request)) {
            DisconnectNamedPipe(pipe.handle.value);
            started = 0;
            replied = false;
            (void)pipe.accept();
            return;
        }
        if (replied || bytes != sizeof(Request)) return;
        Request request;
        const bool valid = transfer(pipe.handle.value, false, &request, sizeof(request), 200)
            && request.version == ProtocolVersion;
        replied = true;
        const auto respond = [&](auto& reply) {
            if (valid) callback(pipe.handle.value, request, reply);
            transfer(pipe.handle.value, true, &reply, sizeof(reply), 200);
        };
        if (valid && request.command == Command::LocalCertificate) {
            CertificateReply reply;
            respond(reply);
        } else {
            Reply reply;
            respond(reply);
        }
    }
};
}
