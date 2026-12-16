#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QJsonObject>
#include <QtCore/QString>

namespace LocalAccessCode {

inline const auto Purpose = QByteArrayLiteral("UltraDesktop/local/v1");
enum class State { Available, Uninitialized, Disabled, PermissionDenied, ReadError, DecryptionFailed };

struct Result {
    State state;
    QString record; // 仅返回 A/P + 合规的本机识别码，失败时为空。
    QByteArray migrationProof{};
    bool recovery = false;
};

[[nodiscard]] QString userFile();
[[nodiscard]] QByteArray migrationProof(const QString& previous, const QString& replacement);
/// 只有初始化流程需要接收已解密的旧码，普通读取不返回不合规的值。
[[nodiscard]] Result readRecord(const QJsonObject& server, const QString& codeFile,
                                QString* legacyCode = nullptr);
/// 仅检查配置格式与旧版停用标记，不读取或解密用户识别码。
[[nodiscard]] State checkConfig(const QString& configFile);
/// 只读快照。不会构造 SettingsManager、初始化、迁移旧配置或解密历史。
[[nodiscard]] Result query(const QString& configFile, const QString& codeFile);

} // namespace LocalAccessCode
