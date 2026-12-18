#pragma once

#include <optional>

#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>
#include <QtCore/QMutex>
#include <QtCore/QObject>
#include <QtCore/QSettings>
#include <QtCore/QString>
#include <QtCore/QTimer>
#include <QtCore/QVariant>

namespace LocalAccessCode { struct Result; }

/**
 * @brief 应用程序设置管理器（JSON 文件持久化，DI 注入）
 *
 * 统一所有平台的配置文件格式为 JSON，存放于可执行文件同目录。
 * 构造时可选指定文件路径（默认 config.json），调用 load() 加载
 * 或自动从旧 QSettings 迁移数据。
 */
class SettingsManager : public QObject
{
    Q_OBJECT

public:
    /**
     * @param filePath JSON 配置文件路径，为空则使用 applicationDirPath()/config.json
     * @param parent   父 QObject
     */
    explicit SettingsManager(const QString &filePath = QString(),
                             QObject *parent = nullptr);
    ~SettingsManager() override;

    void remove(const QString &key);

    // ---- 便捷类型方法 ----

    void setString(const QString &key, const QString &value);
    QString getString(const QString &key, const QString &defaultValue = {}) const;

    void setInt(const QString &key, int value);
    int getInt(const QString &key, int defaultValue = 0) const;

    void setBool(const QString &key, bool value);
    bool getBool(const QString &key, bool defaultValue = false) const;

    // ---- 连接历史（结构化存取） ----

    QJsonArray connectionHistory() const;
    void setConnectionHistory(const QJsonArray &entries);

    // ---- 受信任主机（TOFU 服务端证书指纹）----

    QJsonArray trustedHosts() const;
    void setTrustedHosts(const QJsonArray &entries);
    /// Undefined 表示未记录，读取失败或损坏的值不能视为首次连接。
    [[nodiscard]] QJsonValue trustedCertificatePem(const QString &endpoint) const;
    /// 比对旧值并同步持久化单个端点。replacement 为 Undefined 时删除该条目。
    [[nodiscard]] bool replaceTrustedCertificatePem(const QString &endpoint, const QJsonValue &expected,
                                                   const QJsonValue &replacement);

    /**
     * @brief 从旧 QSettings 读取连接历史并转换为规范化 JSON 数组
     *
     * 迁移辅助函数：解析旧格式的并行 StringList，做类型转换与条目校验，
     * 委托 ConnectionHistory 完成解密/默认值/规范化。公开为 static 以便单元测试
     * 通过 INI 格式 QSettings 注入旧数据。
     */
    [[nodiscard]] static QJsonArray readLegacyConnectionHistory(QSettings &oldSettings);
    /// 只读迁移快照。空对象表示没有旧数据，nullopt 表示读取失败，不得清理旧存储。
    [[nodiscard]] static std::optional<QJsonObject> readLegacySettings(QSettings &oldSettings);

    // ---- 文件操作 ----

    bool load();
    [[nodiscard]] bool loadFailed() const;
    /// 读取配置成功后显式调用。保留合规码，首次使用、旧码不合规或记录损坏时生成。
    [[nodiscard]] bool initializeAccessCode();
    [[nodiscard]] bool accessCodeGenerated() const;
    [[nodiscard]] bool accessCodePending() const;
    /// 迁移或恢复时必须传入服务实际确认的识别码。
    [[nodiscard]] bool confirmAccessCode(const QString &expectedCode = {});
    [[nodiscard]] std::optional<QString> accessCode() const;
    /// 只写入符合当前规则的识别码。写入失败时保留原有识别码。
    [[nodiscard]] bool saveAccessCode(const QString &code);
    bool save();

    // ---- 基本存取（内部实现，外部通过便捷类型方法访问） ----

    void setValue(const QString &key, const QVariant &value);
    QVariant value(const QString &key, const QVariant &defaultValue = {}) const;

signals:
    /// 访问策略或生效凭据已变更且成功落盘，允许接收方直接读取新设置。
    void remoteAccessChanged();

private:
    enum class CodeAction { Initialize, Confirm, Save };
    bool commitAccessCode(CodeAction action, const QString &code = {});
    [[nodiscard]] LocalAccessCode::Result codeRecordLocked(QString *legacy = nullptr) const;
    [[nodiscard]] static std::optional<QJsonArray> readLegacyConnectionHistoryChecked(QSettings &oldSettings);
    /// 销毁旧 QSettings 存储（仅在迁移数据成功落盘后调用）
    void clearLegacyQSettings();
    void scheduleSave();
    bool saveLocked();

    QJsonObject m_root;
    QString     m_filePath;
    QString     m_codeFile;         ///< Windows 生产环境使用本机当前用户的独立加密存储
    bool        m_codeGenerated = false;
    bool        m_isModified = false;
    bool        m_loadFailed = false;  ///< 读取失败后禁止将默认值回写原配置
    // 迁移数据尚未落盘时为 true，saveLocked() 成功后执行旧数据清理并复位
    bool        m_pendingLegacyCleanup = false;
    mutable QMutex m_mutex;

    // 去抖定时器：每次 setValue 后启动 500ms，到期执行 save()
    QTimer *m_saveTimer = nullptr;
};
