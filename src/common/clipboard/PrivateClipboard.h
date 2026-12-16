#pragma once

#include <QtCore/QMimeData>
#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>

namespace PrivateClipboard {
inline constexpr char Format[] = "application/x-ultradesktop-private";

inline void copy(const QString& value) {
    if (value.isEmpty()) return;
    auto* data = new QMimeData;
    data->setText(value);
    data->setData(QLatin1String(Format), QByteArrayLiteral("1"));
#ifdef Q_OS_WIN
    // Windows 剪贴板历史、云同步也不应收录识别码。
    data->setData(QStringLiteral(R"(application/x-qt-windows-mime;value="ExcludeClipboardContentFromMonitorProcessing")"),
                  QByteArray(4, char(0)));
#endif
    QGuiApplication::clipboard()->setMimeData(data);
}
} // namespace PrivateClipboard
