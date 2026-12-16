#pragma once

#include <optional>

#include <QtCore/QRandomGenerator>
#include <QtCore/QString>

#include "SettingsManager.h"

namespace RemoteAccessSettings {

/// 服务本地协议以 UTF-16 保存。禁止空白码、嵌入 NUL 和非法 Unicode，不改变首尾空格。
[[nodiscard]] inline bool validCode(const QString& code) {
    return code.size() <= 256 && !code.trimmed().isEmpty() && !code.contains(QChar()) && code.isValidUtf16();
}

/// 系统随机源，整串重采样确保大小写和数字都至少出现一次，并排除 0/O/1/I/l。
[[nodiscard]] inline QString generate() {
    constexpr auto alphabet = QLatin1StringView("ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789");
    auto* rng = QRandomGenerator::system();
    for (;;) {
        QString code;
        bool upper = false, lower = false, digit = false;
        for (int i = 0; i < 12; ++i) {
            const QChar c = alphabet.at(rng->bounded(static_cast<int>(alphabet.size())));
            upper |= c.isUpper();
            lower |= c.isLower();
            digit |= c.isDigit();
            code.append(c);
        }
        if (upper && lower && digit) return code;
    }
}

/// 从未初始化、读取失败、损坏、空白码都不能用作认证凭据。
[[nodiscard]] inline std::optional<QString> load(const SettingsManager& settings) {
    return settings.accessCode();
}
} // namespace RemoteAccessSettings
