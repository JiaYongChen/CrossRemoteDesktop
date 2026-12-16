#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QElapsedTimer>
#include <QtCore/QEvent>
#include <QtCore/QThread>
#include <QtGui/QGuiApplication>

#include <turbojpeg.h>

#include "common/network/Protocol.h"
#include "server/capture/windows/WindowsDesktopCapture.h"
#include "server/simulator/InputSimulator.h"
#include "AgentClipboard.h"
#include "AgentPacket.h"
#include "FrameContent.h"
#include "LocalProtocol.h"

namespace {
bool userDesktop() {
    HDESK desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!desktop) return false;
    wchar_t name[64]{};
    DWORD size{};
    const bool ready = GetUserObjectInformationW(desktop, UOI_NAME, name, sizeof(name), &size)
        && !_wcsicmp(name, L"Default");
    CloseDesktop(desktop);
    return ready;
}

void handleInput(InputSimulator& input, MessageType type, const QByteArray& payload) {
    if (!userDesktop()) return;
    if (type == MessageType::KEYBOARD_EVENT) {
        KeyboardEvent event;
        if (!event.decode(payload)) return;
        auto mods = Qt::KeyboardModifiers::fromInt(static_cast<int>(event.modifiers));
        auto code = static_cast<int>(event.keyCode);
        if (mods.testFlag(Qt::KeypadModifier)) code |= Qt::KeypadModifier;
        if (event.eventType == KeyboardEventType::KEY_PRESS) input.simulateKeyPress(code, mods);
        if (event.eventType == KeyboardEventType::KEY_RELEASE) input.simulateKeyRelease(code, mods);
        return;
    }
    MouseEvent event;
    if (type != MessageType::MOUSE_EVENT || !event.decode(payload)) return;
    const int x = event.x, y = event.y;
    if (x < 0 || y < 0 || x >= GetSystemMetrics(SM_CXSCREEN) || y >= GetSystemMetrics(SM_CYSCREEN)) return;
    switch (event.eventType) {
    case MouseEventType::MOVE: input.simulateMouseMove(x, y); break;
    case MouseEventType::LEFT_PRESS: input.simulateMousePress(x, y, Qt::LeftButton); break;
    case MouseEventType::RIGHT_PRESS: input.simulateMousePress(x, y, Qt::RightButton); break;
    case MouseEventType::MIDDLE_PRESS: input.simulateMousePress(x, y, Qt::MiddleButton); break;
    case MouseEventType::LEFT_RELEASE: input.simulateMouseRelease(x, y, Qt::LeftButton); break;
    case MouseEventType::RIGHT_RELEASE: input.simulateMouseRelease(x, y, Qt::RightButton); break;
    case MouseEventType::MIDDLE_RELEASE: input.simulateMouseRelease(x, y, Qt::MiddleButton); break;
    case MouseEventType::LEFT_DOUBLE_CLICK: input.simulateMouseDoubleClick(x, y, Qt::LeftButton); break;
    case MouseEventType::RIGHT_DOUBLE_CLICK: input.simulateMouseDoubleClick(x, y, Qt::RightButton); break;
    case MouseEventType::MIDDLE_DOUBLE_CLICK: input.simulateMouseDoubleClick(x, y, Qt::MiddleButton); break;
    case MouseEventType::WHEEL_UP:
    case MouseEventType::WHEEL_DOWN: input.simulateMouseWheel(x, y, event.wheelDelta); break;
    }
}
}

int main(int argc, char** argv) {
    using namespace Unattended;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    QGuiApplication app(argc, argv);
    const auto channel = app.arguments().value(1).toStdWString();
    if (!channel.starts_with(LR"(\\.\pipe\UltraDesktop.Agent.)")) return 1;
    Handle pipe(CreateFileW(channel.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
        OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
    ULONG pid{};
    if (!pipe || !GetNamedPipeServerProcessId(pipe.value, &pid) || !isService(pid)) return 1;
    InputSimulator input;
    tjhandle compressor = tjInitCompress();
    if (!compressor) return 1;

    bool connected = true;
    const auto send = [&](quint64 subscription, const QByteArray& packet) {
        if (!connected || !userDesktop()) { connected = false; return; }
        auto bytes = AgentPacket::wrap(subscription, packet);
        connected = transfer(pipe.value, true, bytes.data(), static_cast<DWORD>(bytes.size()), 1500);
    };
    AgentClipboard clipboard(send);
    QElapsedTimer timeouts;
    timeouts.start();
    while (connected && userDesktop()) {
        app.processEvents();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        if (timeouts.hasExpired(2000)) {
            clipboard.checkTimeouts();
            timeouts.restart();
        }
        DWORD incoming{};
        if (!PeekNamedPipe(pipe.value, nullptr, 0, nullptr, &incoming, nullptr)) break;
        for (int i = 0; i < 64 && connected && incoming >= AgentPacket::PrefixSize; ++i) {
            char prefix[AgentPacket::PrefixSize]{};
            quint32 length{};
            quint64 subscription{};
            if (!transfer(pipe.value, false, prefix, sizeof(prefix), 500)
                || !AgentPacket::readPrefix(prefix, length, subscription, AgentPacket::MaxInputSize)) return 1;
            QByteArray packet(length, Qt::Uninitialized);
            if (!transfer(pipe.value, false, packet.data(), length, 1500)) return 1;
            MessageHeader header;
            QByteArray payload;
            if (Protocol::parseMessage(packet, header, payload) != packet.size() || !userDesktop()) return 1;
            if (subscription) clipboard.receive(subscription, header.type, payload);
            else handleInput(input, header.type, payload);
            if (!PeekNamedPipe(pipe.value, nullptr, 0, nullptr, &incoming, nullptr)) return 1;
        }
        const auto image = WindowsDesktopCapture::capturePrimaryScreen();
        if (image.isNull() || image.width() > 16384 || image.height() > 16384) break;
        // 无显示输出时 GDI 仍可能成功返回全黑 DIB。停止本轮采集，让服务清屏并重试。
        if (!hasVisiblePixels(reinterpret_cast<const std::uint32_t*>(image.constBits()),
                              image.width(), image.height(), static_cast<int>(image.bytesPerLine() / 4))) break;
        unsigned char* jpeg{};
        unsigned long size{};
        int result = tjCompress2(compressor, image.constBits(), image.width(),
            static_cast<int>(image.bytesPerLine()), image.height(), TJPF_BGRX, &jpeg,
            &size, TJSAMP_420, 82, TJFLAG_FASTDCT);
        if (result != 0 || !size || size > 24 * 1024 * 1024) {
            tjFree(jpeg);
            break;
        }
        ScreenData data;
        data.width = data.originalWidth = static_cast<quint16>(image.width());
        data.height = data.originalHeight = static_cast<quint16>(image.height());
        data.dataSize = size;
        data.imageData = QByteArray(reinterpret_cast<char*>(jpeg), size);
        data.captureTimestamp = QDateTime::currentMSecsSinceEpoch();
        tjFree(jpeg);
        send(0, Protocol::createMessage(MessageType::SCREEN_DATA, data));
        QThread::msleep(50);
    }
    tjDestroy(compressor);
    return 0;
}
