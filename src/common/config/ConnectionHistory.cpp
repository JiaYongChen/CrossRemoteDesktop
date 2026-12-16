#include "ConnectionHistory.h"

#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>

#include "common/config/NetworkConstants.h"
#include "common/config/RemoteAccessSettings.h"
#include "common/crypto/PasswordCrypto.h"
#include "common/logging/LoggingCategories.h"

namespace {
/// 旧历史密文前缀，仅用于迁移。
constexpr QLatin1String EncPrefix("ENC:");

QByteArray codePurpose(const ConnectionParams& params)
{
    return QByteArrayLiteral("UltraDesktop/history/v1/") + params.host.trimmed().toLower().toUtf8()
        + '/' + QByteArray::number(params.port);
}
} // anonymous namespace

// ============================================================
// HistoryEntry 方法实现
// ============================================================

QString HistoryEntry::displayName() const
{
    return params.hostname.isEmpty() ? params.host : params.hostname;
}

QString HistoryEntry::searchKey() const
{
    return QStringLiteral("%1:%2").arg(params.host).arg(params.port);
}

// ============================================================
// ConnectionHistory 方法实现
// ============================================================

void ConnectionHistory::load(const QJsonArray &entries)
{
    m_entries.clear();
    int dropped = 0;

    for (const QJsonValue &val : entries) {
        if (!val.isObject()) {
            ++dropped;
            continue;
        }
        QJsonObject obj = val.toObject();

        HistoryEntry entry;
        entry.params.host     = obj.value("host").toString();
        entry.params.port     = obj.value("port").toInt(NetworkConstants::DefaultServerPort);
        entry.params.hostname = obj.value("hostname").toString(entry.params.host);

        if (entry.params.host.trimmed().isEmpty() || entry.params.port <= 0 || entry.params.port > 65535) {
            ++dropped;
            continue;
        }

        QString code;
        if (obj.contains("accessCode") || obj.contains("rememberAccessCode")) {
            // 目标变更或密文损坏时不得回退到旧密码、空码或明文。
            if (obj.value("rememberAccessCode").toBool()) {
                const auto ciphertext = obj.value("accessCode").toString();
                code = PasswordCrypto::unseal(codePurpose(entry.params), ciphertext);
                if (!RemoteAccessSettings::validCode(code)) entry.m_unreadableAccessCode = ciphertext;
            }
        } else {
            const auto legacy = obj.value("password").toString();
            code = legacy.startsWith(EncPrefix)
                ? PasswordCrypto::decrypt(obj.value("username").toString(), legacy.mid(EncPrefix.size()))
                : legacy;
        }
        if (RemoteAccessSettings::validCode(code)) {
            entry.params.accessCode = code;
            entry.params.rememberAccessCode = true;
        }
        entry.params.fullScreen       = obj.value("fullScreen").toBool(false);
        entry.params.windowWidth      = obj.value("windowWidth").toInt(1600);
        entry.params.windowHeight     = obj.value("windowHeight").toInt(900);
        entry.params.colorDepth       = obj.value("colorDepth").toInt(32);
        entry.params.imageQuality     = obj.value("imageQuality").toInt(85);
        entry.params.viewOnly         = obj.value("viewOnly").toBool(false);
        entry.params.shareClipboard   = obj.value("shareClipboard").toBool(true);
        entry.params.showCursor       = obj.value("showCursor").toBool(true);
        entry.params.connectionTimeout = obj.value("connectionTimeout").toInt(30000);
        entry.params.autoReconnect    = obj.value("autoReconnect").toBool(false);
        entry.params.reconnectInterval = obj.value("reconnectInterval").toInt(5000);

        entry.lastConnected = QDateTime::fromString(
            obj.value("lastConnected").toString(), Qt::ISODate);
        if (!entry.lastConnected.isValid()) {
            entry.lastConnected = QDateTime::currentDateTime();
        }

        m_entries.append(entry);
    }

    if (dropped > 0) {
        qCWarning(lcCoreConfig) << "ConnectionHistory: Dropped" << dropped
                                << "invalid entries during load";
    }
}

QJsonArray ConnectionHistory::save() const
{
    return saveChecked().value_or(QJsonArray{});
}

std::optional<QJsonArray> ConnectionHistory::saveChecked() const
{
    QJsonArray result;
    for (const auto &e : m_entries) {
        QJsonObject obj;
        obj["host"]     = e.params.host;
        obj["hostname"] = e.params.hostname;
        obj["port"]     = e.params.port;
        obj["rememberAccessCode"] = e.params.rememberAccessCode;
        if (e.params.rememberAccessCode) {
            if (!RemoteAccessSettings::validCode(e.params.accessCode)) return std::nullopt;
            const auto encrypted = PasswordCrypto::seal(codePurpose(e.params), e.params.accessCode);
            if (encrypted.isEmpty()) return std::nullopt;
            obj["accessCode"] = encrypted;
        } else if (!e.m_unreadableAccessCode.isEmpty()) {
            // 其他目标的编辑或旧格式迁移不能抹掉暂时无法解密的记录。
            obj["rememberAccessCode"] = true;
            obj["accessCode"] = e.m_unreadableAccessCode;
        }
        obj["fullScreen"]       = e.params.fullScreen;
        obj["windowWidth"]      = e.params.windowWidth;
        obj["windowHeight"]     = e.params.windowHeight;
        obj["colorDepth"]       = e.params.colorDepth;
        obj["imageQuality"]     = e.params.imageQuality;
        obj["viewOnly"]         = e.params.viewOnly;
        obj["shareClipboard"]   = e.params.shareClipboard;
        obj["showCursor"]       = e.params.showCursor;
        obj["connectionTimeout"] = e.params.connectionTimeout;
        obj["autoReconnect"]     = e.params.autoReconnect;
        obj["reconnectInterval"] = e.params.reconnectInterval;
        obj["lastConnected"]     = e.lastConnected.toString(Qt::ISODate);
        result.append(obj);
    }
    return result;
}

void ConnectionHistory::addOrUpdate(const HistoryEntry &entry)
{
    auto stored = entry;
    // 调用方只在目标认证成功后更新。即使传回原条目的副本，也要按最新记住选项替换。
    stored.m_unreadableAccessCode.clear();
    if (!stored.params.rememberAccessCode) stored.params.accessCode.clear();
    for (int i = 0; i < m_entries.size(); ++i) {
        if (m_entries[i].params.host == entry.params.host
            && m_entries[i].params.port == entry.params.port) {
            m_entries[i] = stored;
            m_entries.move(i, 0);
            return;
        }
    }
    m_entries.prepend(stored);
}

bool ConnectionHistory::remove(const QString &host, int port)
{
    for (int i = 0; i < m_entries.size(); ++i) {
        if (m_entries[i].params.host == host && m_entries[i].params.port == port) {
            m_entries.removeAt(i);
            return true;
        }
    }
    return false;
}

QList<HistoryEntry> ConnectionHistory::filter(const QString &keyword) const
{
    if (keyword.isEmpty())
        return m_entries;

    QList<HistoryEntry> result;
    for (const auto &e : m_entries) {
        if (e.searchKey().contains(keyword, Qt::CaseInsensitive)
            || e.params.hostname.contains(keyword, Qt::CaseInsensitive)) {
            result.append(e);
        }
    }
    return result;
}

const QList<HistoryEntry> &ConnectionHistory::entries() const
{
    return m_entries;
}

