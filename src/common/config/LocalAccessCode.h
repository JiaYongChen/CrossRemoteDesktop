#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QJsonObject>
#include <QtCore/QString>

namespace LocalAccessCode {

inline const auto Purpose = QByteArrayLiteral("UltraDesktop/local/v1");
enum class State { Available, Uninitialized, Disabled, PermissionDenied, ReadError, DecryptionFailed };

struct Result {
    State state;
    QString record; // 密文内的状态前缀 A/P + 本机识别码，失败时为空。
};

[[nodiscard]] QString userFile();
[[nodiscard]] Result readRecord(const QJsonObject& server, const QString& codeFile);
/// 仅检查配置格式与旧版停用标记，不读取或解密用户识别码。
[[nodiscard]] State checkConfig(const QString& configFile);
/// 只读快照。不会构造 SettingsManager、初始化、迁移旧配置或解密历史。
[[nodiscard]] Result query(const QString& configFile, const QString& codeFile);

} // namespace LocalAccessCode
