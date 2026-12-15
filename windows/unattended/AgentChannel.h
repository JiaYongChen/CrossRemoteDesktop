#pragma once

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QUuid>
#include <QtCore/QElapsedTimer>

#include "common/network/Protocol.h"
#include "Console.h"

#include <userenv.h>

namespace Unattended {

class AgentChannel {
    Pipe pipe;
    Handle process;
    QByteArray frame;
    DWORD remaining = 0;
    QElapsedTimer lastFrame;
    QElapsedTimer retry;
    DWORD agentPid = 0;
    bool verified = false;

    bool launch(const Target& target) {
        if (retry.isValid() && !retry.hasExpired(2500)) return false;
        retry.start();
        Handle token;
        if (target.state != Console::Unlocked || !WTSQueryUserToken(target.session, &token.value)
            || tokenSid(token.value) != target.sid) return false;
        auto channel = LR"(\\.\pipe\UltraDesktop.Agent.)" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdWString();
        if (!pipe.open(channel.c_str(), L"D:P(A;;GA;;;SY)(A;;GRGW;;;" + target.sid + L")",
                       1024 * 1024)) return false;
        const auto directory = QDir::toNativeSeparators(QCoreApplication::applicationDirPath()).toStdWString();
        const auto file = directory + L"\\UltraDesktopAgent.exe";
        auto command = L"\"" + file + L"\" " + channel;
        STARTUPINFOW start{sizeof(STARTUPINFOW)};
        wchar_t desktop[] = L"winsta0\\default";
        start.lpDesktop = desktop;
        PROCESS_INFORMATION info{};
        LPVOID environment{};
        if (!CreateEnvironmentBlock(&environment, token.value, FALSE)) return false;
        const BOOL ok = CreateProcessAsUserW(token.value, file.c_str(), command.data(),
            nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, environment,
            directory.c_str(), &start, &info);
        DestroyEnvironmentBlock(environment);
        if (!ok) return false;
        process.reset(info.hProcess);
        CloseHandle(info.hThread);
        agentPid = info.dwProcessId;
        lastFrame.start();
        return true;
    }

public:
    void stop() {
        pipe.close();
        process.reset();
        frame.clear();
        remaining = 0;
        verified = false;
        agentPid = 0;
    }
    bool running() const { return static_cast<bool>(process); }

    QByteArray receive(const Target& target) {
        if (!process && !launch(target)) return {};
        if (WaitForSingleObject(process.value, 0) != WAIT_TIMEOUT || lastFrame.hasExpired(5000)) {
            stop();
            return {};
        }
        if (!pipe.ready()) return {};
        if (!verified) {
            ULONG pid{};
            if (!GetNamedPipeClientProcessId(pipe.handle.value, &pid) || pid != agentPid) {
                stop();
                return {};
            }
            verified = true;
        }
        DWORD available{};
        if (!PeekNamedPipe(pipe.handle.value, nullptr, 0, nullptr, &available, nullptr)) {
            stop();
            return {};
        }
        if (!remaining) {
            if (available < sizeof(remaining)) return {};
            if (!transfer(pipe.handle.value, false, &remaining, sizeof(remaining), 100)
                || remaining < 24 || remaining > 25 * 1024 * 1024) {
                stop();
                return {};
            }
            available -= sizeof(remaining);
            frame.clear();
            frame.reserve(remaining);
        }
        if (!available) return {};
        const DWORD read = qMin(remaining, available);
        const auto offset = frame.size();
        frame.resize(offset + read);
        if (!transfer(pipe.handle.value, false, frame.data() + offset, read, 100)) {
            stop();
            return {};
        }
        remaining -= read;
        if (remaining) return {};
        MessageHeader header;
        QByteArray payload;
        ScreenData data;
        if (Protocol::parseMessage(frame, header, payload) != frame.size()
            || header.type != MessageType::SCREEN_DATA || !data.decode(payload)
            || !data.width || !data.height || data.imageData.isEmpty()) {
            stop();
            return {};
        }
        lastFrame.restart();
        return std::move(frame);
    }

    void sendInput(QByteArray packet) {
        if (!verified || packet.isEmpty() || packet.size() > 8192) return;
        DWORD length = static_cast<DWORD>(packet.size());
        packet.prepend(reinterpret_cast<char*>(&length), sizeof(length));
        if (!transfer(pipe.handle.value, true, packet.data(), static_cast<DWORD>(packet.size()), 100))
            stop();
    }
};
}
