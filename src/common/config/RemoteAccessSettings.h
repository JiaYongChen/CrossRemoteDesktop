#pragma once

#include <optional>

#include <QtCore/QRandomGenerator>
#include <QtCore/QString>

#include "SecurityConstants.h"
#include "SettingsManager.h"

namespace RemoteAccessSettings {

/// 仅用于识别已保存的旧凭据，不能用于新连接或新配置。
[[nodiscard]] inline bool validLegacyCode(const QString& code) {
    return code.size() <= 256 && !code.trimmed().isEmpty() && !code.contains(QChar()) && code.isValidUtf16();
}

inline constexpr auto AccessCodeAlphabet = QLatin1StringView("abcdefghijkmnopqrstuvwxyz23456789");

[[nodiscard]] inline bool validCode(const QString& code) {
    if (code.size() != SecurityConstants::AccessCodeLength) return false;
    bool letter = false, digit = false;
    for (const auto ch : code) {
        if (!AccessCodeAlphabet.contains(ch)) return false;
        if (ch.isDigit()) digit = true;
        else letter = true;
    }
    return letter && digit;
}

/// 整串重采样，确保生成与校验遵循相同的字母和数字规则。
[[nodiscard]] inline QString generate() {
    auto* rng = QRandomGenerator::system();
    QString code(SecurityConstants::AccessCodeLength, Qt::Uninitialized);
    for (;;) {
        for (auto& ch : code)
            ch = AccessCodeAlphabet.at(rng->bounded(static_cast<int>(AccessCodeAlphabet.size())));
        if (validCode(code)) return code;
    }
}

/// 从未初始化、读取失败、损坏、空白码都不能用作认证凭据。
[[nodiscard]] inline std::optional<QString> load(const SettingsManager& settings) {
    return settings.accessCode();
}
} // namespace RemoteAccessSettings
