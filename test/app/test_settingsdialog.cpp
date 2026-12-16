// 测试 SettingsDialog：端口/语言/恢复默认值的即时生效持久化
//
// 通过 findChild 按 objectName 访问 .ui 控件，直接驱动控件信号验证
// 配置写入 SettingsManager（内存即时生效，500ms 去抖后才落盘）。
// 每例使用独立临时目录，让 QSaveFile 能在 Windows 上替换未被占用的配置文件。

#include <QtCore/QEvent>
#include <QtCore/QTemporaryDir>
#include <QtCore/QVariant>
#include <QtGui/QAction>
#include <QtGui/QClipboard>
#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QGroupBox>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QListWidget>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSpinBox>
#include <QtWidgets/QStackedWidget>

#include "app/SettingsDialog.h"
#include "common/config/NetworkConstants.h"
#include "common/config/RemoteAccessSettings.h"
#include "common/config/SettingsManager.h"
#include "common/clipboard/PrivateClipboard.h"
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

    void legacyServiceSwitchIsIgnoredAndAppStartupIsIndependent()
    {
        m_settings->setBool("Server/unattended", false);
        SettingsDialog dialog(m_settings, m_autoStart);
        QVERIFY(!dialog.findChild<QGroupBox*>("unattendedGroup"));
        QVERIFY(!dialog.findChild<QCheckBox*>("unattendedCheckBox"));
        QSignalSpy sync(&dialog, &SettingsDialog::serverSettingsSaved);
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
        QCOMPARE(sync.count(), 1);
        QVERIFY(sync.at(0).at(1).toBool());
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

    void unrelatedSettingsDoNotReconfigureInstalledService()
    {
        QSignalSpy sync(m_dlg, &SettingsDialog::serverSettingsSaved);
        m_dlg->show();
        auto* tray = m_dlg->findChild<QCheckBox*>("closeToTrayCheckBox");
        auto* port = m_dlg->findChild<QSpinBox*>("listenPortSpinBox");
        QVERIFY(tray && port);
        tray->toggle();
        QVERIFY(m_dlg->close());
        QCOMPARE(sync.count(), 0);
        m_dlg->show();
        port->setValue(6101);
        QVERIFY(m_dlg->close());
        QCOMPARE(sync.count(), 1);
        m_dlg->show();
        m_dlg->hide();
        QCOMPARE(sync.count(), 1);
    }

    void portChange_persistsToSettings()
    {
        auto* portSpin = m_dlg->findChild<QSpinBox*>("listenPortSpinBox");
        QVERIFY(portSpin != nullptr);

        portSpin->setValue(12345);

        const int persisted = m_settings->getInt("Server/listenPort");
        QCOMPARE(persisted, 12345);
    }

    void servicePort_isAdoptedWithoutOverwritingAnEdit()
    {
        auto* port = m_dlg->findChild<QSpinBox*>("listenPortSpinBox");
        QVERIFY(port);
        QSignalSpy sync(m_dlg, &SettingsDialog::serverSettingsSaved);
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
        QVERIFY(m_dlg->close());
        QCOMPARE(sync.count(), 1);
        QVERIFY(sync.at(0).at(0).toBool());
        QVERIFY(!sync.at(0).at(1).toBool());
    }

    void accessCodeMaskedAndAppliedToService()
    {
        auto* code = m_dlg->findChild<QLineEdit*>("accessCodeEdit");
        auto* copy = m_dlg->findChild<QPushButton*>("copyAccessCodeBtn");
        auto* apply = m_dlg->findChild<QPushButton*>("applyAccessCodeBtn");
        auto* regenerate = m_dlg->findChild<QPushButton*>("regenerateAccessCodeBtn");
        QVERIFY(code && copy && apply && regenerate);
        QVERIFY(!m_dlg->findChild<QLineEdit*>("usernameEdit"));
        QVERIFY(!m_dlg->findChild<QLineEdit*>("passwordEdit"));
        QVERIFY(!m_dlg->findChild<QCheckBox*>("remotePasswordCheckBox"));
        QSignalSpy sync(m_dlg, &SettingsDialog::serverSettingsSaved);
        QSignalSpy refreshed(m_dlg, &SettingsDialog::accessCodeChanged);
        QCOMPARE(code->echoMode(), QLineEdit::Password);
        QCOMPARE(code->text().size(), 12);
        QVERIFY(!code->actions().isEmpty());
        code->actions().first()->trigger();
        QCOMPARE(code->echoMode(), QLineEdit::Normal);
        const auto custom = QStringLiteral(" TestOnly-8 ");
        code->setText(custom);
        apply->click();
        QCOMPARE(sync.count(), 1);
        QVERIFY(!sync.at(0).at(0).toBool());
        QVERIFY(sync.at(0).at(1).toBool());
        QCOMPARE(refreshed.count(), 1);
        QCOMPARE(code->echoMode(), QLineEdit::Password);
        copy->click();
        QCOMPARE(QApplication::clipboard()->text(), custom);
        QVERIFY(QApplication::clipboard()->mimeData()->hasFormat(QLatin1String(PrivateClipboard::Format)));
        QApplication::clipboard()->clear();
        SettingsManager disk(m_tempDir->filePath("config.json"));
        QVERIFY(disk.load());
        QVERIFY(!disk.getString("Server/accessCode").contains(custom));
        QCOMPARE(RemoteAccessSettings::load(disk).value_or(QString{}), custom);

        // 服务和前端识别码有冲突时，可以明确选择再次应用当前值。
        apply->click();
        QCOMPARE(sync.count(), 2);
        QVERIFY(sync.at(1).at(1).toBool());
        regenerate->click();
        QCOMPARE(sync.count(), 3);
        QCOMPARE(code->echoMode(), QLineEdit::Password);
        QCOMPARE(code->text().size(), 12);
        QVERIFY(code->text() != custom);
        QVERIFY(RemoteAccessSettings::load(*m_settings) == code->text());
    }

    void revealedCodeUsesPrivateClipboardForCopyAndCut()
    {
        auto* code = m_dlg->findChild<QLineEdit*>("accessCodeEdit");
        QVERIFY(code && !code->actions().isEmpty());
        code->setText("TestOnly");
        QApplication::clipboard()->setText("unchanged");
        code->selectAll();
        QTest::keySequence(code, QKeySequence::Copy);
        QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("unchanged"));
        code->actions().first()->trigger();
        QCOMPARE(code->echoMode(), QLineEdit::Normal);
        code->setSelection(0, 4);
        QTest::keySequence(code, QKeySequence::Copy);
        QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("Test"));
        QVERIFY(QApplication::clipboard()->mimeData()->hasFormat(QLatin1String(PrivateClipboard::Format)));
        code->setSelection(4, 4);
        QTest::keySequence(code, QKeySequence::Cut);
        QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("Only"));
        QCOMPARE(code->text(), QStringLiteral("Test"));
        QVERIFY(QApplication::clipboard()->mimeData()->hasFormat(QLatin1String(PrivateClipboard::Format)));
        QApplication::clipboard()->clear();
    }

    void invalidAccessCodePreservesOldValue()
    {
        const auto old = RemoteAccessSettings::load(*m_settings);
        auto* code = m_dlg->findChild<QLineEdit*>("accessCodeEdit");
        auto* error = m_dlg->findChild<QLabel*>("authErrorLabel");
        auto* discard = m_dlg->findChild<QPushButton*>("discardAuthChangesBtn");
        QVERIFY(old && code && error && discard);
        QSignalSpy sync(m_dlg, &SettingsDialog::serverSettingsSaved);
        m_dlg->show();
        for (const auto& value : {QString{}, QStringLiteral("   "), QString(257, 'A')}) {
            code->setText(value);
            QVERIFY(!m_dlg->close());
            QVERIFY(error->isVisible());
            QVERIFY(discard->isVisible());
            QCOMPARE(sync.count(), 0);
            QVERIFY(RemoteAccessSettings::load(*m_settings) == old);
        }
        discard->click();
        QVERIFY(!m_dlg->isVisible());
        QVERIFY(old == code->text());
        QCOMPARE(sync.count(), 0);
    }

    void refreshPreservesUncommittedCode()
    {
        auto* code = m_dlg->findChild<QLineEdit*>("accessCodeEdit");
        QVERIFY(code);
        QSignalSpy sync(m_dlg, &SettingsDialog::serverSettingsSaved);
        m_dlg->show();
        QVERIFY(m_settings->saveAccessCode("first"));
        QCOMPARE(code->text(), QStringLiteral("first"));
        code->setText("edit");
        QVERIFY(m_settings->saveAccessCode("external"));
        m_dlg->refreshAccessCode();
        QCOMPARE(code->text(), QStringLiteral("edit"));
        QCOMPARE(sync.count(), 0);
        QVERIFY(m_dlg->close());
        QCOMPARE(sync.count(), 1);
        QVERIFY(RemoteAccessSettings::load(*m_settings) == QStringLiteral("edit"));
    }

    void damagedAccessCodeRequiresExplicitRepair()
    {
        m_settings->setString("Server/accessCode", "damaged");
        SettingsDialog dialog(m_settings, m_autoStart);
        auto* code = dialog.findChild<QLineEdit*>("accessCodeEdit");
        auto* error = dialog.findChild<QLabel*>("authErrorLabel");
        auto* copy = dialog.findChild<QPushButton*>("copyAccessCodeBtn");
        QVERIFY(code && error && copy);
        QVERIFY(code->text().isEmpty() && !error->isHidden() && !copy->isEnabled());
        QSignalSpy sync(&dialog, &SettingsDialog::serverSettingsSaved);
        dialog.show();
        QVERIFY(dialog.close());
        QCOMPARE(sync.count(), 0);
        QVERIFY(!RemoteAccessSettings::load(*m_settings));
        QCOMPARE(m_settings->getString("Server/accessCode"), QStringLiteral("damaged"));
        dialog.show();
        code->setText("repaired");
        QVERIFY(dialog.close());
        QCOMPARE(sync.count(), 1);
        QVERIFY(RemoteAccessSettings::load(*m_settings) == QStringLiteral("repaired"));
    }

    void failedSaveDoesNotNotify()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SettingsManager blocked(dir.path());
        SettingsDialog dialog(&blocked, m_autoStart);
        auto* code = dialog.findChild<QLineEdit*>("accessCodeEdit");
        QVERIFY(code);
        QSignalSpy sync(&dialog, &SettingsDialog::serverSettingsSaved);
        dialog.show();
        code->setText("test");
        QVERIFY(!dialog.close());
        QCOMPARE(sync.count(), 0);
        QVERIFY(!RemoteAccessSettings::load(blocked));
    }

    void restoreDefaults_resetsToDefaults()
    {
        auto* portSpin = m_dlg->findChild<QSpinBox*>("listenPortSpinBox");
        QVERIFY(portSpin != nullptr);
        portSpin->setValue(9999);

        auto* closeToTray = m_dlg->findChild<QCheckBox*>("closeToTrayCheckBox");
        QVERIFY(closeToTray != nullptr);
        closeToTray->setChecked(true);

        auto* autoStart = m_dlg->findChild<QCheckBox*>("autoStartCheckBox");
        QVERIFY(autoStart && !autoStart->isChecked());
        autoStart->setChecked(true);
        QVERIFY(m_autoStart->isAutoStartEnabled());
        QVERIFY(m_settings->getBool("General/startWithSystem"));

        QVERIFY(QMetaObject::invokeMethod(m_dlg, "onRestoreDefaultsClicked"));
        QVERIFY(!autoStart->isChecked());
        QVERIFY(!m_autoStart->isAutoStartEnabled());
        QVERIFY(!m_settings->getBool("General/startWithSystem", true));

        const int port = m_settings->getInt("Server/listenPort");
        QCOMPARE(port, NetworkConstants::DefaultServerPort);

        const bool ctt = m_settings->getBool("UI/closeToTray");
        QCOMPARE(ctt, false);
    }

    void restoreDefaultsGeneratesNewAccessCode()
    {
        const auto old = RemoteAccessSettings::load(*m_settings);
        QVERIFY(old);
        QSignalSpy sync(m_dlg, &SettingsDialog::serverSettingsSaved);
        QSignalSpy changed(m_settings, &SettingsManager::remoteAccessChanged);
        QVERIFY(QMetaObject::invokeMethod(m_dlg, "onRestoreDefaultsClicked"));
        QCOMPARE(changed.count(), 1);
        QCOMPARE(sync.count(), 1);
        QVERIFY(sync.at(0).at(1).toBool());
        QVERIFY(m_settings->load());
        const auto current = RemoteAccessSettings::load(*m_settings);
        QVERIFY(current && current->size() == 12 && current != old);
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
