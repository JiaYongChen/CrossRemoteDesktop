#include "SettingsManager.h"

#include <memory>
#include <utility>

#include <QtCore/QByteArray>
#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>
#include <QtCore/QLockFile>
#include <QtCore/QMetaType>
#include <QtCore/QMutexLocker>
#include <QtCore/QRegularExpression>
#include <QtCore/QSaveFile>
#include <QtCore/QSet>
#include <QtCore/QSettings>
#include <QtCore/QStringList>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtCore/QUuid>
#include <QtCore/QVariant>

#include "common/config/AppPaths.h"
#include "common/config/ConnectionHistory.h"
#include "common/config/LocalAccessCode.h"
#include "common/config/NetworkConstants.h"
#include "common/config/RemoteAccessSettings.h"
#include "common/crypto/PasswordCrypto.h"
#include "common/logging/LoggingCategories.h"

namespace {

constexpr char TrustedCertsKey[] = "trusted_certs";

// Windows 上短暂占用目标文件会阻止原子替换。只重试提交阶段的重命名错误，
// 始终使用同一份密文，不回退到截断写入，也不在失败后重新生成识别码。
bool writeAtomically(const QString& path, const QByteArray& bytes)
{
#ifdef Q_OS_WIN
    int retries = 2;
#endif
    for (;;) {
        QSaveFile file(path);
        if (file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size()) {
            if (file.commit()) return true;
#ifdef Q_OS_WIN
            if (file.error() == QFileDevice::RenameError && retries-- > 0) {
                QThread::msleep(20);
                continue;
            }
#endif
        }
        qCWarning(lcCoreConfig) << "SettingsManager: Failed to save file" << path << file.errorString();
        return false;
    }
}

// 旧配置结构出错时中止。已确认旧用户但密码本身损坏时，交给初始化流程恢复。
std::optional<QString> legacyCode(const QJsonObject& server)
{
    const auto flag = server.value("passwordEnabled");
    const auto user = server.value("username");
    const auto secret = server.value("password");
    if ((!flag.isUndefined() && !flag.isBool()) || (!user.isUndefined() && !user.isString())
        || (!secret.isUndefined() && !secret.isString())) return std::nullopt;
    if (user.toString().isEmpty() && secret.toString().isEmpty() && !flag.toBool()) return QString{};
    const auto name = user.toString();
    if (name.isEmpty() || name.trimmed() != name || name.contains(QChar())
        || !name.isValidUtf16() || name.toUtf8().size() > 256) return std::nullopt;
    if (!flag.toBool(true)) return QString{};
    return PasswordCrypto::decrypt(name, secret.toString());
}
} // namespace

// ============================================================
// 构造 / 析构
// ============================================================

SettingsManager::SettingsManager(const QString &filePath, QObject *parent)
    : QObject(parent)
{
    m_filePath = filePath.isEmpty() ? AppPaths::configFile() : filePath;

#ifdef Q_OS_WIN
    // 仅本次运行的配置使用其独立识别码。自定义路径（例如测试）继续使用内嵌记录。
    if (m_filePath == AppPaths::configFile()) {
        m_codeFile = LocalAccessCode::userFile();
    }
#endif

    // 去抖保存定时器（500ms）
    m_saveTimer = new QTimer(this);
    m_saveTimer->setSingleShot(true);
    m_saveTimer->setInterval(500);
    connect(m_saveTimer, &QTimer::timeout, this, &SettingsManager::save);
}

SettingsManager::~SettingsManager()
{
    if (m_isModified) {
        save();
    }
}

// ============================================================
// 加载 / 保存
// ============================================================

bool SettingsManager::load()
{
    QMutexLocker locker(&m_mutex);
    if (m_filePath.isEmpty()) {
        m_loadFailed = true;
        return false;
    }

    QFileInfo fi(m_filePath);
    if (!fi.exists()) {
        m_loadFailed = false;
        // JSON 不存在：仅默认配置路径执行一次性遗留迁移（生产首跑的设计内行为）。
        // 任意其他路径（测试夹具等）绝不触碰宿主机全局遗留存储——
        // 迁移成功落盘会武装 clearLegacyQSettings()，永久擦除宿主机真实遗留设置
        const bool isDefaultPath = !AppPaths::besideExecutable && m_filePath == AppPaths::configFile();
        bool migrated = false;
        if (isDefaultPath) {
            // 迁移路径沿用旧组织名和应用名，不能随品牌变化。
            QSettings old(QStringLiteral("CrossRemoteDesktop"), QStringLiteral("Cross Remote Desktop"));
            const auto legacy = readLegacySettings(old);
            if (!legacy) {
                m_loadFailed = true;
                m_pendingLegacyCleanup = false;
                qCCritical(lcCoreConfig) << "SettingsManager: Cannot read legacy settings, migration cancelled";
                return false;
            }
            if (!legacy->isEmpty()) {
                m_root = *legacy;
                migrated = true;
            }
        }
        m_isModified = true;
        // 旧数据清理延迟到任意一次 saveLocked() 成功后执行（见 saveLocked 尾部），
        // 保证"新 JSON 落盘成功才销毁旧数据"在首次写盘失败、后续去抖/析构保存成功时依然闭环
        m_pendingLegacyCleanup = migrated;
        // 调用者已持锁，用内部版本避免死锁；成功时会顺带清理旧 QSettings（见 saveLocked()）
        const bool persisted = saveLocked();
        if (migrated && !persisted) {
            qCWarning(lcCoreConfig) << "SettingsManager: Failed to persist migrated config,"
                                    << "legacy QSettings data kept until next successful save";
        }
        return true;
    }

    // 只在整个配置读取成功后解除保护。主题、历史记录等自动保存不能清掉损坏文件里的访问保护。
    m_loadFailed = true;
    QFile file(m_filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        qCWarning(lcCoreConfig) << "SettingsManager: Cannot open config file for reading:"
                                << m_filePath;
        return false;
    }

    QJsonParseError parseError;
    const auto bytes = file.readAll();
    if (file.error() != QFileDevice::NoError) {
        qCCritical(lcCoreConfig) << "SettingsManager: Cannot read config file" << m_filePath;
        return false;
    }
    QJsonDocument doc = QJsonDocument::fromJson(bytes, &parseError);
    file.close();

    if (parseError.error != QJsonParseError::NoError) {
        qCCritical(lcCoreConfig) << "SettingsManager: JSON parse error:"
                                 << parseError.errorString();
        return false;
    }

    if (!doc.isObject() || (doc.object().contains("Server") && !doc.object().value("Server").isObject())) {
        qCCritical(lcCoreConfig) << "SettingsManager: Invalid config root or Server object";
        return false;
    }

    m_root = doc.object();
    const auto stored = m_root.value("ConnectionHistory").toArray();
    ConnectionHistory history;
    const bool converted = history.load(stored);
    if (converted) {
        const auto migrated = history.saveChecked();
        if (!migrated) return false;
        m_root["ConnectionHistory"] = *migrated;
    }
    m_loadFailed = false;
    m_isModified = converted;
    if (converted && !saveLocked()) {
        // Windows 的独立识别码不依赖应用目录可写。历史已在内存中清理，待下次保存重试。
        if (m_codeFile.isEmpty()) {
            m_loadFailed = true;
            return false;
        }
        qCWarning(lcCoreConfig) << "Cannot persist migrated history in application configuration";
    }
    qCInfo(lcCoreConfig) << "SettingsManager: Loaded config from" << m_filePath;
    return true;
}

bool SettingsManager::loadFailed() const
{
    QMutexLocker locker(&m_mutex);
    return m_loadFailed;
}

LocalAccessCode::Result SettingsManager::codeRecordLocked(QString *legacy) const
{
    const auto field = m_root.value("Server");
    const auto initialized = field.toObject().value("accessCodeInitialized");
    if (m_loadFailed || (!field.isUndefined() && !field.isObject())
        || (!initialized.isUndefined() && !initialized.toBool()))
        return {LocalAccessCode::State::ReadError, {}};
    return LocalAccessCode::readRecord(field.toObject(), m_codeFile, legacy);
}

std::optional<QString> SettingsManager::accessCode() const
{
    QMutexLocker locker(&m_mutex);
    const auto result = codeRecordLocked();
    if (result.state != LocalAccessCode::State::Available) return std::nullopt;
    return result.record.mid(1);
}

bool SettingsManager::accessCodePending() const
{
    QMutexLocker locker(&m_mutex);
    return codeRecordLocked().record.startsWith('P');
}

bool SettingsManager::initializeAccessCode()
{
    return commitAccessCode(CodeAction::Initialize);
}

bool SettingsManager::confirmAccessCode(const QString &expectedCode)
{
    return commitAccessCode(CodeAction::Confirm, expectedCode);
}

bool SettingsManager::commitAccessCode(CodeAction action, const QString &expectedCode)
{
    QMutexLocker locker(&m_mutex);
    using LocalAccessCode::State;
    if (m_loadFailed) return false;
    std::unique_ptr<QLockFile> guard;
    if (!m_codeFile.isEmpty()) {
        if (!QDir().mkpath(QFileInfo(m_codeFile).absolutePath())) return false;
        guard = std::make_unique<QLockFile>(m_codeFile + QStringLiteral(".lock"));
        if (!guard->tryLock(1000)) return false;
    } else if (action == CodeAction::Initialize && !m_isModified
               && codeRecordLocked().state != State::Available) {
        // 识别码内嵌于 JSON 时，另一个实例可能已经完成了生成或迁移。
        // 加锁后重新读取最新配置，避免从同一份旧快照生成第二个新码。
        guard = std::make_unique<QLockFile>(m_filePath + QStringLiteral(".lock"));
        m_loadFailed = true;
        if (!guard->tryLock(1000)) return false;
        QFile file(m_filePath);
        if (!file.open(QIODevice::ReadOnly)) return false;
        const auto latest = QJsonDocument::fromJson(file.readAll());
        const auto server = latest.object().value("Server");
        if (file.error() != QFileDevice::NoError || !latest.isObject()
            || (!server.isUndefined() && !server.isObject())) return false;
        m_root = latest.object();
        m_loadFailed = false;
    }
    const auto previous = m_root.value("Server");
    auto server = previous.toObject();
    QString previousCode;
    const auto before = codeRecordLocked(&previousCode);
    if (before.state != State::Available && before.state != State::Uninitialized
        && before.state != State::DecryptionFailed) return false;
    auto record = before.record;
    QByteArray proof;
    bool recovery = false;
    if (action == CodeAction::Confirm) {
        if (before.state != State::Available) return false;
        if (expectedCode.isEmpty() ? (before.recovery || !before.migrationProof.isEmpty())
                                   : expectedCode != record.mid(1)) return false;
        record[0] = 'A';
    } else if (before.state == State::Available) {
        // 服务尚未确认时重启，沿用同一待确认记录，避免反复生成。
        proof = before.migrationProof;
        recovery = before.recovery;
    } else {
        bool hadRecord = before.state == State::DecryptionFailed || server.contains("accessCodeInitialized");
        if (!hadRecord) {
            const auto legacy = legacyCode(server);
            if (!legacy) return false;
            previousCode = *legacy;
            hadRecord = !server.value("username").toString().isEmpty()
                     && server.value("passwordEnabled").toBool(true);
        }
        if (RemoteAccessSettings::validCode(previousCode)) {
            record = 'A' + previousCode;
        } else {
            const auto replacement = RemoteAccessSettings::generate();
            record = 'P' + replacement;
            if (RemoteAccessSettings::validLegacyCode(previousCode))
                proof = LocalAccessCode::migrationProof(previousCode, replacement);
            else
                recovery = hadRecord;
        }
    }

    if (record != before.record || (!m_codeFile.isEmpty() && !QFileInfo::exists(m_codeFile))) {
        auto stored = record;
        if (!proof.isEmpty()) {
            stored[0] = 'M';
            stored += QString::fromLatin1(proof.toHex());
        } else if (recovery) {
            stored[0] = 'R';
        }
        const auto ciphertext = PasswordCrypto::seal(LocalAccessCode::Purpose, stored);
        if (ciphertext.isEmpty()) return false;
        if (m_codeFile.isEmpty()) {
            server["accessCode"] = ciphertext;
        } else if (!writeAtomically(m_codeFile, ciphertext.toLatin1())) return false;
    }
    if (!m_codeFile.isEmpty()) server.remove("accessCode");
    server["accessCodeInitialized"] = true;
    server.remove("username");
    server.remove("password");
    server.remove("passwordEnabled");
    if (server != previous.toObject()) {
        m_root["Server"] = server;
        if (!saveLocked()) {
            m_root.insert("Server", previous);
            if (m_codeFile.isEmpty()) return false;
            // 独立的 DPAPI 记录已原子落盘。应用目录只读时保留原文件，下一次启动继续清理旧字段。
            qCWarning(lcCoreConfig) << "Cannot update legacy access fields in application configuration";
        }
    }
    guard.reset();
    locker.unlock();
    if (record.mid(1) != before.record.mid(1)) emit remoteAccessChanged();
    return true;
}

bool SettingsManager::save()
{
    QMutexLocker locker(&m_mutex);
    if (m_loadFailed) return false;
    if (!m_isModified) {
        // 无修改：停掉可能武装的去抖定时器，跳过冗余的整份写盘
        // （写穿调用后去抖定时器仍会到期触发，届时经此早退，避免二次全量重写）
        if (m_saveTimer) {
            m_saveTimer->stop();
        }
        return true;
    }
    return saveLocked();
}

bool SettingsManager::saveLocked()
{
    // 确保目标目录存在（调用者已持有 m_mutex）
    QFileInfo fi(m_filePath);
    QDir().mkpath(fi.absolutePath());

    if (!writeAtomically(m_filePath, QJsonDocument(m_root).toJson(QJsonDocument::Indented))) return false;

    m_isModified = false;

    // 迁移数据已确认落盘 → 此时销毁旧 QSettings 数据才是安全的
    if (m_pendingLegacyCleanup) {
        m_pendingLegacyCleanup = false;
        clearLegacyQSettings();
    }

    return true;
}

// ============================================================
// 基本存取（支持 "Group/key" 两层路径）
// ============================================================

void SettingsManager::setValue(const QString &key, const QVariant &value)
{
    QMutexLocker locker(&m_mutex);

    QStringList parts = key.split('/');
    if (parts.size() < 2) {
        m_root[key] = QJsonValue::fromVariant(value);
    } else {
        QJsonObject group = m_root.value(parts[0]).toObject();
        group[parts[1]] = QJsonValue::fromVariant(value);
        m_root[parts[0]] = group;
    }

    m_isModified = true;
    scheduleSave();
}

QVariant SettingsManager::value(const QString &key, const QVariant &defaultValue) const
{
    QMutexLocker locker(&m_mutex);

    QStringList parts = key.split('/');
    if (parts.size() < 2) {
        return m_root.contains(key)
            ? m_root.value(key).toVariant()
            : defaultValue;
    }

    QJsonObject group = m_root.value(parts[0]).toObject();
    QString field = parts[1];
    return group.contains(field)
        ? group.value(field).toVariant()
        : defaultValue;
}

void SettingsManager::remove(const QString &key)
{
    QMutexLocker locker(&m_mutex);

    QStringList parts = key.split('/');
    if (parts.size() < 2) {
        m_root.remove(key);
    } else {
        QJsonObject group = m_root.value(parts[0]).toObject();
        group.remove(parts[1]);
        m_root[parts[0]] = group;
    }

    m_isModified = true;
    scheduleSave();
}

// ============================================================
// 便捷类型方法
// ============================================================

void SettingsManager::setString(const QString &key, const QString &value)
{
    setValue(key, value);
}

QString SettingsManager::getString(const QString &key, const QString &defaultValue) const
{
    return value(key, defaultValue).toString();
}

void SettingsManager::setInt(const QString &key, int value)
{
    setValue(key, value);
}

int SettingsManager::getInt(const QString &key, int defaultValue) const
{
    return value(key, defaultValue).toInt();
}

void SettingsManager::setBool(const QString &key, bool value)
{
    setValue(key, value);
}

bool SettingsManager::getBool(const QString &key, bool defaultValue) const
{
    return value(key, defaultValue).toBool();
}

// ============================================================
// 连接历史
// ============================================================

QJsonArray SettingsManager::connectionHistory() const
{
    QMutexLocker locker(&m_mutex);
    return m_root.value("ConnectionHistory").toArray();
}

void SettingsManager::setConnectionHistory(const QJsonArray &entries)
{
    QMutexLocker locker(&m_mutex);
    m_root["ConnectionHistory"] = entries;
    m_isModified = true;
    scheduleSave();
}

// ============================================================
// 显式导入配置，只合并选中的用户偏好和远端连接
// ============================================================

QString SettingsManager::dataDirectory() const
{
    return QFileInfo(m_filePath).absolutePath();
}

std::optional<SettingsManager::ImportResult> SettingsManager::importConfig(
    const QString& source, const ImportOptions& options)
{
    constexpr qint64 maxSize = 16 * 1024 * 1024;
    QFile file(source);
    if (!QFileInfo(source).isFile() || QFileInfo(source) == QFileInfo(m_filePath)
        || AppPaths::linked(source) || !file.open(QIODevice::ReadOnly) || file.size() > maxSize)
        return std::nullopt;
    const auto bytes = file.read(maxSize + 1);
    if (bytes.size() > maxSize || file.error() != QFileDevice::NoError) return std::nullopt;
    const auto document = QJsonDocument::fromJson(bytes);
    if (!document.isObject()) return std::nullopt;
    const auto incoming = document.object();

    QMutexLocker lock(&m_mutex);
    if (m_loadFailed || AppPaths::linked(m_filePath)) return std::nullopt;
    QLockFile guard(m_filePath + QStringLiteral(".lock"));
    if (!guard.tryLock(500)) return std::nullopt;
    auto candidate = m_root;
    ImportResult result;
    if (options.history && incoming.contains("ConnectionHistory")) {
        const auto list = incoming.value("ConnectionHistory");
        if (!list.isArray() || list.toArray().size() > 4096) return std::nullopt;
        auto merged = m_root.value("ConnectionHistory").toArray();
        const auto endpoint = [](const QString& host, int port) {
            return QString::number(port) + '/' + host.trimmed().toLower();
        };
        QSet<QString> seen;
        for (const auto& row : std::as_const(merged)) {
            const auto obj = row.toObject();
            seen.insert(endpoint(obj.value("host").toString(),
                                 obj.value("port").toInt(NetworkConstants::DefaultServerPort)));
        }
        const QRegularExpression validHost(QStringLiteral("^[\\p{L}\\p{N}_.:%-]{1,253}\\z"));
        const QRegularExpression unsafeName(QStringLiteral("[<>\\p{Cc}\\p{Cf}]"));
        for (auto row : list.toArray()) {
            auto obj = row.toObject();
            const auto host = obj.value("host").toString();
            const auto port = obj.value("port").toInt(obj.contains("port") ? 0 : NetworkConstants::DefaultServerPort);
            const auto key = endpoint(host, port);
            if (!validHost.match(host).hasMatch() || port < 1 || port > 65535 || seen.contains(key)) {
                ++result.skipped;
                continue;
            }
            if (!options.remoteCodes) {
                obj.remove("password");
                obj.remove("username");
                obj.remove("rememberAccessCode");
                obj.remove("accessCode");
            }
            ConnectionHistory entry;
            entry.load({obj});
            if (entry.entries().isEmpty()) {
                ++result.skipped;
                continue;
            }
            auto record = entry.entries().first();
            auto& p = record.params;
            p.hostname = p.hostname.left(256);
            if (unsafeName.match(p.hostname).hasMatch()) p.hostname = host;
            p.windowWidth = qBound(320, p.windowWidth, 16384);
            p.windowHeight = qBound(200, p.windowHeight, 16384);
            if (p.colorDepth != 16 && p.colorDepth != 24) p.colorDepth = 32;
            p.imageQuality = qBound(1, p.imageQuality, 100);
            p.connectionTimeout = qBound(1000, p.connectionTimeout, 300000);
            p.reconnectInterval = qBound(1000, p.reconnectInterval, 300000);
            // Re-encode known fields only. The load/write-back fallback for an
            // undecryptable foreign credential must never cross profiles.
            if (p.rememberAccessCode) ++result.codes;
            entry.addOrUpdate(record);
            const auto encoded = entry.saveChecked();
            if (!encoded || encoded->size() != 1) return std::nullopt;
            merged.append(encoded->first());
            seen.insert(key);
            ++result.added;
        }
        if (result.added) candidate["ConnectionHistory"] = merged;
    }
    const auto copy = [&](const QString& section, const QString& key, QJsonValue value) {
        auto group = candidate.value(section).toObject();
        group.insert(key, value);
        candidate.insert(section, group);
    };
    if (options.preferences) {
        const auto language = incoming.value("General").toObject().value("language").toString();
        const auto ui = incoming.value("UI").toObject();
        const auto theme = ui.value("theme").toString();
        if (language == "zh_CN" || language == "en_US") copy("General", "language", language);
        if (theme == "dark" || theme == "light") copy("UI", "theme", theme);
        if (ui.value("closeToTray").isBool()) copy("UI", "closeToTray", ui.value("closeToTray"));
    }
    if (options.listenPort) {
        const auto port = incoming.value("Server").toObject().value("listenPort");
        if (!port.isUndefined()) {
            if (port.toInt() < 1 || port.toInt() > 65535) return std::nullopt;
            copy("Server", "listenPort", port);
        }
    }
    if (candidate == m_root) return result;
    // Refuse a stale snapshot if another process has modified the file.
    // Preserve exact file bytes when there are no pending in-memory changes.
    QByteArray backupBytes;
    if (m_isModified) {
        backupBytes = QJsonDocument(m_root).toJson();
    } else {
        QFile live(m_filePath);
        if (!live.open(QIODevice::ReadOnly)) return std::nullopt;
        backupBytes = live.readAll();
        const auto previous = QJsonDocument::fromJson(backupBytes);
        if (live.error() != QFileDevice::NoError || !previous.isObject() || previous.object() != m_root)
            return std::nullopt;
    }
    result.backup = QDir(dataDirectory()).filePath(QStringLiteral("config.before-import-%1-%2.json")
        .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-hhmmss")),
             QUuid::createUuid().toString(QUuid::Id128).left(10)));
    if (!writeAtomically(result.backup, backupBytes)
        || !writeAtomically(m_filePath, QJsonDocument(candidate).toJson())) return std::nullopt;
    m_root = candidate;
    m_isModified = false;
    m_saveTimer->stop();
    return result;
}

// ============================================================
// 按端点保存的服务端证书（PEM）
// ============================================================

QJsonValue SettingsManager::trustedCertificatePem(const QString &endpoint) const
{
    QMutexLocker locker(&m_mutex);
    const auto entries = m_root.value(TrustedCertsKey);
    if (m_loadFailed || (!entries.isUndefined() && !entries.isObject())) return QJsonValue::Null;
    return entries.toObject().value(endpoint);
}

bool SettingsManager::replaceTrustedCertificatePem(const QString &endpoint, const QJsonValue &expected,
                                                   const QJsonValue &replacement)
{
    QMutexLocker locker(&m_mutex);
    const auto group = m_root.value(TrustedCertsKey);
    const auto matches = [&](const QJsonValue &certs) {
        return (certs.isUndefined() || certs.isObject()) && certs.toObject().value(endpoint) == expected;
    };
    if (m_loadFailed || !matches(group)) return false;

    // 其他实例可能也在换证。锁内核对磁盘快照，只更新证书，保留其他设置及待保存的修改。
    QLockFile guard(m_filePath + QStringLiteral(".lock"));
    if (expected != replacement && !guard.tryLock()) return false;
    QFile file(m_filePath);
    if (!file.open(QIODevice::ReadOnly)) return false;
    const auto current = QJsonDocument::fromJson(file.readAll());
    if (file.error() != QFileDevice::NoError || !current.isObject()) return false;
    file.close();
    auto latest = current.object();
    const auto saved = latest.value(TrustedCertsKey);
    if (!matches(saved)) return false;
    if (expected == replacement) return true;
    auto entries = saved.toObject();
    entries.insert(endpoint, replacement);
    latest.insert(TrustedCertsKey, entries);
    if (!writeAtomically(m_filePath, QJsonDocument(latest).toJson(QJsonDocument::Indented))) return false;
    // 写盘成功前不触碰内存快照，避免失败的新证书被定时器或析构函数补写。
    m_root.insert(TrustedCertsKey, entries);
    return true;
}

// ============================================================
// 去抖保存
// ============================================================

void SettingsManager::scheduleSave()
{
    if (!m_saveTimer) {
        return;
    }
    if (m_saveTimer->thread() == QThread::currentThread()) {
        if (!m_saveTimer->isActive()) {
            m_saveTimer->start();
        }
        return;
    }
    // 跨线程写入（如服务端在 TcpListener 工作线程持久化证书）：
    // QTimer::start() 只能在定时器属主线程调用，否则 Qt 拒绝启动、保存丢失
    // （"Timers cannot be started from another thread"）——投递回属主线程启动
    QMetaObject::invokeMethod(this, [this]() {
        if (m_saveTimer && !m_saveTimer->isActive()) {
            m_saveTimer->start();
        }
    }, Qt::QueuedConnection);
}

// ============================================================
// 旧数据迁移（仅执行一次）
// ============================================================

namespace {
/** 安全读取旧 QSettings 字符串值 */
QString oldStr(QSettings &s, const QString &key, const QString &def = {})
{
    return s.value(key, def).toString();
}
} // anonymous namespace

std::optional<QJsonObject> SettingsManager::readLegacySettings(QSettings &old)
{
    const auto keys = old.allKeys();
    if (old.status() != QSettings::NoError) return std::nullopt;
    if (keys.isEmpty()) {
        qCInfo(lcCoreConfig) << "SettingsManager: No old QSettings data, starting fresh";
        return QJsonObject{};
    }

    qCInfo(lcCoreConfig) << "SettingsManager: Migrating from QSettings to JSON...";
    QJsonObject root;

    // ── 读取 General ──
    {
        QJsonObject general;
        general["language"] = oldStr(old, "General/language", "zh_CN");
        general["startWithSystem"] = old.value("General/startWithSystem", false).toBool();
        root["General"] = general;
    }

    // ── 读取 UI ──
    {
        QJsonObject ui;
        ui["theme"] = oldStr(old, "UI/theme", "dark");
        ui["closeToTray"] = old.value("UI/closeToTray", false).toBool();
        root["UI"] = ui;
    }

    // ── 读取 Server ──
    {
        QJsonObject server;
        server["listenPort"] = old.value("Server/listenPort", 5921).toInt();
        // QVariant::toString() 会将转换失败也返回为空，不能据此推断旧配置允许免密。
        for (const auto& field : {QStringLiteral("username"), QStringLiteral("password")}) {
            const auto key = QStringLiteral("Server/") + field;
            QVariant value = (keys.contains(key) || old.contains(key)) ? old.value(key) : QVariant(QString{});
            if (!value.convert(QMetaType::fromType<QString>())) return std::nullopt;
            server[field] = value.toString();
        }
        if (old.contains("Server/passwordEnabled")) {
            const auto flag = old.value("Server/passwordEnabled").toString().toLower();
            if (flag == "true" || flag == "1") server["passwordEnabled"] = true;
            else if (flag == "false" || flag == "0") server["passwordEnabled"] = false;
            else return std::nullopt;
        }
        // 先校验旧字段结构。缺失或无法解密的密码由初始化流程恢复。
        if (!legacyCode(server)) return std::nullopt;
        root["Server"] = server;
    }

    // ── 读取 Logging ──
    {
        QJsonObject logging;
        logging["level"] = oldStr(old, "Logging/level", "info");
        logging["rules"] = oldStr(old, "Logging/rules");
        root["Logging"] = logging;
    }

    // ── 读取 ConnectionHistory ──
    const auto history = readLegacyConnectionHistoryChecked(old);
    if (!history || old.status() != QSettings::NoError) return std::nullopt;
    root["ConnectionHistory"] = *history;

    root["version"] = QStringLiteral("1.0");
    qCInfo(lcCoreConfig) << "SettingsManager: Migration data prepared";
    return root;
}

void SettingsManager::clearLegacyQSettings()
{
    QSettings old(QStringLiteral("CrossRemoteDesktop"),
                  QStringLiteral("Cross Remote Desktop"));
#ifdef Q_OS_WIN
    // Windows: 清空注册表项
    old.clear();
    old.sync();
#else
    // macOS / Linux: 删除旧 QSettings 文件
    QString oldPath = old.fileName();
    old.clear();
    old.sync();
    if (!oldPath.isEmpty()) {
        QFile::remove(oldPath);
    }
#endif
    qCInfo(lcCoreConfig) << "SettingsManager: Migration complete."
                          << "Cleaned old QSettings storage.";
}

QJsonArray SettingsManager::readLegacyConnectionHistory(QSettings &oldSettings)
{
    return readLegacyConnectionHistoryChecked(oldSettings).value_or(QJsonArray{});
}

std::optional<QJsonArray> SettingsManager::readLegacyConnectionHistoryChecked(QSettings &oldSettings)
{
    oldSettings.beginGroup("ConnectionHistory");
    const QStringList hosts       = oldSettings.value("hosts").toStringList();
    const QStringList hostnames   = oldSettings.value("hostnames").toStringList();
    const QStringList ports       = oldSettings.value("ports").toStringList();
    const QStringList times       = oldSettings.value("times").toStringList();
    const QStringList usernames   = oldSettings.value("usernames").toStringList();
    const QStringList passwords   = oldSettings.value("passwords").toStringList();
    const QStringList fullScreens  = oldSettings.value("fullScreens").toStringList();
    const QStringList windowWidths = oldSettings.value("windowWidths").toStringList();
    const QStringList windowHeights = oldSettings.value("windowHeights").toStringList();
    const QStringList colorDepths  = oldSettings.value("colorDepths").toStringList();
    const QStringList imageQualities = oldSettings.value("imageQualities").toStringList();
    const QStringList viewOnlys    = oldSettings.value("viewOnlys").toStringList();
    const QStringList shareClipboards = oldSettings.value("shareClipboards").toStringList();
    const QStringList showCursors  = oldSettings.value("showCursors").toStringList();
    const QStringList connectionTimeouts   = oldSettings.value("connectionTimeouts").toStringList();
    const QStringList autoReconnects       = oldSettings.value("autoReconnects").toStringList();
    const QStringList reconnectIntervals   = oldSettings.value("reconnectIntervals").toStringList();
    oldSettings.endGroup();

    // 旧格式全部为字符串（int 为数字串，bool 为 "1"/"0"），必须先做类型转换
    // 再写入 JSON——ConnectionHistory::load() 的 QJsonValue::toInt()/toBool()
    // 严格类型化，对 String 类型不做解析。解析失败的可选字段省略键，
    // 由 load() 统一填默认值；port/时间非法则整条剔除（与旧迁移行为一致）。
    QJsonArray raw;
    const int count = hosts.size();
    int skipped = 0;
    for (int i = 0; i < count; ++i) {
        bool portOk = false;
        const int port = ports.value(i).toInt(&portOk);
        if (!portOk || port <= 0 || port > 65535) {
            ++skipped;
            continue;
        }

        const QDateTime time = QDateTime::fromString(times.value(i), Qt::ISODate);
        if (!time.isValid()) {
            ++skipped;
            continue;
        }

        QJsonObject entry;
        entry["host"] = hosts.at(i);
        entry["port"] = port;
        entry["lastConnected"] = time.toString(Qt::ISODate);
        entry["username"] = usernames.value(i);
        entry["password"] = passwords.value(i);

        // hostname 为空时省略键，由 load() 回退到 host
        const QString hostname = hostnames.value(i);
        if (!hostname.isEmpty()) {
            entry["hostname"] = hostname;
        }

        auto setInt = [&entry](const char *key, const QStringList &list, int idx) {
            bool ok = false;
            const int v = list.value(idx).toInt(&ok);
            if (ok) entry[QLatin1String(key)] = v;
        };
        auto setBool = [&entry](const char *key, const QStringList &list, int idx) {
            const QString s = list.value(idx);
            if (!s.isEmpty()) entry[QLatin1String(key)] = QVariant(s).toBool();
        };
        setBool("fullScreen",       fullScreens, i);
        setInt("windowWidth",       windowWidths, i);
        setInt("windowHeight",      windowHeights, i);
        setInt("colorDepth",        colorDepths, i);
        setInt("imageQuality",      imageQualities, i);
        setBool("viewOnly",         viewOnlys, i);
        setBool("shareClipboard",   shareClipboards, i);
        setBool("showCursor",       showCursors, i);
        setInt("connectionTimeout", connectionTimeouts, i);
        setBool("autoReconnect",    autoReconnects, i);
        setInt("reconnectInterval", reconnectIntervals, i);

        raw.append(entry);
    }

    if (skipped > 0) {
        qCWarning(lcCoreConfig) << "SettingsManager: Skipped" << skipped
                                << "invalid legacy connection history entries during migration";
    }

    // 按目标重新加密旧密码。加密失败时中止迁移，避免将空历史写回并清理原始数据。
    ConnectionHistory history;
    history.load(raw);
    return history.saveChecked();
}
