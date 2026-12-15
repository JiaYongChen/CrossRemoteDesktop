#include <algorithm>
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
#include "LoginEnvelope.h"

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
    AccessSettings config;
    Peer* applicant{};
    Peer* owner{};
    quint64 approval{};
    quint64 nonce{};
    QElapsedTimer approvalTimeout;
    QElapsedTimer timeout;
    QElapsedTimer lastSubmit;
    LoginEnvelope envelope;
    LoginFields fields;
    QByteArray challenge;
    Target requested;
    std::wstring requestedSid;
    bool reported = false;
    bool failed = false;
    bool streaming = false;

    static QByteArray bytes(const BYTE* p) {
        return QByteArray(reinterpret_cast<const char*>(p), 32);
    }
    QByteArray grant(const std::wstring& sid) const {
        return QCryptographicHash::hash(bytes(config.device) + QString::fromStdWString(sid).toUtf8(),
                                        QCryptographicHash::Sha256);
    }
    bool permitted(const Target& current) const {
        return !current.sid.empty() && current.state == Console::Unlocked
            && grant(current.sid) == bytes(config.desktopGrant);
    }
    void publish(DesktopState state) {
        const auto snapshot = peers;
        for (auto* peer : snapshot) peer->report(state);
    }
    void finish(LoginOutcome outcome = LoginOutcome::Interrupted) {
        auto* recipient = std::exchange(owner, nullptr);
        const auto result = challenge + static_cast<char>(outcome);
        envelope.clear();
        challenge.clear();
        fields = {};
        coordinator = {};
        requestedSid.clear();
        nonce = 0;
        reported = false;
        failed = outcome != LoginOutcome::Success;
        lastQuery.invalidate();
        if (recipient) recipient->notify(MessageType::LOGIN_RESULT, result);
    }
    void disconnectAll(Peer* keep = nullptr) {
        owner = nullptr;
        applicant = nullptr;
        finish();
        failed = false;
        const auto snapshot = peers;
        for (auto* peer : snapshot) {
            if (peer == keep) continue;
            peer->disconnect(this);
            peers.removeOne(peer);
            peer->abort();
            peer->deleteLater();
        }
        agent.stop();
        streaming = false;
        target = {};
    }
    DWORD configure(const Request& request) {
        AccessSettings next;
        next.mode = request.mode;
        next.port = request.port;
        std::copy_n(request.appUser, 129, next.appUser);
        next.appSecret = request.appSecret;
        if (!validSettings(next)) return ERROR_INVALID_PARAMETER;
        if (config.mode != next.mode || config.port != next.port
            || wcscmp(config.appUser, next.appUser)
            || wcscmp(config.appSecret.password, next.appSecret.password)) {
            const auto error = saveSettings(next);
            if (error) return error;
            disconnectAll();
            listener.stopServer(true);
            config = next;
            throttle = {};
        }
        if (!listener.isRunning() && !listener.startServer(static_cast<quint16>(config.port)))
            return ERROR_ADDRESS_NOT_ASSOCIATED;
        return ERROR_SUCCESS;
    }
    void manage(HANDLE pipe, const Request& request, Reply& reply) {
        if (stopping) return;
        if (request.command == Command::Configure || request.command == Command::Poll
            || request.command == Command::Approve || request.command == Command::Deny) {
            if (!localConsoleCaller(pipe)) return;
            if (request.command == Command::Configure) {
                reply.error = configure(request);
                return;
            }
            if (!applicant || !approval || approvalTimeout.hasExpired(90000)) {
                reply.error = ERROR_NO_MORE_ITEMS;
                return;
            }
            const auto digest = applicant->peerCertificate().digest(QCryptographicHash::Sha256);
            const auto server = listener.sslCertificate().digest(QCryptographicHash::Sha256);
            if (digest.size() != 32 || server.size() != 32) return;
            if (request.command == Command::Poll) {
                reply.nonce = approval;
                memcpy(reply.device, digest.constData(), 32);
                memcpy(reply.server, server.constData(), 32);
                reply.error = ERROR_SUCCESS;
                return;
            }
            if (request.nonce != approval || bytes(request.device) != digest) return;
            auto* accepted = std::exchange(applicant, nullptr);
            const auto current = consoleTarget();
            if (request.command == Command::Deny || current.state != Console::Unlocked || changed) {
                accepted->abort();
                if (request.command == Command::Deny) reply.error = ERROR_SUCCESS;
                return;
            }
            const auto previous = config;
            memcpy(config.device, digest.constData(), 32);
            memcpy(config.desktopGrant, grant(current.sid).constData(), 32);
            reply.error = saveSettings(config);
            if (reply.error) { config = previous; accepted->abort(); return; }
            disconnectAll(accepted);
            if (!accepted->authorize(config)) accepted->abort();
            return;
        }
        if (!owner || !nonce || !verifiedLogonUI(pipe, requested.session)) return;
        if (request.command == Command::Failed || request.command == Command::Succeeded) {
            if (request.nonce != nonce || coordinator.phase() != Phase::Submitted) return;
            if (request.command == Command::Failed) finish(LoginOutcome::Rejected);
            else reported = true;
            reply.error = ERROR_SUCCESS;
            return;
        }
        if (changed || coordinator.phase() != Phase::Pending) return;
        const auto now = Clock::now();
        const auto current = consoleTarget();
        if (!coordinator.available(current, now) || localSid(fields.user) != requestedSid) return;
        wcscpy_s(reply.sid, requestedSid.c_str());
        reply.nonce = nonce;
        if (request.command == Command::Query) {
            reply.error = ERROR_SUCCESS;
            return;
        }
        if (request.command != Command::Redeem || changed || stopping
            || !coordinator.consume(request.nonce, current, now)) return;
        confirmedSession = MAXDWORD;
        wcscpy_s(reply.account, fields.user);
        reply.secret = fields.secret;
        fields = {};
        lastSubmit.start();
        reply.error = ERROR_SUCCESS;
    }
    void receive(Peer* peer, const QByteArray& data) {
        if (owner != peer || nonce) return;
        const auto current = consoleTarget();
        nonce = QRandomGenerator::system()->generate64();
        if (changed || stopping || current != requested || timeout.hasExpired(90000)
            || !envelope.openOnce(data, fields)
            || !coordinator.begin(peer->access, peer->id, current, nonce, Clock::now())) {
            finish();
            return;
        }
        requestedSid = localSid(fields.user);
        if (!coordinator.selectAccount(requestedSid)) {
            finish(LoginOutcome::Rejected);
            return;
        }
        timeout.start();
        lastQuery.invalidate();
    }
    void accept(qintptr descriptor) {
        if (stopping || peers.size() >= 8) {
            QTcpSocket rejected;
            if (rejected.setSocketDescriptor(descriptor)) rejected.abort();
            return;
        }
        auto* peer = new Peer(this, &throttle);
        peers.append(peer);
        peer->onPair = [this, peer](const QByteArray&) {
            if (applicant || consoleTarget().state != Console::Unlocked) return false;
            approval = QRandomGenerator::system()->generate64();
            applicant = peer;
            approvalTimeout.start();
            return true;
        };
        peer->onAuthorized = [this, peer] {
            peer->report(DesktopState::Waiting);
            lastQuery.invalidate();
            const auto current = consoleTarget();
            if (!peer->access.maySignIn() || owner || changed || stopping
                || (current.state != Console::Locked && current.state != Console::SignedOut)) return;
            if (lastSubmit.isValid() && !lastSubmit.hasExpired(30000)) { failed = true; return; }
            challenge = envelope.issue();
            if (challenge.isEmpty()) { failed = true; return; }
            requested = current;
            owner = peer;
            failed = false;
            timeout.start();
            peer->notify(MessageType::LOGIN_CHALLENGE, challenge);
        };
        peer->onEnvelope = [this, peer](const QByteArray& data) { receive(peer, data); };
        peer->onInput = [this](const QByteArray& packet) {
            if (streaming && !changed && !stopping && permitted(target)
                && consoleTarget() == target) agent.sendInput(packet);
        };
        connect(peer, &QSslSocket::disconnected, this, [this, peer] {
            if (peer == owner) { owner = nullptr; finish(); }
            if (peer == applicant) applicant = nullptr;
            peers.removeOne(peer);
            peer->deleteLater();
        });
        if (!peer->start(descriptor, listener.sslCertificate(), listener.sslPrivateKey(), bytes(config.device),
                         [this](AccessSettings& record) {
                             record = config;
                             return !stopping && validSettings(record);
                         })) {
            peers.removeOne(peer);
            peer->deleteLater();
        }
    }
    void refresh(bool event) {
        lastQuery.start();
        if (peers.isEmpty()) return;
        const auto current = consoleTarget();
        if (event || target != current) {
            agent.stop();
            streaming = false;
            firstFrame.invalidate();
            target = current;
        }
        if (owner) {
            if (timeout.hasExpired(nonce ? 60000 : 90000)
                || (coordinator.phase() != Phase::Submitted && current != requested)) {
                finish();
            } else if (reported && coordinator.phase() == Phase::Submitted) {
                coordinator.reconcile(current, Clock::now(), confirmedSession.load());
                if (coordinator.phase() == Phase::Idle) {
                    auto updated = config;
                    memcpy(updated.desktopGrant, grant(current.sid).constData(), 32);
                    if (!saveSettings(updated)) config = updated;
                    finish(permitted(current) ? LoginOutcome::Success : LoginOutcome::Interrupted);
                }
            }
        }
        if (owner) publish(requested.state == Console::Locked ? DesktopState::Unlocking : DesktopState::SigningIn);
        else if (permitted(current)) {
            if (!streaming) {
                if (!firstFrame.isValid()) firstFrame.start();
                publish(firstFrame.hasExpired(5000) ? DesktopState::CaptureUnavailable
                                                    : DesktopState::CaptureStarting);
            }
        } else if (current.state == Console::Unlocked) publish(DesktopState::OtherUser);
        else if (current.state == Console::Unavailable) publish(DesktopState::SessionUnavailable);
        else publish(failed ? DesktopState::LoginFailed : DesktopState::Manual);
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
        if (!viewing || !permitted(target) || owner || changed) {
            if (agent.running()) agent.stop();
            streaming = false;
            return;
        }
        const auto frame = agent.receive(target);
        if (!agent.running()) { streaming = false; return; }
        if (frame.isEmpty() || changed || consoleTarget() != target) return;
        streaming = true;
        const auto viewers = peers;
        for (auto* peer : viewers) peer->present(frame);
    }
public:
    bool start() {
        if (!local.start()) return false;
        AccessSettings saved;
        if (!readSettings(saved)) config = saved;
        QSslCertificate cert;
        QSslKey key;
        if (!loadIdentity(cert, key)) {
            if (QFile::exists(identityPath()) || !listener.generateSelfSignedCertificate()
                || !saveIdentity(listener.sslCertificate(), listener.sslPrivateKey())) return false;
        } else listener.setIdentity(cert, key);
        connect(&listener, &TcpServer::newClientConnection, this, &Service::accept);
        if (validSettings(config) && !listener.startServer(static_cast<quint16>(config.port)))
            qCWarning(lcServer) << "Unattended listener unavailable";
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
