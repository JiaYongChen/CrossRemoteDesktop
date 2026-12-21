// 测试 SettingsDialog：端口/语言/恢复默认值的即时生效持久化
//
// 通过 findChild 按 objectName 访问 .ui 控件，直接驱动控件信号验证
// 配置写入 SettingsManager（内存即时生效，500ms 去抖后才落盘）。
// 每例使用独立临时目录，让 QSaveFile 能在 Windows 上替换未被占用的配置文件。

#include <QtCore/QEvent>
#include <QtCore/QMimeData>
#include <QtCore/QTemporaryDir>
#include <QtCore/QVariant>
#include <QtGui/QClipboard>
#include <QtGui/QKeySequence>
#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QGroupBox>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QListWidget>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSpinBox>
#include <QtWidgets/QStackedWidget>

#include "app/AccessCodeClipboard.h"
#include "app/SettingsDialog.h"
#include "common/clipboard/PrivateClipboard.h"
#include "common/config/NetworkConstants.h"
#include "common/config/SettingsManager.h"
#include "common/platform/AutoStartManager.h"

// 该测试目标不链接平台实现。每个实例只在自己的 QObject 属性中记录自启动状态。
AutoStartManager::AutoStartManager(QObject* parent) : QObject(parent) {}

bool AutoStartManager::setAutoStart(bool enable)
{
    setProperty("autoStartEnabled", enable);
    return true;
}

bool AutoStartManager::isAutoStartEnabled() const
{
    return property("autoStartEnabled").toBool();
}

QString AutoStartManager::lastError() const
{
    return {};
}

class SettingsDialogTest : public QObject {
    Q_OBJECT

private:
    QApplication* m_app = nullptr;
    SettingsManager* m_settings = nullptr;
    AutoStartManager* m_autoStart = nullptr;
    SettingsDialog* m_dlg = nullptr;
    QTemporaryDir* m_tempDir = nullptr;

private slots:
    void initTestCase()
    {
        if (!QApplication::instance()) {
            int argc = 0;
            char** argv = nullptr;
            m_app = new QApplication(argc, argv);
        }
    }

    void init()
    {
        m_tempDir = new QTemporaryDir();
        QVERIFY(m_tempDir->isValid());
        m_settings = new SettingsManager(m_tempDir->filePath("config.json"), this);
        m_settings->setInt("Server/listenPort", NetworkConstants::DefaultServerPort);
        QVERIFY(m_settings->initializeAccessCode());

        m_autoStart = new AutoStartManager(this);
        m_dlg = new SettingsDialog(m_settings, m_autoStart);
    }

    void cleanup()
    {
        delete m_dlg;
        m_dlg = nullptr;
        delete m_autoStart;
        m_autoStart = nullptr;
        delete m_settings;
        m_settings = nullptr;
        delete m_tempDir;
        m_tempDir = nullptr;
    }

    void profileWithoutAutoStartNeverTouchesSystem()
    {
        SettingsDialog dialog(m_settings, nullptr);
        auto* start = dialog.findChild<QCheckBox*>("autoStartCheckBox");
        QVERIFY(start && !start->isVisibleTo(&dialog));
        start->setChecked(true);
        QVERIFY(QMetaObject::invokeMethod(&dialog, "onRestoreDefaultsClicked"));
        QVERIFY(!m_settings->value("General/startWithSystem").isValid());
#ifdef Q_OS_WIN
        QVERIFY(dialog.findChild<QPushButton*>("openDataDirectoryBtn")->isVisibleTo(&dialog));
        QVERIFY(dialog.findChild<QPushButton*>("importConfigBtn")->isVisibleTo(&dialog));
#endif
    }

    void legacyServiceSwitchIsIgnoredAndAppStartupIsIndependent()
    {
        m_settings->setBool("Server/unattended", false);
        SettingsDialog dialog(m_settings, m_autoStart);
        QVERIFY(!dialog.findChild<QGroupBox*>("unattendedGroup"));
        QVERIFY(!dialog.findChild<QCheckBox*>("unattendedCheckBox"));
        QSignalSpy sync(&dialog, &SettingsDialog::listenPortChanged);
        auto* startup = dialog.findChild<QCheckBox*>("autoStartCheckBox");
        QVERIFY(startup);
        dialog.show();
        startup->setChecked(true);
        QVERIFY(dialog.close());
        QVERIFY(m_autoStart->isAutoStartEnabled());
        QCOMPARE(sync.count(), 0);

        dialog.show();
        QVERIFY(QMetaObject::invokeMethod(&dialog, "onRestoreDefaultsClicked"));
        QVERIFY(dialog.close());
        QVERIFY(!m_autoStart->isAutoStartEnabled());
        QCOMPARE(sync.count(), 0);
        QVERIFY(!m_settings->getBool("Server/unattended", true));
    }

    void loggingSettings_followBuildConfiguration()
    {
        auto* groups = m_dlg->findChild<QListWidget*>("categoryListWidget");
        auto* pages = m_dlg->findChild<QStackedWidget*>("settingsStackedWidget");
        auto* advanced = m_dlg->findChild<QWidget*>("advancedPage");
        auto* logging = m_dlg->findChild<QGroupBox*>("loggingGroup");
        QVERIFY(groups && pages && advanced && logging);
        m_dlg->show();
        QEvent languageChange(QEvent::LanguageChange);
        QApplication::sendEvent(m_dlg, &languageChange);
        const auto row = groups->count() - 1;
#ifdef RD_HIDE_LOG_SETTINGS
        QVERIFY(groups->item(row)->isHidden());
        QCOMPARE(pages->indexOf(advanced), -1);
        groups->setCurrentRow(1);
        QCOMPARE(pages->currentWidget(), m_dlg->findChild<QWidget*>("serverPage"));
        QVERIFY(logging->isHidden());
        m_settings->setString("Logging/level", "warning");
        m_settings->setString("Logging/rules", "core.*.debug=false");
        QVERIFY(QMetaObject::invokeMethod(m_dlg, "onRestoreDefaultsClicked"));
        QCOMPARE(m_settings->getString("Logging/level"), QStringLiteral("warning"));
        QCOMPARE(m_settings->getString("Logging/rules"), QStringLiteral("core.*.debug=false"));
#else
        QVERIFY(!groups->item(row)->isHidden());
        groups->setCurrentRow(row);
        QCOMPARE(pages->currentWidget(), advanced);
        QVERIFY(logging->isVisible());
        auto* levels = logging->findChild<QComboBox*>("logLevelComboBox");
        QVERIFY(levels);
        levels->setCurrentIndex(1);
        QCOMPARE(m_settings->getString("Logging/level"), QStringLiteral("warning"));
#endif
    }

    void portEdits_notifyOnlyIfDifferentOnHideOrClose()
    {
        QSignalSpy sync(m_dlg, &SettingsDialog::listenPortChanged);
        m_dlg->show();
        auto* tray = m_dlg->findChild<QCheckBox*>("closeToTrayCheckBox");
        auto* port = m_dlg->findChild<QSpinBox*>("listenPortSpinBox");
        QVERIFY(tray && port);
        tray->toggle();
        QVERIFY(m_dlg->close());
        QCOMPARE(sync.count(), 0);

        m_dlg->show();
        port->setValue(6101);
        QCOMPARE(m_settings->getInt("Server/listenPort"), 6101);
        QCOMPARE(sync.count(), 0);
        m_dlg->hide();
        QCOMPARE(sync.count(), 1);

        m_dlg->show();
        port->setValue(6102);
        port->setValue(6101);
        QVERIFY(m_dlg->close());
        QCOMPARE(sync.count(), 1);
    }

    void servicePort_isAdoptedWithoutOverwritingAnEdit()
    {
        auto* port = m_dlg->findChild<QSpinBox*>("listenPortSpinBox");
        QVERIFY(port);
        QSignalSpy sync(m_dlg, &SettingsDialog::listenPortChanged);
        m_dlg->adoptServicePort(6200);
        QCOMPARE(port->value(), 6200);
        QCOMPARE(m_settings->getInt("Server/listenPort"), 6200);
        m_dlg->show();
        m_dlg->adoptServicePort(6201);
        QCOMPARE(port->value(), 6201);
        QVERIFY(m_dlg->close());
        QCOMPARE(sync.count(), 0);

        m_dlg->show();
        port->setValue(6202);
        m_dlg->adoptServicePort(6203);
        QCOMPARE(port->value(), 6202);
        QCOMPARE(m_settings->getInt("Server/listenPort"), 6202);
        QCOMPARE(sync.count(), 0);
        QVERIFY(m_dlg->close());
        QCOMPARE(sync.count(), 1);
    }

    void communicationSettingsHaveNoAccessCodeControls()
    {
        QVERIFY(!m_dlg->findChild<QGroupBox*>("serverAuthGroup"));
        QVERIFY(!m_dlg->findChild<QLineEdit*>("accessCodeEdit"));
        QVERIFY(!m_dlg->findChild<QPushButton*>("copyAccessCodeBtn"));
        QVERIFY(!m_dlg->findChild<QPushButton*>("applyAccessCodeBtn"));
        QVERIFY(!m_dlg->findChild<QPushButton*>("regenerateAccessCodeBtn"));
        QVERIFY(!m_dlg->findChild<QPushButton*>("discardAuthChangesBtn"));
        QVERIFY(!m_dlg->findChild<QLineEdit*>("usernameEdit"));
        QVERIFY(!m_dlg->findChild<QLineEdit*>("passwordEdit"));
        QVERIFY(!m_dlg->findChild<QCheckBox*>("remotePasswordCheckBox"));
    }

    void revealedCodeUsesPrivateClipboardForCopyAndCut()
    {
        QLineEdit code(QStringLiteral("TestOnly"));
        new AccessCodeClipboard(&code);
        auto* clipboard = QApplication::clipboard();
        clipboard->setText(QStringLiteral("unchanged"));
        code.setEchoMode(QLineEdit::Password);
        code.selectAll();
        QTest::keySequence(&code, QKeySequence::Copy);
        QVERIFY(clipboard->text() == QStringLiteral("unchanged"));

        code.setEchoMode(QLineEdit::Normal);
        code.setReadOnly(true);
        code.setSelection(0, 4);
        QTest::keySequence(&code, QKeySequence::Copy);
        QVERIFY(clipboard->text() == QStringLiteral("Test"));
        QVERIFY(clipboard->mimeData()->hasFormat(QLatin1String(PrivateClipboard::Format)));
        code.setSelection(4, 4);
        QTest::keySequence(&code, QKeySequence::Cut);
        QVERIFY(clipboard->text() == QStringLiteral("Test"));
        QVERIFY(code.text() == QStringLiteral("TestOnly"));

        code.setReadOnly(false);
        code.setSelection(4, 4);
        QTest::keySequence(&code, QKeySequence::Cut);
        QVERIFY(clipboard->text() == QStringLiteral("Only"));
        QVERIFY(code.text() == QStringLiteral("Test"));
        QVERIFY(clipboard->mimeData()->hasFormat(QLatin1String(PrivateClipboard::Format)));
        clipboard->clear();
    }

    void restoreDefaults_resetsToDefaults()
    {
        m_dlg->adoptServicePort(9999);
        const auto record = m_settings->getString("Server/accessCode");
        QSignalSpy sync(m_dlg, &SettingsDialog::listenPortChanged);
        m_dlg->show();

        auto* closeToTray = m_dlg->findChild<QCheckBox*>("closeToTrayCheckBox");
        QVERIFY(closeToTray != nullptr);
        closeToTray->setChecked(true);

        auto* autoStart = m_dlg->findChild<QCheckBox*>("autoStartCheckBox");
        QVERIFY(autoStart && !autoStart->isChecked());
        autoStart->setChecked(true);
        QVERIFY(m_autoStart->isAutoStartEnabled());
        QVERIFY(m_settings->getBool("General/startWithSystem"));
        QCOMPARE(sync.count(), 0);

        QVERIFY(QMetaObject::invokeMethod(m_dlg, "onRestoreDefaultsClicked"));
        QCOMPARE(sync.count(), 1);
        QVERIFY(!autoStart->isChecked());
        QVERIFY(!m_autoStart->isAutoStartEnabled());
        QVERIFY(!m_settings->getBool("General/startWithSystem", true));

        const int port = m_settings->getInt("Server/listenPort");
        QCOMPARE(port, NetworkConstants::DefaultServerPort);

        const bool ctt = m_settings->getBool("UI/closeToTray");
        QCOMPARE(ctt, false);
        QVERIFY(m_dlg->close());
        QCOMPARE(sync.count(), 1);
        QVERIFY(m_settings->getString("Server/accessCode") == record);
    }

    void restoreDefaults_preservesAccessCode_data()
    {
        QTest::addColumn<bool>("pending");
        QTest::addColumn<bool>("damaged");
        QTest::newRow("pending") << true << false;
        QTest::newRow("confirmed") << false << false;
        QTest::newRow("damaged") << false << true;
    }

    void restoreDefaults_preservesAccessCode()
    {
        QFETCH(bool, pending);
        QFETCH(bool, damaged);
        if (damaged) {
            m_settings->setString("Server/accessCode", "damaged");
            QVERIFY(m_settings->save());
        } else if (!pending) {
            QVERIFY(m_settings->confirmAccessCode());
        }
        const auto code = m_settings->accessCode();
        const auto record = m_settings->getString("Server/accessCode");
        QVERIFY(!record.isEmpty());
        QCOMPARE(code.has_value(), !damaged);
        QCOMPARE(m_settings->accessCodePending(), pending);

        QSignalSpy changed(m_settings, &SettingsManager::remoteAccessChanged);
        SettingsDialog dialog(m_settings, m_autoStart);
        QSignalSpy sync(&dialog, &SettingsDialog::listenPortChanged);
        dialog.show();
        QVERIFY(QMetaObject::invokeMethod(&dialog, "onRestoreDefaultsClicked"));
        dialog.hide();
        dialog.show();
        QVERIFY(dialog.close());
        QCOMPARE(sync.count(), 0);
        QCOMPARE(changed.count(), 0);
        QVERIFY(m_settings->save());
        QVERIFY(m_settings->load());
        QVERIFY(m_settings->getString("Server/accessCode") == record);
        QVERIFY(m_settings->accessCode() == code);
        QCOMPARE(m_settings->accessCodePending(), pending);
    }

    void languageChange_persists()
    {
        auto* langCombo = m_dlg->findChild<QComboBox*>("languageComboBox");
        QVERIFY(langCombo != nullptr);

        langCombo->setCurrentIndex(1);

        const QString lang = m_settings->getString("General/language");
        QCOMPARE(lang, QString("en_US"));
    }
};

QTEST_MAIN(SettingsDialogTest)
#include "test_settingsdialog.moc"
