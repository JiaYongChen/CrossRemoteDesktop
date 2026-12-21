#pragma once

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QQueue>
#include <QtCore/QUuid>
#include <QtCore/QElapsedTimer>

#include "common/network/Protocol.h"
#include "AgentPacket.h"
#include "Console.h"

#include <userenv.h>

namespace Unattended {

class AgentChannel {
    Pipe pipe;
    Handle process;
    QByteArray frame;
    quint32 remaining = 0;
    quint64 recipient = 0;
    Handle writeEvent{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    OVERLAPPED writeOp{};
    QQueue<QByteArray> outgoing;
    qsizetype queued = 0;
    bool writing = false;

    // 读写独立推进。同步写大图片可能与 Agent 同时写入的画面互相等待。
    void flush() {
        while (!outgoing.isEmpty()) {
            DWORD actual{};
            if (writing) {
                if (!GetOverlappedResult(pipe.handle.value, &writeOp, &actual, FALSE)) {
                    if (GetLastError() == ERROR_IO_INCOMPLETE) return;
                    stop();
                    return;
                }
                writing = false;
            } else {
                writeOp = {};
                writeOp.hEvent = writeEvent.value;
                ResetEvent(writeEvent.value);
                const auto& packet = outgoing.constFirst();
                if (!WriteFile(pipe.handle.value, packet.constData(), static_cast<DWORD>(packet.size()),
                               &actual, &writeOp)) {
                    if (GetLastError() == ERROR_IO_PENDING) writing = true;
                    else stop();
                    return;
                }
            }
            if (actual != outgoing.constFirst().size()) { stop(); return; }
            queued -= outgoing.dequeue().size();
        }
    }
    QElapsedTimer lastFrame;
    QElapsedTimer retry;
    DWORD agentPid = 0;
    bool verified = false;

    bool launch(const Target& target) {
        if (retry.isValid() && !retry.hasExpired(2500)) return false;
        retry.start();
        Handle token;
        if (!writeEvent || !target.isUnlockedConsole() || !WTSQueryUserToken(target.session, &token.value)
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
    ~AgentChannel() { stop(); }
    void stop() {
        if (writing) {
            CancelIoEx(pipe.handle.value, &writeOp);
            DWORD ignored{};
            GetOverlappedResult(pipe.handle.value, &writeOp, &ignored, TRUE);
            writing = false;
        }
        outgoing.clear();
        queued = 0;
        pipe.close();
        process.reset();
        frame.clear();
        remaining = 0;
        verified = false;
        agentPid = 0;
    }
    bool running() const { return static_cast<bool>(process); }

    QByteArray receive(const Target& target, quint64& subscription) {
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
        flush();
        if (!verified) return {};
        DWORD available{};
        if (!PeekNamedPipe(pipe.handle.value, nullptr, 0, nullptr, &available, nullptr)) {
            stop();
            return {};
        }
        if (!remaining) {
            char prefix[AgentPacket::PrefixSize]{};
            if (available < sizeof(prefix)) return {};
            if (!transfer(pipe.handle.value, false, prefix, sizeof(prefix), 100)
                || !AgentPacket::readPrefix(prefix, remaining, recipient, AgentPacket::MaxFrameSize)) {
                stop();
                return {};
            }
            available -= sizeof(prefix);
            frame.clear();
            frame.reserve(remaining);
        }
        if (!available) return {};
        const DWORD read = qMin<DWORD>(remaining, available);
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
            || (recipient ? !AgentPacket::fromAgent(header.type, payload)
                          : (header.type != MessageType::SCREEN_DATA || !data.decode(payload)
                             || !data.width || !data.height || data.imageData.isEmpty()))) {
            stop();
            return {};
        }
        subscription = recipient;
        if (!recipient) lastFrame.restart();
        return std::move(frame);
    }

    void sendInput(QByteArray packet, quint64 subscription = 0) {
        if (!verified || packet.isEmpty()
            || packet.size() > (subscription ? AgentPacket::MaxSharedSize : AgentPacket::MaxInputSize)) return;
        if (queued + packet.size() > 3 * AgentPacket::MaxSharedSize || outgoing.size() >= 4096) {
            stop();
            return;
        }
        outgoing.enqueue(AgentPacket::wrap(subscription, std::move(packet)));
        queued += outgoing.constLast().size();
        flush();
    }
};
}
