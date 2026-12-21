#pragma once

#include <QtCore/QtGlobal>

#if defined(Q_OS_WIN) && defined(UD_MODE_DEVELOPMENT)
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QSettings>
#endif

namespace RuntimeProfile {

[[nodiscard]] inline constexpr bool portable()
{
#ifdef UD_MODE_PORTABLE
    return true;
#else
    return false;
#endif
}

[[nodiscard]] inline constexpr bool development()
{
#ifdef UD_MODE_DEVELOPMENT
    return true;
#else
    return false;
#endif
}

[[nodiscard]] inline constexpr bool installed()
{
#ifdef Q_OS_WIN
    return !development() && !portable();
#else
    return false;
#endif
}

// This selects the frontend only. The service independently checks its caller,
// including the protected registration, image digest, user and session.
[[nodiscard]] inline bool usesService()
{
#if defined(Q_OS_WIN) && defined(UD_MODE_DEVELOPMENT)
    static const bool deployed = [] {
        const QSettings registration(
            QStringLiteral("HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Services\\UltraDesktopService"),
            QSettings::NativeFormat);
        return registration.value(QStringLiteral("DeploymentKind")).toString() == QStringLiteral("Development")
            && QDir::fromNativeSeparators(registration.value(QStringLiteral("FrontendPath")).toString())
                   .compare(QCoreApplication::applicationFilePath(), Qt::CaseInsensitive) == 0;
    }();
    return deployed;
#else
    return installed();
#endif
}

[[nodiscard]] inline bool temporary()
{
#ifdef Q_OS_WIN
    return !usesService();
#else
    return false;
#endif
}

} // namespace RuntimeProfile
