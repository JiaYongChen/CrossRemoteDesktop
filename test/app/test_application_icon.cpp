#include <QtCore/QScopeGuard>
#include <QtCore/QSize>
#include <QtCore/QString>
#include <QtGui/QIcon>
#include <QtGui/QImage>
#include <QtGui/QPixmap>
#include <QtTest/QTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QLabel>
#include <QtWidgets/QMainWindow>
#include <QtWidgets/QSystemTrayIcon>

#include "common/theme/IconThemeProvider.h"
#include "ui_MainWindow.h"

class ApplicationIconTest : public QObject
{
    Q_OBJECT

private slots:
    void embeddedSizes()
    {
        const auto icon = IconThemeProvider::icon("app");
        QVERIFY(!icon.isNull());
        const auto sizes = icon.availableSizes();
        QCOMPARE(sizes.size(), 12);
        for (const int size : {16, 20, 24, 32, 40, 48, 64, 96, 128, 256, 512, 1024}) {
            const QSize pixels(size, size);
            QVERIFY(sizes.contains(pixels));
            const QImage source(QStringLiteral(":/icons/app-%1.png").arg(size));
            QCOMPARE(source.size(), pixels);
            QVERIFY(source.hasAlphaChannel());
            QCOMPARE(source.pixelColor(0, 0).alpha(), 0);
            QCOMPARE(source.pixelColor(size - 1, size - 1).alpha(), 0);
            QVERIFY(source.pixelColor(size / 2, size / 2).alpha() > 245);
            const auto rendered = icon.pixmap(pixels, 1.0).toImage();
            QCOMPARE(rendered.convertToFormat(QImage::Format_ARGB32_Premultiplied),
                     source.convertToFormat(QImage::Format_ARGB32_Premultiplied));
        }
    }

    void mainWindowAndTray()
    {
        const auto original = QApplication::windowIcon();
        const auto restore = qScopeGuard([original] { QApplication::setWindowIcon(original); });
        const auto icon = IconThemeProvider::icon("app");
        QApplication::setWindowIcon(icon);

        // Exercise the actual form without constructing the application
        // controller, opening a user profile or publishing a system tray item.
        QMainWindow window;
        Ui::MainWindow ui;
        ui.setupUi(&window);
        QVERIFY(!window.isVisible());
        QCOMPARE(window.windowIcon().cacheKey(), icon.cacheKey());
        QCOMPARE(ui.logoLabel->minimumSize(), QSize(48, 48));
        const auto logo = window.windowIcon().pixmap(ui.logoLabel->minimumSize(), 2.0);
        QCOMPARE(logo.size(), QSize(96, 96));
        QCOMPARE(logo.devicePixelRatio(), 2.0);
        ui.logoLabel->setPixmap(logo);
        QVERIFY(!ui.logoLabel->pixmap().isNull());
        QVERIFY(!ui.copyLocalAccessCodeBtn->icon().isNull());

        QSystemTrayIcon tray(window.windowIcon());
        QVERIFY(!tray.isVisible());
        for (const auto scale : {1.0, 1.25, 1.5, 2.0}) {
            const int size = static_cast<int>(16 * scale);
            auto pixmap = tray.icon().pixmap(QSize(16, 16), scale);
            QCOMPARE(pixmap.size(), QSize(size, size));
            QCOMPARE(pixmap.devicePixelRatio(), scale);
            // Qt can resample a larger frame for a fractional device ratio.
            // Compare the tray to the application at the same DPR, then check
            // its physical pixels against the matching transparent PNG.
            QCOMPARE(pixmap.toImage(), icon.pixmap(QSize(16, 16), scale).toImage());
            const auto actual = pixmap.toImage().convertToFormat(QImage::Format_RGBA8888_Premultiplied);
            const auto source = QImage(QStringLiteral(":/icons/app-%1.png").arg(size))
                                    .convertToFormat(QImage::Format_RGBA8888_Premultiplied);
            QCOMPARE(source.size(), actual.size());
            QCOMPARE(actual.pixelColor(0, 0).alpha(), 0);
            int difference = 0;
            for (int y = 0; y < size; ++y) {
                const auto* row = actual.constScanLine(y);
                const auto* reference = source.constScanLine(y);
                for (int x = 0; x < size * 4; ++x) difference += qAbs(row[x] - reference[x]);
            }
            const double error = difference / (4.0 * size * size);
            QVERIFY2(error < 6.0, qPrintable(QStringLiteral("%1 px mean channel error %2").arg(size).arg(error)));
        }
    }
};

QTEST_MAIN(ApplicationIconTest)
#include "test_application_icon.moc"
