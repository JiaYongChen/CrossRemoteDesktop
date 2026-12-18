#pragma once

#include <optional>

#include <QtCore/QString>
#include <QtNetwork/QSslCertificate>

class SettingsManager;

/**
 * @brief TOFU 服务端身份信任库
 *
 * 封装"查/记"与 JSON 结构，持久化委托给注入的 SettingsManager。
 * 存储格式：JSON 顶层键 "trusted_certs" 下为 endpoint → PEM 证书字符串 的映射对象。
 * 纯客户端关切，UI 无关，可脱离网络独立单测。
 */
class ServerTrustStore {
public:
    explicit ServerTrustStore(SettingsManager& settings);

    /// 归一化的信任库键：IP 字面量经 QHostAddress 规范化，主机名小写化，拼接 ":port"。
    /// 同一服务端不因输入拼写差异（大小写/IP 文本形式）裂成多个条目——
    /// 裂键会让"换个拼写连接"命中首连路径静默信任新证书，绕过变更检测
    [[nodiscard]] static QString endpointFor(const QString& host, quint16 port);

    /// 纯查询、无副作用：读取 endpoint 对应的 PEM 并解析为证书。
    /// 无记录或记录损坏（PEM 空/不可解析）返回 std::nullopt
    [[nodiscard]] std::optional<QSslCertificate> storedCertificate(const QString& endpoint) const;
    /// 有记录但无法读取时不能将端点当作首连。
    [[nodiscard]] bool unreadable(const QString& endpoint) const;
    /// 仅在双向验证成功、且认证开始时的信任记录仍然有效时提交新证书。
    [[nodiscard]] bool replaceVerified(const QString& endpoint, const std::optional<QSslCertificate>& expected,
                                       const QSslCertificate& verified);
    /// 指纹提交失败时仅回滚本次更新，不覆盖其他连接新保存的证书。
    [[nodiscard]] bool restoreVerified(const QString& endpoint, const QSslCertificate& verified,
                                       const std::optional<QSslCertificate>& previous);
    void forget(const QString& endpoint);
    void recordTrust(const QString& endpoint, const QSslCertificate& cert);

private:
    bool commit(const QString& endpoint, const std::optional<QSslCertificate>& expected,
                const std::optional<QSslCertificate>& replacement);
    SettingsManager& m_settings;
};
