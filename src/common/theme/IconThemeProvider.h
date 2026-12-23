#pragma once

#include <QtCore/QSize>
#include <QtCore/QString>
#include <QtGui/QIcon>

#include "common/logging/LoggingCategories.h"

/**
 * @brief 图标加载提供器
 *
 * 应用图标按屏幕缩放比例选取内嵌 PNG，功能图标继续使用 SVG。
 */
class IconThemeProvider
{
public:
    IconThemeProvider() = delete;

    /** 加载指定名称的图标 */
    static QIcon icon(const QString &name)
    {
        if (name == QStringLiteral("app")) {
            QIcon app;
            for (const int size : {16, 20, 24, 32, 40, 48, 64, 96, 128, 256, 512, 1024})
                app.addFile(QStringLiteral(":/icons/app-%1.png").arg(size), QSize(size, size));
            return app;
        }
        const QString path = QStringLiteral(":/icons/%1.svg").arg(name);
        QIcon icon(path);
        if (icon.isNull())
            qCDebug(lcUI) << "图标加载失败:" << path;
        return icon;
    }

    /** 设置深色模式（保留，供外部调用方使用） */
    static void setDarkMode(bool dark) { s_darkMode = dark; }

    /** 查询当前是否为深色模式（保留，供 TitleBarTheme 等使用） */
    static bool isDarkMode() { return s_darkMode; }

private:
    static inline bool s_darkMode = true;  // 默认深色，与 QSettings UI/theme=dark 一致
};
