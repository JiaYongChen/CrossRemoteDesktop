#include <algorithm>
#include <atomic>
#include <cstring>

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QFile>
#include <QtCore/QRandomGenerator>
#include <QtCore/QFileInfo>
#include <QtCore/QString>
#include <QtCore/QTimer>
#include <QtNetwork/QNetworkProxy>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>

#include <turbojpeg.h>

#include "common/config/AppPaths.h"
#include "common/config/NetworkConstants.h"
#include "common/logging/LoggingCategories.h"
#include "common/platform/ServiceIdentity.h"
#include "server/service/TcpServer.h"
#include "AgentChannel.h"
#include "ConsoleRecord.h"
#include "ControlPipe.h"
#include "Peer.h"
#include "ServiceHealth.h"
#include "ServiceStartup.h"
#include "SignInFrame.h"
#include "UpdatePolicy.h"

namespace Unattended {
namespace {
using ServiceStartup::Failure;

std::atomic<bool> stopping{};
std::atomic<bool> changed{};
SERVICE_STATUS_HANDLE statusHandle{};

void reportStatus(DWORD state, Failure failure = Failure::Success) {
    auto status = ServiceStartup::status(state, failure);
    SetServiceStatus(statusHandle, &status);
}

DWORD WINAPI control(DWORD command, DWORD, void*, void*) {
    if (command == SERVICE_CONTROL_SHUTDOWN || command == SERVICE_CONTROL_STOP) {
        stopping = true;
        reportStatus(SERVICE_STOP_PENDING);
    } else if (command == SERVICE_CONTROL_SESSIONCHANGE) {
        // 通知只用于撤销旧快照。Windows 可将任意新会话或原会话附着到物理控制台。
        changed = true;
    } else if (command != SERVICE_CONTROL_INTERROGATE) return ERROR_CALL_NOT_IMPLEMENTED;
    return NO_ERROR;
}
}

class Service final : public QObject {
    ControlPipe local;
    AgentChannel agent;
    LocalFrontend frontend;
    bool awaitingUpdate = true;
    LoginThrottle throttle;
    TcpServer listener;
    QList<Peer*> peers;
    QTimer timer;
    Target target;
    QElapsedTimer lastQuery;
    QElapsedTimer firstFrame;
    AccessSettings config;
    LegacyDesktopGrant legacyGrant;
    Peer* preview{};
    QElapsedTimer previewAge;
    QElapsedTimer pendingSince;
    SignInSection pending;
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
        return !legacyGrant.pending && permitsDesktop(config, current);
    }
    bool stillAttached() {
        if (changed || stopping) return false;
        // 事件可能比实际切换晚到。发现变化后，先停掉旧通道，再由下一轮 refresh 重新授权。
        if (consoleTarget() != target) changed = true;
        return !changed && !stopping;
    }
    bool previewAllowed() const {
        return preview && preview->nativeSignIn()
            && !legacyGrant.pending && !changed && !stopping && !awaitingUpdate
            && permitsPreview(config, target) && !changed && !stopping;
    }
    void clearPreview() {
        pending.reset();
        previewAge.invalidate();
        preview = nullptr;
    }
    void offerPreview(HANDLE pipe, Reply& reply) {
        if (pending.frame || !preview || !verifiedLogonUI(pipe, target.session) || !previewAllowed()) return;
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
        if (!preview || changed || stopping) { pending.reset(); return; }
        const auto ready = InterlockedCompareExchange(&pending.frame->ready, 0, 0);
        const auto expired = pendingSince.hasExpired(1200);
        if (!ready && !expired) return;
        QByteArray packet;
        if (ready == 1 && !expired && previewAllowed())
            packet = encodePreview(*pending.frame);
        if (ready) SecureZeroMemory(pending.frame, sizeof(SignInFrame));
        pending.reset();
        if (!previewAllowed()) return;
        if (packet.isEmpty()) {
            previewAge.invalidate();
            preview->report(DesktopState::NativeUnavailable);
            return;
        }
        if (preview->presentSignIn(packet)) previewAge.start();
    }
    void disconnectAll() {
        clearPreview();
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
        if (request.command == Command::Query && request.nonce == PreviewQuery)
            offerPreview(pipe, reply);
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
        };
        peer->onInput = [this, peer](const QByteArray& packet) {
            if (streaming && peer->desktopAllowed(frontend, target, permitted(target)) && stillAttached())
                agent.sendInput(packet);
        };
        peer->onClipboard = [this, peer](quint64 subscription, const QByteArray& packet) {
            // 旧会话由 stop 释放，不能为了退订而刷写旧会话的输入队列。
            if (!streaming || !stillAttached()) return;
            if (!peer->subscription() || (peer->subscription() == subscription
                && peer->desktopAllowed(frontend, target, permitted(target)))) agent.sendInput(packet, subscription);
        };
        connect(peer, &QSslSocket::disconnected, this, [this, peer] {
            peer->unsubscribe();
            if (peer == preview) clearPreview();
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
            // 即使新旧会话属于同一用户，也不得复用采集进程、输入或剪贴板订阅。
            clearPreview();
            agent.stop();
            streaming = false;
            firstFrame.invalidate();
            target = current;
        }

        // 预览只绑定一个主动连接，桌面授权和仅查看属性独立于预览。
        if (preview && !previewAllowed()) clearPreview();
        if (!preview && !legacyGrant.pending && !changed && !stopping
            && (current.state == Console::SignedOut || current.state == Console::Locked)) {
            const auto it = std::find_if(peers.cbegin(), peers.cend(), [](const Peer* peer) {
                return peer->nativeSignIn();
            });
            if (it != peers.cend() && permitsPreview(config, current)) preview = *it;
        }
        const auto viewers = peers;
        const auto remoteGrant = permitted(current);
        for (auto* peer : viewers) {
            if (!peer->access.mayView()) continue;
            if (peer == preview) {
                if (!previewAge.isValid() || previewAge.hasExpired(2200))
                    peer->report(DesktopState::NativeUnavailable);
            } else if (peer->desktopAllowed(frontend, current, remoteGrant)) {
                if (streaming) continue;
                if (!firstFrame.isValid()) firstFrame.start();
                peer->report(firstFrame.hasExpired(5000) ? DesktopState::CaptureUnavailable
                                                        : DesktopState::CaptureStarting);
            } else if (current.state == Console::Unlocked || (current.state == Console::Locked
                       && !legacyGrant.pending && !matchesGrant(config, current.sid))) {
                peer->report(DesktopState::OtherUser);
            } else if (current.state == Console::Unavailable) {
                peer->report(DesktopState::SessionUnavailable);
            } else {
                peer->report(DesktopState::Waiting);
            }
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
        // receive 也会启动 Agent、刷写排队输入，因此读帧前后都要核对控制台。
        if (!viewing || !stillAttached()) {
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
        if (frame.isEmpty() || !stillAttached()) return;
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
    [[nodiscard]] Failure start() {
        const auto deployment = UpdatePolicy::registeredDeployment();
        if (!deployment.valid() || deployment.service.compare(
                QCoreApplication::applicationFilePath(), Qt::CaseInsensitive) != 0
            || !AppPaths::safeChain(deployment.service)) return Failure::Deployment;
        if (!local.start()) return Failure::ControlPipe;
        const auto serviceDir = QFileInfo(deployment.service).absoluteDir();
        awaitingUpdate = UpdatePolicy::awaitingUpdate(serviceDir);
        auto maintenance = UpdatePolicy::Maintenance::Regular;
        UpdatePolicy::FrontendHandles pinnedFrontend;
        if (!deployment.development() && awaitingUpdate) {
            // An attribute lookup failure also blocks access, but it must
            // never authorize a migration from a configurable directory.
            maintenance = UpdatePolicy::maintenanceKind(serviceDir);
            if (maintenance == UpdatePolicy::Maintenance::Invalid
                || (maintenance == UpdatePolicy::Maintenance::Split && deployment.migrateLegacy))
                return Failure::Transaction;
            if (!deployment.matchesFrontend(deployment.frontend, &pinnedFrontend)) return Failure::FrontendPath;
            const auto approved = UpdatePolicy::registeredFrontend();
            if (approved.size() != 32 || UpdatePolicy::frontendDigest(deployment.frontend) != approved)
                return Failure::FrontendDigest;
        }
        AccessSettings saved;
        const auto result = readSettings(saved, legacyGrant);
        if (result == ERROR_SUCCESS) config = saved;
        else if (result != ERROR_FILE_NOT_FOUND && result != ERROR_PATH_NOT_FOUND) {
            qCCritical(lcServer) << "Cannot read unattended access policy" << result;
            return Failure::AccessSettings;
        }
        QSslCertificate cert;
        QSslKey key;
        const auto store = ServiceIdentity::directory(AppPaths::knownFolder(FOLDERID_ProgramData),
                                                       deployment.development());
        const auto storeHandle = ServiceIdentity::pinItem(store, true);
        if (!storeHandle) return Failure::StoreDirectory;
        const auto file = store + "/identity.bin";
        // A normal installed startup is independent of the frontend drive.
        const auto old = deployment.legacyStore(maintenance);
        QStringList previous;
        ServiceIdentity::Item oldHandle, legacyHandle;
        // The split marker certifies that MSI found the old identity. Its
        // disappearance must not turn a migration into a fresh installation.
        const bool split = maintenance == UpdatePolicy::Maintenance::Split;
        if ((split || !old.isEmpty()) && !AppPaths::safeChain(old)) return Failure::FormerStoreDirectory;
        if (split || (!old.isEmpty() && QFileInfo::exists(old))) {
            oldHandle = ServiceIdentity::pinItem(old, true);
            if (!oldHandle) return Failure::FormerStoreDirectory;
            const auto identity = old + "/identity.bin";
            if (AppPaths::linked(identity)) return Failure::SourceAccess;
            if (split || QFileInfo::exists(identity)) previous << identity;
        }
        if (deployment.migrateLegacy && awaitingUpdate) {
            // The historical service ran under LocalSystem, not the logged-in user.
            const auto legacy = AppPaths::localProfile();
            legacyHandle = ServiceIdentity::pinItem(legacy, true);
            if (!legacyHandle) return Failure::LegacyProfile;
            previous << legacy + "/identity.bin";
        }
        const auto pinIdentity = [](const QString& path) { return ServiceIdentity::pinItem(path, false); };
        const auto state = ServiceIdentity::restore(file, previous, result == ERROR_SUCCESS
                                                     || deployment.migrateLegacy, cert, key, pinIdentity);
        if (state == ServiceIdentity::State::Missing) {
            if (!listener.generateSelfSignedCertificate()) return Failure::GenerateCertificate;
            if (!ServiceIdentity::publish(file, listener.sslCertificate(), listener.sslPrivateKey()))
                return Failure::PublishIdentity;
            const auto item = pinIdentity(file);
            if (!item || !loadIdentity(cert, key, file) || cert != listener.sslCertificate()
                || key != listener.sslPrivateKey()) return Failure::PublishIdentity;
        } else if (state != ServiceIdentity::State::Ready) {
            const auto failure = ServiceStartup::identityFailure(state);
            qCCritical(lcServer) << "Service identity could not be migrated" << static_cast<DWORD>(failure);
            return failure;
        } else listener.setIdentity(cert, key);
        connect(&listener, &TcpServer::newClientConnection, this, &Service::accept);
        if ((validSettings(config) || needsAccessMigration(config))
            && !listener.startServer(static_cast<quint16>(config.port)))
            qCWarning(lcServer) << "Unattended listener unavailable";
        connect(&timer, &QTimer::timeout, this, &Service::poll);
        timer.start(10);
        return Failure::Success;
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
    auto error = Failure::Other;
    {
        QCoreApplication app(argc, argv);
        QCoreApplication::setApplicationVersion(QString::fromLatin1(APP_VERSION_STR));
        QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
        Service service;
        error = service.start();
        if (error == Failure::Success) {
            reportStatus(SERVICE_RUNNING);
            if (app.exec() != 0) error = Failure::Other;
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
