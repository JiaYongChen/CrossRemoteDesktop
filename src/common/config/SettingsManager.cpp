#include "SettingsManager.h"

#include <memory>

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QLockFile>
#include <QtCore/QMetaType>
#include <QtCore/QMutexLocker>
#include <QtCore/QSaveFile>
#include <QtCore/QSettings>
#include <QtCore/QStandardPaths>
#include <QtCore/QStringList>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtCore/QVariant>

#include "common/config/ConnectionHistory.h"
#include "common/config/RemoteAccessSettings.h"
#include "common/crypto/PasswordCrypto.h"
#include "common/logging/LoggingCategories.h"

namespace {
const auto CodePurpose = QByteArrayLiteral("UltraDesktop/local/v1");

// 只有未设置旧密码或明确关闭旧密码时才可以首次生成。读取失败不自动覆盖。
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
    const auto code = PasswordCrypto::decrypt(name, secret.toString());
    if (!RemoteAccessSettings::validCode(code)) return std::nullopt;
    return flag.toBool(true) ? code : QString{};
}
} // namespace

// ============================================================
// 构造 / 析构
// ============================================================

SettingsManager::SettingsManager(const QString &filePath, QObject *parent)
    : QObject(parent)
{
    if (filePath.isEmpty()) {
        m_filePath = QCoreApplication::applicationDirPath() + "/config.json";
    } else {
        m_filePath = filePath;
    }

#ifdef Q_OS_WIN
    // Debug、Release 和移动后的程序共用当前用户的识别码。显式指定其他配置时保持隔离。
    if (m_filePath == QCoreApplication::applicationDirPath() + "/config.json") {
        const auto base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
        if (!base.isEmpty()) m_codeFile = base + QStringLiteral("/UltraDesktop/access-code.bin");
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
    m_codeGenerated = false;

    QFileInfo fi(m_filePath);
    if (!fi.exists()) {
        m_loadFailed = false;
        // JSON 不存在：仅默认配置路径执行一次性遗留迁移（生产首跑的设计内行为）。
        // 任意其他路径（测试夹具等）绝不触碰宿主机全局遗留存储——
        // 迁移成功落盘会武装 clearLegacyQSettings()，永久擦除宿主机真实遗留设置
        const bool isDefaultPath =
            (m_filePath == QCoreApplication::applicationDirPath() + "/config.json");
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
    bool converted = false;
    for (const auto value : stored) {
        const auto entry = value.toObject();
        if (!entry.contains("username") && !entry.contains("password")) continue;
        ConnectionHistory history;
        history.load(stored);
        const auto migrated = history.saveChecked();
        if (!migrated) return false;
        m_root["ConnectionHistory"] = *migrated;
        converted = true;
        break;
    }
    m_loadFailed = false;
    m_isModified = converted;
    if (converted && !saveLocked()) {
        m_loadFailed = true;
        return false;
    }
    qCInfo(lcCoreConfig) << "SettingsManager: Loaded config from" << m_filePath;
    return true;
}

bool SettingsManager::loadFailed() const
{
    QMutexLocker locker(&m_mutex);
    return m_loadFailed;
}

// 内部空串表示从未初始化，nullopt 表示损坏。首字符在密文内标记 P 待同步、A 已确认。
std::optional<QString> SettingsManager::codeRecordLocked() const
{
    const auto field = m_root.value("Server");
    if (m_loadFailed || (!field.isUndefined() && !field.isObject())) return std::nullopt;
    const auto server = field.toObject();
    QString ciphertext;
    if (!m_codeFile.isEmpty() && QFileInfo::exists(m_codeFile)) {
        QFile file(m_codeFile);
        if (!file.open(QIODevice::ReadOnly) || file.size() > 16384) return std::nullopt;
        ciphertext = QString::fromLatin1(file.readAll());
        if (file.error() != QFileDevice::NoError) return std::nullopt;
    } else if (server.contains("accessCode")) {
        ciphertext = server.value("accessCode").toString();
    } else if (server.contains("accessCodeInitialized")) {
        return std::nullopt;
    } else {
        return QString{};
    }
    const auto record = PasswordCrypto::unseal(CodePurpose, ciphertext);
    if ((!record.startsWith('A') && !record.startsWith('P'))
        || !RemoteAccessSettings::validCode(record.mid(1))) return std::nullopt;
    return record;
}

std::optional<QString> SettingsManager::accessCode() const
{
    QMutexLocker locker(&m_mutex);
    const auto record = codeRecordLocked();
    if (!record || record->isEmpty()) return std::nullopt;
    return record->mid(1);
}

bool SettingsManager::accessCodeGenerated() const
{
    QMutexLocker locker(&m_mutex);
    return m_codeGenerated;
}

bool SettingsManager::accessCodePending() const
{
    QMutexLocker locker(&m_mutex);
    const auto record = codeRecordLocked();
    return record && record->startsWith('P');
}

bool SettingsManager::initializeAccessCode()
{
    return commitAccessCode(CodeAction::Initialize);
}

bool SettingsManager::confirmAccessCode()
{
    return commitAccessCode(CodeAction::Confirm);
}

bool SettingsManager::saveAccessCode(const QString &code)
{
    return RemoteAccessSettings::validCode(code) && commitAccessCode(CodeAction::Save, code);
}

bool SettingsManager::commitAccessCode(CodeAction action, const QString &code)
{
    QMutexLocker locker(&m_mutex);
    const auto previous = m_root.value("Server");
    if (m_loadFailed || (!previous.isUndefined() && !previous.isObject())) return false;
    auto server = previous.toObject();
    std::unique_ptr<QLockFile> guard;
    if (!m_codeFile.isEmpty()) {
        if (!QDir().mkpath(QFileInfo(m_codeFile).absolutePath())) return false;
        guard = std::make_unique<QLockFile>(m_codeFile + QStringLiteral(".lock"));
        if (!guard->tryLock(1000)) return false;
    }
    const auto before = codeRecordLocked();
    if (!before && action != CodeAction::Save) return false;
    auto record = before.value_or(QString{});
    bool generated = false;
    if (action == CodeAction::Save) {
        record = 'A' + code;
    } else if (action == CodeAction::Confirm) {
        if (record.isEmpty()) return false;
        record[0] = 'A';
    } else if (record.isEmpty()) {
        const auto legacy = legacyCode(server);
        if (!legacy) return false;
        generated = legacy->isEmpty();
        record = generated ? 'P' + RemoteAccessSettings::generate() : 'A' + *legacy;
    }

    if (!before || record != *before || (!m_codeFile.isEmpty() && !QFileInfo::exists(m_codeFile))) {
        const auto ciphertext = PasswordCrypto::seal(CodePurpose, record);
        if (ciphertext.isEmpty()) return false;
        if (m_codeFile.isEmpty()) {
            server["accessCode"] = ciphertext;
        } else {
            QSaveFile file(m_codeFile);
            const auto bytes = ciphertext.toLatin1();
            if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
                return false;
        }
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
    if (action != CodeAction::Confirm) m_codeGenerated = generated;
    guard.reset();
    locker.unlock();
    if (!before || record.mid(1) != before->mid(1)) emit remoteAccessChanged();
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

    // QSaveFile 原子写入：先写临时文件，commit() 时原子替换目标文件，
    // 进程中断不会留下截断的半个 JSON
    QSaveFile file(m_filePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        qCWarning(lcCoreConfig) << "SettingsManager: Cannot open config file for writing:"
                                << m_filePath;
        return false;
    }

    const auto json = QJsonDocument(m_root).toJson(QJsonDocument::Indented);
    if (file.write(json) != json.size() || !file.commit()) {
        qCWarning(lcCoreConfig) << "SettingsManager: Failed to commit config file:"
                                << m_filePath << file.errorString();
        return false;
    }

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
// 受信任主机（TOFU 服务端证书指纹）
// ============================================================

QJsonArray SettingsManager::trustedHosts() const
{
    QMutexLocker locker(&m_mutex);
    return m_root.value("TrustedHosts").toArray();
}

void SettingsManager::setTrustedHosts(const QJsonArray &entries)
{
    QMutexLocker locker(&m_mutex);
    m_root["TrustedHosts"] = entries;
    m_isModified = true;
    scheduleSave();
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
        // QSettings 在新文件成功保存后即清理。先核验旧密文，失败时保留全部原数据。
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
