#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QFile>
#include <QtCore/QRandomGenerator>
#include <QtCore/QString>
#include <QtCore/QTimer>
#include <QtNetwork/QNetworkProxy>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>

#include <turbojpeg.h>

#include "common/config/NetworkConstants.h"
#include "common/logging/LoggingCategories.h"
#include "common/platform/DeviceIdentity.h"
#include "server/service/TcpServer.h"
#include "AgentChannel.h"
#include "ConsoleRecord.h"
#include "ControlPipe.h"
#include "Peer.h"
#include "LoginEnvelope.h"
#include "ServiceHealth.h"
#include "SignInFrame.h"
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
    Peer* preview{};
    QElapsedTimer previewAge;
    QElapsedTimer pendingSince;
    SignInSection pending;
    quint64 nonce{};
    QElapsedTimer timeout;
    QElapsedTimer lastSubmit;
    LoginEnvelope envelope;
    LoginFields fields;
    QByteArray challenge;
    QByteArray withdrawn;
    Target requested;
    std::wstring requestedSid;
    bool reported = false;
    bool retried = false;
    bool failed = false;
    bool streaming = false;

    static QByteArray bytes(const BYTE* p) {
        return QByteArray(reinterpret_cast<const char*>(p), 32);
    }
    DWORD restoreGrant(const Target& current, bool verifiedFrontend) {
        if (!current.isUnlockedConsole() || !legacyGrant.permits(current.sid, verifiedFrontend))
            return ERROR_ACCESS_DENIED;
        auto upgraded = config;
        memcpy(upgraded.desktopGrant, desktopGrantFor(current.sid).constData(), sizeof(upgraded.desktopGrant));
        const auto result = saveSettings(upgraded);
        if (result == ERROR_SUCCESS) {
            config = upgraded;
            legacyGrant = {};
        }
        return result;
    }
    bool permitted(const Target& current) const {
        return !current.sid.empty() && current.state == Console::Unlocked
            && desktopGrantFor(current.sid) == bytes(config.desktopGrant);
    }
    bool previewAllowed(const Target& current) const {
        return preview && preview->nativeSignIn() && preview->state() == QAbstractSocket::ConnectedState
            && !legacyGrant.pending && !nonce && (!owner || owner == preview)
            && !changed && !stopping && !awaitingUpdate && target == current
            && signInTarget(current, !current.sid.empty() && desktopGrantFor(current.sid) == bytes(config.desktopGrant));
    }
    void clearPreview() {
        pending.reset();
        previewAge.invalidate();
        preview = nullptr;
        withdrawn.clear();
    }
    void offerPreview(HANDLE pipe, Reply& reply) {
        if (pending.frame || !previewAllowed(target) || !verifiedLogonUI(pipe, target.session)
            || !previewAllowed(consoleTarget())) return;
        const auto token = QRandomGenerator::system()->generate64();
        if (!pending.create(token)) return;
        pendingSince.start();
        reply.error = ERROR_MORE_DATA;
        reply.nonce = token;
    }
    static QByteArray encodePreview(const SignInFrame& frame) {
        if (!frame.usable()) return {};
        tjhandle encoder = tjInitCompress();
        if (!encoder) return {};
        unsigned char* jpeg{};
        unsigned long size{};
        const int result = tjCompress2(encoder, reinterpret_cast<const unsigned char*>(frame.pixels),
            frame.width, 0, frame.height, TJPF_BGRX, &jpeg, &size, TJSAMP_420, 82, TJFLAG_FASTDCT);
        tjDestroy(encoder);
        ScreenData data;
        if (result == 0 && size && size <= 2 * 1024 * 1024) {
            data.width = data.originalWidth = static_cast<quint16>(frame.width);
            data.height = data.originalHeight = static_cast<quint16>(frame.height);
            data.dataSize = size;
            data.imageData = QByteArray(reinterpret_cast<char*>(jpeg), size);
            data.captureTimestamp = QDateTime::currentMSecsSinceEpoch();
        }
        tjFree(jpeg);
        if (data.imageData.isEmpty()) return {};
        return Protocol::createMessage(MessageType::SCREEN_DATA, data);
    }
    void pollPreview() {
        if (!pending.frame) return;
        if (!previewAllowed(target)) { pending.reset(); return; }
        const auto ready = InterlockedCompareExchange(&pending.frame->ready, 0, 0);
        const auto expired = pendingSince.hasExpired(1200);
        if (!ready && !expired) return;
        QByteArray packet;
        if (ready == 1 && !expired && previewAllowed(consoleTarget()))
            packet = encodePreview(*pending.frame);
        if (ready) SecureZeroMemory(pending.frame, sizeof(SignInFrame));
        pending.reset();
        if (!previewAllowed(consoleTarget())) return;
        if (packet.isEmpty()) {
            previewAge.invalidate();
            preview->report(DesktopState::NativeUnavailable);
            return;
        }
        if (preview->presentSignIn(packet)) previewAge.start();
    }
    void requestLogin(Peer* peer, const Target& current, bool retry = false) {
        if (!peer || !peer->access.maySignIn() || peer->state() != QAbstractSocket::ConnectedState
            || owner || changed || stopping
            || (current.state != Console::Locked && current.state != Console::SignedOut)) return;
        if (current.state == Console::Locked && !legacyGrant.pending
            && !signInTarget(current, !current.sid.empty() && desktopGrantFor(current.sid) == bytes(config.desktopGrant))) return;
        if (retry && (retried || current != requested)) return;
        if (!retry && !peer->nativeSignIn() && lastSubmit.isValid() && !lastSubmit.hasExpired(30000)) {
            failed = true;
            return;
        }
        challenge = envelope.issue();
        if (challenge.isEmpty()) { failed = true; return; }
        if (!retry) {
            if (preview && preview != peer) preview->report(DesktopState::Manual);
            clearPreview();
            if (peer->nativeSignIn()) {
                peer->report(DesktopState::Waiting);
                preview = peer;
            }
        }
        requested = current;
        owner = peer;
        retried = retry;
        failed = false;
        timeout.start();
        peer->notify(MessageType::LOGIN_CHALLENGE, challenge);
    }
    void finish(LoginOutcome outcome = LoginOutcome::Interrupted) {
        auto* recipient = std::exchange(owner, nullptr);
        if (recipient && recipient == preview && outcome == LoginOutcome::Interrupted)
            withdrawn = challenge;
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
        clearPreview();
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
    DWORD attach(const Request& request, const Target& caller, ULONG pid) {
        const auto match = compareAccess(config, request);
        // 同码重试无需迁移。服务已落盘但前端未收到确认时也走此分支。
        if (match == ERROR_SUCCESS && legacyGrant.pending) {
            const auto result = restoreGrant(caller, true);
            if (result == ERROR_SUCCESS) lastQuery.invalidate();
            return result;
        }
        if (match != ERROR_REVISION_MISMATCH || request.nonce != 1) return match;
        if (legacyGrant.pending ? !legacyGrant.permits(caller.sid) : !permitted(caller))
            return ERROR_ACCESS_DENIED;
        AccessSettings next;
        const auto prepared = prepareAccessReplacement(config, legacyGrant, caller, request,
                                                       readConsoleRecord(caller), next);
        if (prepared != ERROR_SUCCESS) return prepared;
        // 用户记录读取期间可能发生锁屏、切换用户或进程退出。写入前再次核对身份。
        if (!frontend.matches(pid, bytes(request.device), caller) || consoleTarget() != caller
            || changed || stopping || awaitingUpdate) return ERROR_ACCESS_DENIED;
        const auto saved = saveSettings(next);
        if (saved != ERROR_SUCCESS) return saved;
        disconnectAll();
        config = next;
        legacyGrant = {};
        return ERROR_SUCCESS;
    }
    DWORD configure(const Request& request, const Target& caller) {
        AccessSettings next;
        const auto prepared = prepareAccess(config, request, next);
        if (prepared != ERROR_SUCCESS) return prepared;
        const bool initializing = config.mode != Mode::AccessCode;
        const auto previousPort = config.port;
        // 同码重试或仅改端口不能把已有桌面权限转移给另一用户。
        if (legacyGrant.pending) return ERROR_ACCESS_DENIED;
        if (initializing || config.port != next.port) {
            if (initializing) memcpy(next.desktopGrant, desktopGrantFor(caller.sid).constData(), sizeof(next.desktopGrant));
            const auto error = saveSettings(next);
            if (error) return error;
            disconnectAll();
            if (previousPort != next.port) listener.stopServer(true);
            config = next;
            legacyGrant = {};
            if (initializing) throttle.reset();
        }
        if (listener.isRunning() || listener.startServer(static_cast<quint16>(config.port)))
            return ERROR_SUCCESS;
        // 新端口不可用时只恢复原端口，保留首次初始化的识别码和桌面授权。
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
        return !changed && !stopping && validSettings(config) && listener.isRunning() && request.port == listener.serverPort()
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
    Reply inspect(HANDLE pipe, const Request& request) const {
        using ServiceStatus::Sync;
        const auto version = QCoreApplication::applicationVersion();
        const auto denied = ServiceStatus::describe(version, Sync::Denied);
        if (awaitingUpdate || changed || stopping) return ServiceStatus::describe(version, Sync::Busy);
        const auto caller = consoleTarget();
        ULONG pid{};
        // 终端是独立进程，不能占用已有 GUI 的绑定或重置连接、授权和限速状态。
        LocalFrontend query;
        if (!caller.isUnlockedConsole() || !localConsoleCaller(pipe)
            || !GetNamedPipeClientProcessId(pipe, &pid) || !query.bind(pid, bytes(request.device), caller)
            || consoleTarget() != caller || changed || stopping) return denied;
        if (config.mode != Mode::AccessCode || !validSettings(config))
            return ServiceStatus::describe(version, Sync::NotConfigured);
        if (legacyGrant.pending || !permitted(caller)) return denied;
        const auto sync = compareRecord(config, readConsoleRecord(caller));
        if (sync == Sync::Denied || !query.active(caller) || consoleTarget() != caller || changed || stopping)
            return denied;
        const auto port = listener.isListening() ? listener.QTcpServer::serverPort() : quint16{};
        return ServiceStatus::describe(version, sync, port);
    }
    void manage(HANDLE pipe, const Request& request, Reply& reply) {
        if (stopping) return;
        if (request.command == Command::Inspect) {
            reply = inspect(pipe, request);
            return;
        }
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
                reply.error = attach(request, caller, pid);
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
        if (request.command == Command::Query && request.nonce == PreviewQuery && !nonce) {
            offerPreview(pipe, reply);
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
        pending.reset();
        previewAge.invalidate();
        if (peer == preview) peer->report(requested.state == Console::Locked
            ? DesktopState::Unlocking : DesktopState::SigningIn);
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
        // 迁移前保留监听端口供升级健康检查，但远程连接和本机环回连接都不能进入握手。
        if (stopping || awaitingUpdate || !validSettings(config) || peers.size() >= 8) {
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
        peer->onCancel = [this, peer](const QByteArray& token) {
            // 取消仅绑定本连接尚未提交的挑战。登录画面的只读授权仍有效。
            if (owner != peer || nonce || !peer->nativeSignIn() || token.size() != 32 || token != challenge)
                return;
            finish();
            failed = false;
        };
        peer->onRequest = [this, peer](const QByteArray& token) {
            // 只有仍持有该登录会话的连接可请求一次全新挑战，绝不重用旧密钥。
            if (owner || nonce || peer != preview || !peer->nativeSignIn()
                || token.size() != 32 || token != withdrawn || target != requested
                || consoleTarget() != target) return;
            requestLogin(peer, target);
        };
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
            if (peer == preview) clearPreview();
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
        const bool enteredLogin = target != current && (current.state == Console::Locked
            || current.state == Console::SignedOut);
        if (event || target != current) {
            pending.reset();
            previewAge.invalidate();
            if (target != current && (!owner || requested != current)) clearPreview();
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
                    memcpy(updated.desktopGrant, desktopGrantFor(current.sid).constData(), 32);
                    if (!saveSettings(updated)) {
                        config = updated;
                        legacyGrant = {};
                    }
                    finish(permitted(current) ? LoginOutcome::Success : LoginOutcome::Interrupted);
                }
            }
        }
        // 已连接后再次锁屏或注销，只展示手动登录。窗口取消不会在轮询时重复创建挑战。
        if (enteredLogin && !owner && !preview) {
            for (auto* peer : peers) {
                if (!peer->nativeSignIn()) continue;
                requestLogin(peer, current);
                break;
            }
        }
        // 采集管道可以共享，但本机自连的权限不能传给外部连接。
        const auto viewers = peers;
        const auto remoteGrant = permitted(current);
        for (auto* peer : viewers) {
            if (!peer->access.mayView()) continue;
            if (peer == preview && !nonce && (current.state == Console::Locked || current.state == Console::SignedOut)) {
                if (!previewAllowed(current) || !previewAge.isValid() || previewAge.hasExpired(2200))
                    peer->report(DesktopState::NativeUnavailable);
            } else if (owner) peer->report(requested.state == Console::Locked ? DesktopState::Unlocking : DesktopState::SigningIn);
            else if (peer->desktopAllowed(frontend, current, remoteGrant)) {
                if (streaming) continue;
                if (!firstFrame.isValid()) firstFrame.start();
                peer->report(firstFrame.hasExpired(5000) ? DesktopState::CaptureUnavailable
                                                        : DesktopState::CaptureStarting);
            } else if (current.state == Console::Unlocked || (current.state == Console::Locked
                       && !legacyGrant.pending && desktopGrantFor(current.sid) != bytes(config.desktopGrant)))
                peer->report(DesktopState::OtherUser);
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
        pollPreview();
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
        firstFrame.invalidate();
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
        if ((validSettings(config) || needsAccessMigration(config))
            && !listener.startServer(static_cast<quint16>(config.port)))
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
        namespace Health = Unattended::ServiceHealth;
        if (argc > 3) return static_cast<int>(Health::ProbeExit::InvalidArguments);
        const auto embedded = QString::fromLatin1(APP_VERSION_STR);
        const auto expected = argc == 3 ? QString::fromLatin1(argv[2]) : embedded;
        return static_cast<int>(Health::probeUpdate(embedded, expected, Health::readHealth));
    }
    SERVICE_TABLE_ENTRYW table[] = {
        {const_cast<LPWSTR>(Unattended::ServiceName), Unattended::run}, {nullptr, nullptr}
    };
    return StartServiceCtrlDispatcherW(table) ? 0 : 1;
}
