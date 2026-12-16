#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>

#include <QtCore/QCoreApplication>
#include <QtCore/QFile>
#include <QtCore/QString>
#include <QtCore/QTimer>
#include <QtNetwork/QNetworkProxy>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>

#include "common/config/NetworkConstants.h"
#include "common/logging/LoggingCategories.h"
#include "common/platform/DeviceIdentity.h"
#include "server/service/TcpServer.h"
#include "AgentChannel.h"
#include "ControlPipe.h"
#include "Peer.h"
#include "LoginEnvelope.h"
#include "ServiceHealth.h"
#include "UpdatePolicy.h"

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
    LocalFrontend frontend;
    bool awaitingUpdate = true;
    AutoLoginCoordinator coordinator;
    LoginThrottle throttle;
    TcpServer listener;
    QList<Peer*> peers;
    QTimer timer;
    Target target;
    QElapsedTimer lastQuery;
    QElapsedTimer firstFrame;
    AccessSettings config;
    LegacyDesktopGrant legacyGrant;
    Peer* owner{};
    quint64 nonce{};
    QElapsedTimer timeout;
    QElapsedTimer lastSubmit;
    LoginEnvelope envelope;
    LoginFields fields;
    QByteArray challenge;
    Target requested;
    std::wstring requestedSid;
    bool reported = false;
    bool retried = false;
    bool failed = false;
    bool streaming = false;

    static QByteArray bytes(const BYTE* p) {
        return QByteArray(reinterpret_cast<const char*>(p), 32);
    }
    QByteArray grant(const std::wstring& sid) const {
        return QCryptographicHash::hash(QString::fromStdWString(sid).toUtf8(),
                                        QCryptographicHash::Sha256);
    }
    DWORD restoreGrant(const Target& current, bool verifiedFrontend) {
        if (!current.isUnlockedConsole() || !legacyGrant.permits(current.sid, verifiedFrontend))
            return ERROR_ACCESS_DENIED;
        auto upgraded = config;
        memcpy(upgraded.desktopGrant, grant(current.sid).constData(), sizeof(upgraded.desktopGrant));
        const auto result = saveSettings(upgraded);
        if (result == ERROR_SUCCESS) {
            config = upgraded;
            legacyGrant = {};
        }
        return result;
    }
    bool permitted(const Target& current) const {
        return !current.sid.empty() && current.state == Console::Unlocked
            && grant(current.sid) == bytes(config.desktopGrant);
    }
    void requestLogin(Peer* peer, const Target& current, bool retry = false) {
        if (!peer || !peer->access.maySignIn() || peer->state() != QAbstractSocket::ConnectedState
            || owner || changed || stopping
            || (current.state != Console::Locked && current.state != Console::SignedOut)) return;
        if (retry && (retried || current != requested)) return;
        if (!retry && lastSubmit.isValid() && !lastSubmit.hasExpired(30000)) { failed = true; return; }
        challenge = envelope.issue();
        if (challenge.isEmpty()) { failed = true; return; }
        requested = current;
        owner = peer;
        retried = retry;
        failed = false;
        timeout.start();
        peer->notify(MessageType::LOGIN_CHALLENGE, challenge);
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
        // 明确凭据错误仅提示一次，使用新密钥，等待用户手动重输。
        if (outcome == LoginOutcome::Rejected && recipient) requestLogin(recipient, consoleTarget(), true);
    }
    void disconnectAll() {
        owner = nullptr;
        finish();
        failed = false;
        const auto snapshot = peers;
        for (auto* peer : snapshot) {
            peer->disconnect(this);
            peers.removeOne(peer);
            peer->abort();
            peer->deleteLater();
        }
        agent.stop();
        streaming = false;
        target = {};
    }
    DWORD configure(const Request& request, const Target& caller) {
        AccessSettings next;
        const auto prepared = prepareAccess(config, request, next);
        if (prepared != ERROR_SUCCESS) return prepared;
        const bool codeChanged = compareAccess(config, request) != ERROR_SUCCESS;
        const auto previousPort = config.port;
        const auto desktop = grant(caller.sid);
        // 同码重试或仅改端口不能把已有桌面权限转移给另一用户。
        if (!codeChanged && legacyGrant.pending) return ERROR_ACCESS_DENIED;
        if (codeChanged || config.port != next.port) {
            if (codeChanged) memcpy(next.desktopGrant, desktop.constData(), sizeof(next.desktopGrant));
            const auto error = saveSettings(next);
            if (error) return error;
            disconnectAll();
            if (previousPort != next.port) listener.stopServer(true);
            config = next;
            legacyGrant = {};
            if (codeChanged) throttle.reset();
        }
        if (listener.isRunning() || listener.startServer(static_cast<quint16>(config.port)))
            return ERROR_SUCCESS;
        // 新端口不可用时只恢复原端口，刚替换掉的旧识别码不能重新生效。
        if (previousPort && previousPort != config.port) {
            auto restored = config;
            restored.port = previousPort;
            const auto error = saveSettings(restored);
            if (error) return error;
            config = restored;
            if (!listener.startServer(static_cast<quint16>(previousPort)))
                qCWarning(lcServer) << "Unable to restore previous listening port" << previousPort;
        }
        return ERROR_ADDRESS_NOT_ASSOCIATED;
    }
    // 仅向核验过的前端返回监听端口和证书指纹。绝不返回服务保存的识别码。
    void describeListener(Reply& reply) const {
        const auto digest = listener.sslCertificate().digest(QCryptographicHash::Sha256);
        if (!listener.isRunning() || digest.size() != 32) {
            reply.error = ERROR_NOT_READY;
            return;
        }
        reply.nonce = listener.serverPort();
        memcpy(reply.server, digest.constData(), sizeof(reply.server));
    }
    bool verifiedFrontend(HANDLE pipe, const Request& request, const Target& current, ULONG& pid) const {
        return !changed && !stopping && listener.isRunning() && request.port == listener.serverPort()
            && localConsoleCaller(pipe) && GetNamedPipeClientProcessId(pipe, &pid)
            && frontend.matches(pid, bytes(request.device), current)
            && consoleTarget() == current && !changed && !stopping;
    }
    void manage(HANDLE pipe, const Request& request, CertificateReply& reply) const {
        ULONG pid{};
        if (request.command != Command::LocalCertificate
            || !verifiedFrontend(pipe, request, consoleTarget(), pid)) return;
        const auto der = listener.sslCertificate().toDer();
        if (der.isEmpty() || der.size() > static_cast<qsizetype>(sizeof(reply.der))) {
            reply.error = ERROR_INVALID_DATA;
            return;
        }
        reply.size = static_cast<DWORD>(der.size());
        memcpy(reply.der, der.constData(), reply.size);
        reply.error = ERROR_SUCCESS;
    }
    void localSession(HANDLE pipe, const Request& request, Reply& reply) {
        const auto current = consoleTarget();
        ULONG pid{};
        if (!request.nonce || request.nonce > 65535 || !verifiedFrontend(pipe, request, current, pid)) return;

        // TCP 和控制管道独立调度，TLS 完成前仅允许同一前端稍后重试。
        const auto snapshot = peers;
        for (auto* peer : snapshot) {
            if (!peer->isLocal() || peer->peerPort() != request.nonce) continue;
            reply.error = peer->authorizeLocal(frontend, pid, request, current, config.viewOnly);
            if (reply.error == ERROR_SUCCESS) describeListener(reply);
            return;
        }
        reply.error = ERROR_RETRY;
    }
    void manage(HANDLE pipe, const Request& request, Reply& reply) {
        if (stopping) return;
        if (request.command == Command::Health) {
            const auto port = listener.isListening() ? listener.QTcpServer::serverPort() : quint16{};
            reply = ServiceHealth::describe(QCoreApplication::applicationVersion(), config.port, port);
            return;
        }
        if (awaitingUpdate) return;
        if (request.command == Command::LocalSession) {
            localSession(pipe, request, reply);
            return;
        }
        if (request.command == Command::SyncAccess || request.command == Command::Attach
            || request.command == Command::Poll) {
            ULONG pid{};
            const auto caller = consoleTarget();
            if (changed || !caller.isUnlockedConsole() || !localConsoleCaller(pipe)
                || !GetNamedPipeClientProcessId(pipe, &pid)
                || !frontend.bind(pid, bytes(request.device), caller)
                || consoleTarget() != caller || changed || stopping) return;
            if (request.command == Command::SyncAccess) {
                reply.error = configure(request, caller);
                if (listener.isRunning() && (reply.error == ERROR_SUCCESS
                    || reply.error == ERROR_REVISION_MISMATCH || reply.error == ERROR_ADDRESS_NOT_ASSOCIATED))
                    describeListener(reply);
            } else if (request.command == Command::Attach) {
                reply.error = compareAccess(config, request);
                if (reply.error == ERROR_SUCCESS && legacyGrant.pending) {
                    reply.error = restoreGrant(caller, true);
                    if (reply.error == ERROR_SUCCESS) lastQuery.invalidate();
                }
                // 未监听时 nonce 保持为 0，保留比对结果，允许匹配的前端重试绑定。
                if (listener.isRunning() && (reply.error == ERROR_SUCCESS
                    || reply.error == ERROR_REVISION_MISMATCH || reply.error == ERROR_NOT_FOUND))
                    describeListener(reply);
            } else {
                reply.error = ERROR_NO_MORE_ITEMS;
                describeListener(reply);
            }
            return;
        }
        if (!owner || !nonce || !verifiedLogonUI(pipe, requested.session)) return;
        if (coordinator.phase() == Phase::Submitted) {
            if (request.nonce != nonce || reported) return;
            switch (request.command) {
            case Command::Succeeded: reported = true; break;
            case Command::InvalidCredentials: finish(LoginOutcome::Rejected); break;
            case Command::AccountLocked: finish(LoginOutcome::Locked); break;
            case Command::AccountDisabled: finish(LoginOutcome::Disabled); break;
            case Command::Failed: finish(); break;
            default: return;
            }
            reply.error = ERROR_SUCCESS;
            return;
        }
        // 即使是手动重输也须遵守 Windows 登录提交冷却时间。
        if (changed || coordinator.phase() != Phase::Pending
            || (lastSubmit.isValid() && !lastSubmit.hasExpired(30000))) return;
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
        DWORD error{};
        requestedSid = localSid(fields.user, &error);
        if (!coordinator.selectAccount(requestedSid)) {
            if (error == ERROR_ACCOUNT_LOCKED_OUT) finish(LoginOutcome::Locked);
            else if (error == ERROR_ACCOUNT_DISABLED) finish(LoginOutcome::Disabled);
            else if (error == ERROR_NO_SUCH_USER || error == ERROR_SUCCESS) finish(LoginOutcome::Rejected);
            else finish();
            return;
        }
        timeout.start();
        lastQuery.invalidate();
    }
    void accept(qintptr descriptor) {
        if (stopping || awaitingUpdate || peers.size() >= 8) {
            QTcpSocket rejected;
            if (rejected.setSocketDescriptor(descriptor)) rejected.abort();
            return;
        }
        auto* peer = new Peer(this, &throttle);
        peers.append(peer);
        peer->onLocalConnection = [] { return changed || stopping ? Target{} : consoleTarget(); };
        peer->onAuthorized = [this, peer] {
            peer->report(DesktopState::Waiting);
            lastQuery.invalidate();
            requestLogin(peer, consoleTarget());
        };
        peer->onEnvelope = [this, peer](const QByteArray& data) { receive(peer, data); };
        peer->onInput = [this, peer](const QByteArray& packet) {
            if (streaming && !changed && !stopping && peer->desktopAllowed(frontend, target, permitted(target))
                && consoleTarget() == target) agent.sendInput(packet);
        };
        peer->onClipboard = [this, peer](quint64 subscription, const QByteArray& packet) {
            // 清理消息无需桌面授权，断连时也要释放该订阅的文件句柄。
            if (!peer->subscription() || (streaming && !changed && !stopping && !owner
                && peer->subscription() == subscription && peer->desktopAllowed(frontend, target, permitted(target))
                && consoleTarget() == target)) agent.sendInput(packet, subscription);
        };
        connect(peer, &QSslSocket::disconnected, this, [this, peer] {
            peer->unsubscribe();
            if (peer == owner) { owner = nullptr; finish(); }
            peers.removeOne(peer);
            peer->deleteLater();
        });
        if (!peer->start(descriptor, listener.sslCertificate(), listener.sslPrivateKey(),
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
        // 服务启动时用户可能还没登录，首次访问时再用原授权校验物理控制台 SID。
        if (legacyGrant.pending && current.isUnlockedConsole() && !changed && !stopping
            && std::any_of(peers.cbegin(), peers.cend(), [](const Peer* peer) { return peer->access.mayView(); }))
            (void)restoreGrant(current, false);
        const auto snapshot = peers;
        for (auto* peer : snapshot) {
            if (peer->isLocal() && (event || !peer->matchesDesktop(current) || !frontend.active(current)))
                peer->abort();
        }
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
                    if (!saveSettings(updated)) {
                        config = updated;
                        legacyGrant = {};
                    }
                    finish(permitted(current) ? LoginOutcome::Success : LoginOutcome::Interrupted);
                }
            }
        }
        // 采集管道可以共享，但本机自连的权限不能传给外部连接。
        const auto viewers = peers;
        const auto remoteGrant = permitted(current);
        for (auto* peer : viewers) {
            if (!peer->access.mayView()) continue;
            if (owner) peer->report(requested.state == Console::Locked ? DesktopState::Unlocking : DesktopState::SigningIn);
            else if (peer->desktopAllowed(frontend, current, remoteGrant)) {
                if (streaming) continue;
                if (!firstFrame.isValid()) firstFrame.start();
                peer->report(firstFrame.hasExpired(5000) ? DesktopState::CaptureUnavailable
                                                        : DesktopState::CaptureStarting);
            } else if (current.state == Console::Unlocked) peer->report(DesktopState::OtherUser);
            else if (current.state == Console::Unavailable) peer->report(DesktopState::SessionUnavailable);
            else peer->report(failed ? DesktopState::LoginFailed : DesktopState::Manual);
        }
    }
    void poll() {
        if (stopping) { disconnectAll(); QCoreApplication::quit(); return; }
        if (awaitingUpdate) {
            awaitingUpdate = UpdatePolicy::awaitingUpdate(QDir(QCoreApplication::applicationDirPath()));
            if (awaitingUpdate) {
                local.poll([this](HANDLE pipe, const Request& in, auto& out) { manage(pipe, in, out); });
                return;
            }
        }
        auto snapshot = peers;
        for (auto* peer : snapshot) peer->tick();
        const bool event = changed.exchange(false);
        if (event || !lastQuery.isValid() || lastQuery.hasExpired(250)) refresh(event);
        local.poll([this](HANDLE pipe, const Request& in, auto& out) { manage(pipe, in, out); });
        const auto remoteGrant = permitted(target);
        const bool viewing = std::any_of(peers.cbegin(), peers.cend(),
            [this, remoteGrant](Peer* peer) { return peer->desktopAllowed(frontend, target, remoteGrant); });
        if (!viewing || owner || changed) {
            if (agent.running()) agent.stop();
            streaming = false;
            return;
        }
        if (!agent.running() && streaming) {
            streaming = false;
            lastQuery.invalidate();
            return;
        }
        quint64 subscription{};
        const auto frame = agent.receive(target, subscription);
        if (!agent.running()) {
            if (streaming) lastQuery.invalidate();
            streaming = false;
            return;
        }
        if (frame.isEmpty() || changed || consoleTarget() != target) return;
        if (subscription) {
            const auto recipients = peers;
            for (auto* peer : recipients) {
                if (streaming && !changed && !stopping && peer->subscription() == subscription
                    && peer->desktopAllowed(frontend, target, remoteGrant)) {
                    // 文件不能像画面一样丢帧；慢连接达到上限时终止，避免无限排队。
                    if (peer->bytesToWrite() + peer->encryptedBytesToWrite() > 3 * AgentPacket::MaxSharedSize
                        || peer->write(frame) != frame.size()) peer->abort();
                    break;
                }
            }
            return;
        }
        streaming = true;
        const auto viewers = peers;
        for (auto* peer : viewers)
            if (!changed && !stopping && peer->desktopAllowed(frontend, target, remoteGrant))
                peer->present(frame);
    }
public:
    bool start() {
        if (!local.start()) return false;
        awaitingUpdate = UpdatePolicy::awaitingUpdate(QDir(QCoreApplication::applicationDirPath()));
        AccessSettings saved;
        const auto result = readSettings(saved, legacyGrant);
        if (result == ERROR_SUCCESS) config = saved;
        else if (result != ERROR_FILE_NOT_FOUND && result != ERROR_PATH_NOT_FOUND) {
            qCCritical(lcServer) << "Cannot read unattended access policy" << result;
            return false;
        }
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

int main(int argc, char* argv[]) {
    if (argc >= 2 && std::strcmp(argv[1], "--check-update") == 0) {
        if (argc > 3) return 1;
        const auto embedded = QString::fromLatin1(APP_VERSION_STR);
        const auto expected = argc == 3 ? QString::fromLatin1(argv[2]) : embedded;
        if (expected != embedded) return 1;
        return Unattended::ServiceHealth::matchesUpdate(
            Unattended::ServiceHealth::query(), embedded, expected) ? 0 : 1;
    }
    SERVICE_TABLE_ENTRYW table[] = {
        {const_cast<LPWSTR>(Unattended::ServiceName), Unattended::run}, {nullptr, nullptr}
    };
    return StartServiceCtrlDispatcherW(table) ? 0 : 1;
}
