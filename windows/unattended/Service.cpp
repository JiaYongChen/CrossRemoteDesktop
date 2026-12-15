#include <atomic>
#include <functional>

#include <QtCore/QCoreApplication>
#include <QtCore/QFile>
#include <QtCore/QTimer>
#include <QtNetwork/QNetworkProxy>
#include <QtNetwork/QTcpSocket>

#include "common/config/NetworkConstants.h"
#include "common/logging/LoggingCategories.h"
#include "common/platform/DeviceIdentity.h"
#include "server/service/TcpServer.h"
#include "AgentChannel.h"
#include "ControlPipe.h"
#include "Peer.h"

namespace Unattended {
namespace {
std::atomic<bool> stopping{};
std::atomic<bool> changed{};
std::atomic<DWORD> confirmedSession{MAXDWORD};
SERVICE_STATUS_HANDLE statusHandle{};

void reportStatus(DWORD state, DWORD code = NO_ERROR) {
    SERVICE_STATUS status{};
    status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    status.dwCurrentState = state;
    status.dwControlsAccepted = state == SERVICE_RUNNING
        ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE : 0;
    status.dwWin32ExitCode = code;
    status.dwWaitHint = 10000;
    SetServiceStatus(statusHandle, &status);
}

DWORD WINAPI control(DWORD command, DWORD event, void* data, void*) {
    if (command == SERVICE_CONTROL_SHUTDOWN || command == SERVICE_CONTROL_STOP) {
        stopping = true;
        reportStatus(SERVICE_STOP_PENDING);
    } else if (command == SERVICE_CONTROL_SESSIONCHANGE) {
        if (data && (event == WTS_SESSION_LOGON || event == WTS_SESSION_UNLOCK))
            confirmedSession = static_cast<WTSSESSION_NOTIFICATION*>(data)->dwSessionId;
        changed = true;
    } else if (command != SERVICE_CONTROL_INTERROGATE) return ERROR_CALL_NOT_IMPLEMENTED;
    return NO_ERROR;
}
}

class Service final : public QObject {
    using Clock = AutoLoginCoordinator::Clock;
    using Phase = AutoLoginCoordinator::Phase;
    ControlPipe local;
    AgentChannel agent;
    AutoLoginCoordinator coordinator;
    LoginThrottle throttle;
    TcpServer listener;
    QList<Peer*> peers;
    QTimer timer;
    Target target;
    QElapsedTimer lastQuery;
    QElapsedTimer firstFrame;
    std::wstring sid;
    bool enabled = false;
    bool suspended = false;
    bool streaming = false;
    QByteArray devicePin;
    bool pendingAttempt = false;
    bool wasLocked = false;

    void publish(DesktopState state) {
        const auto snapshot = peers;
        for (auto* peer : snapshot) peer->report(state);
    }
    void disconnectAll() {
        for (auto* peer : std::as_const(peers)) {
            peer->disconnect(this);
            peer->abort();
            peer->deleteLater();
        }
        peers.clear();
        agent.stop();
        streaming = false;
        coordinator = {};
        target = {};
        pendingAttempt = false;
        lastQuery.invalidate();
    }
    void load(const Binding& binding) {
        sid = binding.sid;
        devicePin = QByteArray(reinterpret_cast<const char*>(binding.data.device), 32);
        enabled = binding.enabled;
        suspended = binding.suspended;
    }
    void suspend(quint64 nonce) {
        coordinator.fail(nonce);
        suspended = true;
        pendingAttempt = false;
        publish(DesktopState::BindingInvalid);
    }
    void manage(HANDLE pipe, const Request& request, Reply& reply) {
        if (request.command == Command::Query && coordinator.phase() != Phase::Pending) {
            reply.error = ERROR_NO_MORE_ITEMS;
            return;
        }
        Binding binding;
        auto result = readBinding(binding);
        switch (request.command) {
        case Command::Bind: {
            Binding updated;
            result = verifyAccount(request, updated);
            if (!result) result = saveBinding(updated);
            if (!result) binding = updated;
            break;
        }
        case Command::Disable:
        case Command::Enable:
            if (!result) {
                binding.enabled = request.command == Command::Enable;
                if (binding.enabled && binding.suspended) result = ERROR_INVALID_PASSWORD;
                else result = saveBinding(binding);
            }
            break;
        case Command::Unbind:
            result = deleteBinding();
            if (result == ERROR_FILE_NOT_FOUND || result == ERROR_PATH_NOT_FOUND) result = ERROR_SUCCESS;
            binding = {};
            break;
        case Command::Status:
            if (result == ERROR_FILE_NOT_FOUND || result == ERROR_PATH_NOT_FOUND) result = ERROR_SUCCESS;
            break;
        case Command::Query:
        case Command::Redeem:
        case Command::Failed: {
            if (result || stopping || !enabled || !binding.enabled
                || !verifiedLogonUI(pipe, WTSGetActiveConsoleSessionId())) return;
            if (request.command == Command::Failed) {
                if (coordinator.phase() == Phase::Submitted && request.nonce == submittedNonce)
                    suspend(request.nonce);
                reply.error = ERROR_SUCCESS;
                return;
            }
            if (suspended || binding.suspended || sid != binding.sid || changed) return;
            const auto current = consoleTarget(sid);
            const auto now = Clock::now();
            const auto nonce = coordinator.available(current, now);
            if (!nonce) { reply.error = ERROR_NO_MORE_ITEMS; return; }
            reply.nonce = nonce;
            wcscpy_s(reply.sid, binding.sid);
            if (request.command == Command::Query) {
                reply.error = ERROR_SUCCESS;
                return;
            }
            if (!coordinator.consume(request.nonce, current, now)) return;
            if (!accountMatches(binding)) {
                binding.suspended = true;
                (void)saveBinding(binding);
                suspend(request.nonce);
                return;
            }
            // 先持久化禁止重试状态。服务或 LogonUI 在验证期间退出也不会重复提交。
            binding.suspended = true;
            if (saveBinding(binding) || changed || stopping || consoleTarget(sid) != current) {
                suspend(request.nonce);
                return;
            }
            pendingAttempt = true;
            submittedNonce = nonce;
            confirmedSession = MAXDWORD;
            wcscpy_s(reply.account, binding.data.account);
            reply.secret = binding.data.secret;
            reply.error = ERROR_SUCCESS;
            return;
        }
        default: return;
        }

        if (result) { reply.error = result; return; }
        if (request.command != Command::Status) {
            disconnectAll();
            load(binding);
            throttle = {};
        }
        wcscpy_s(reply.account, binding.data.account);
        const auto hash = listener.sslCertificate().digest(QCryptographicHash::Sha256).toHex();
        wcscpy_s(reply.sid, QString::fromLatin1(hash).toStdWString().c_str());
        reply.enabled = binding.enabled && !binding.suspended;
        reply.suspended = binding.suspended;
        reply.mode = binding.data.mode;
        reply.viewOnly = binding.data.viewOnly;
        reply.error = ERROR_SUCCESS;
    }
    quint64 submittedNonce{};

    void accept(qintptr descriptor) {
        if (stopping || !enabled || peers.size() >= 8) {
            QTcpSocket rejected;
            if (rejected.setSocketDescriptor(descriptor)) rejected.abort();
            return;
        }
        auto* peer = new Peer(this, &throttle);
        peers.append(peer);
        peer->onAuthorized = [this, peer] {
            const auto current = consoleTarget(sid);
            coordinator.reconcile(current, Clock::now());
            if (!suspended && !pendingAttempt && !changed && !stopping
                && coordinator.begin(peer->access, peer->id, current,
                                     QRandomGenerator::system()->generate64(), Clock::now()))
                wasLocked = current.state == Console::Locked;
            peer->access.userInitiated = false;
            peer->report(DesktopState::Waiting);
            lastQuery.invalidate();
        };
        peer->onInput = [this](const QByteArray& packet) {
            if (streaming && !changed && !stopping && target.state == Console::Unlocked
                && consoleTarget(sid) == target) agent.sendInput(packet);
        };
        connect(peer, &QSslSocket::disconnected, this, [this, peer] {
            coordinator.disconnect(peer->id);
            peers.removeOne(peer);
            peer->deleteLater();
        });
        if (!peer->start(descriptor, listener.sslCertificate(), listener.sslPrivateKey(), devicePin,
                         [this](Binding& record) {
                             return !stopping && enabled && !readBinding(record) && sid == record.sid;
                         })) {
            peers.removeOne(peer);
            peer->deleteLater();
        }
    }
    void refresh(bool event) {
        lastQuery.start();
        if (sid.empty() || !enabled) return;
        const auto current = consoleTarget(sid);
        if (event || target != current) {
            agent.stop();
            streaming = false;
            firstFrame.invalidate();
            target = current;
        }
        coordinator.reconcile(current, Clock::now(), confirmedSession.load());
        if (pendingAttempt && coordinator.phase() == Phase::Suspended) suspend(submittedNonce);
        if (pendingAttempt && current.state == Console::Unlocked && coordinator.phase() == Phase::Idle) {
            Binding fresh;
            if (readBinding(fresh) || fresh.sid != sid || !fresh.enabled) {
                suspend(submittedNonce);
                return;
            }
            fresh.suspended = false;
            if (saveBinding(fresh)) { suspend(submittedNonce); return; }
            pendingAttempt = false;
        }
        if (current.state == Console::Unlocked && !pendingAttempt) {
            if (!streaming) {
                if (!firstFrame.isValid()) firstFrame.start();
                publish(firstFrame.hasExpired(5000) ? DesktopState::CaptureUnavailable
                                                    : DesktopState::CaptureStarting);
            }
        } else if (current.state == Console::OtherUser) publish(DesktopState::OtherUser);
        else if (current.state == Console::Unavailable) publish(DesktopState::SessionUnavailable);
        else if (suspended) publish(DesktopState::BindingInvalid);
        else if (coordinator.phase() == Phase::Pending || pendingAttempt)
            publish(wasLocked ? DesktopState::Unlocking : DesktopState::SigningIn);
        else publish(DesktopState::Manual);
    }
    void poll() {
        if (stopping) { disconnectAll(); QCoreApplication::quit(); return; }
        auto snapshot = peers;
        bool viewing = false;
        for (auto* peer : snapshot) {
            peer->tick();
            if (peer->access.mayView() && peer->state() == QAbstractSocket::ConnectedState)
                viewing = true;
        }
        const bool event = changed.exchange(false);
        if (event || !lastQuery.isValid() || lastQuery.hasExpired(250)) refresh(event);
        local.poll([this](HANDLE pipe, const Request& in, Reply& out) { manage(pipe, in, out); });
        if (!viewing || target.state != Console::Unlocked || pendingAttempt || changed) {
            if (agent.running()) agent.stop();
            streaming = false;
            return;
        }
        const auto frame = agent.receive(target);
        if (!agent.running()) { streaming = false; return; }
        if (frame.isEmpty() || changed || consoleTarget(sid) != target) return;
        streaming = true;
        const auto viewers = peers;
        for (auto* peer : viewers) peer->present(frame);
    }
public:
    bool start() {
        if (!local.start()) return false;
        Binding binding;
        if (!readBinding(binding)) load(binding);
        QSslCertificate cert;
        QSslKey key;
        if (!loadIdentity(cert, key)) {
            if (QFile::exists(identityPath()) || !listener.generateSelfSignedCertificate()
                || !saveIdentity(listener.sslCertificate(), listener.sslPrivateKey())) return false;
        } else listener.setIdentity(cert, key);
        connect(&listener, &TcpServer::newClientConnection, this, &Service::accept);
        if (!listener.startServer(NetworkConstants::DefaultServerPort)) return false;
        connect(&timer, &QTimer::timeout, this, &Service::poll);
        timer.start(10);
        return true;
    }
    ~Service() override { disconnectAll(); listener.stopServer(true); }
};

void WINAPI run(DWORD, LPWSTR*) {
    statusHandle = RegisterServiceCtrlHandlerExW(ServiceName, control, nullptr);
    if (!statusHandle) return;
    reportStatus(SERVICE_START_PENDING);
    int argc = 1;
    char name[] = "UltraDesktopService";
    char* argv[] = {name, nullptr};
    DWORD error = ERROR_SERVICE_SPECIFIC_ERROR;
    {
        QCoreApplication app(argc, argv);
        QCoreApplication::setApplicationVersion(QString::fromLatin1(APP_VERSION_STR));
        QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
        Service service;
        if (service.start()) {
            reportStatus(SERVICE_RUNNING);
            error = app.exec() == 0 ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR;
        }
    }
    reportStatus(SERVICE_STOPPED, error);
}
}

int main() {
    SERVICE_TABLE_ENTRYW table[] = {
        {const_cast<LPWSTR>(Unattended::ServiceName), Unattended::run}, {nullptr, nullptr}
    };
    return StartServiceCtrlDispatcherW(table) ? 0 : 1;
}
