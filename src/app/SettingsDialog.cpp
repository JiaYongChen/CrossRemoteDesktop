#include "SettingsDialog.h"
#include "AccessCodeClipboard.h"
#include "ui_SettingsDialog.h"
#include "common/config/TranslationUtils.h"
#include "common/logging/LoggingCategories.h"
#include "common/config/NetworkConstants.h"
#include "common/config/RemoteAccessSettings.h"
#include "common/clipboard/PrivateClipboard.h"
#include <QtGui/QAction>
#include "common/theme/IconThemeProvider.h"
#include "common/theme/TitleBarTheme.h"

#include "common/config/SettingsManager.h"
#include "common/platform/AutoStartManager.h"
#include <QtCore/QEvent>
#include <QtCore/QSignalBlocker>
#include <QtGui/QHideEvent>
#include <QtCore/QVariant>
#include <QtCore/QByteArray>
#include <QtWidgets/QListWidget>
#include <QtWidgets/QLabel>
#include <QtWidgets/QStackedWidget>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QGroupBox>
#include <QtWidgets/QSpinBox>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QTextEdit>
#include <QtWidgets/QPushButton>
#include <QtGui/QIcon>

SettingsDialog::SettingsDialog(SettingsManager *settings,
                               AutoStartManager *autoStartMgr,
                               QWidget *parent)
	: QDialog(parent)
	, ui(new Ui::SettingsDialog)
	, m_settings(settings)
	, m_autoStartMgr(autoStartMgr)
{
	ui->setupUi(this);
	new AccessCodeClipboard(ui->accessCodeEdit);
	setWindowIcon(IconThemeProvider::icon("settings"));
	m_toggleCodeAction = ui->accessCodeEdit->addAction(
		IconThemeProvider::icon("eye-off"), QLineEdit::TrailingPosition);
	connect(m_toggleCodeAction, &QAction::triggered, this, [this] {
		const bool reveal = ui->accessCodeEdit->echoMode() == QLineEdit::Password;
		ui->accessCodeEdit->setEchoMode(reveal ? QLineEdit::Normal : QLineEdit::Password);
		m_toggleCodeAction->setIcon(IconThemeProvider::icon(reveal ? "eye" : "eye-off"));
	});
	setupUI();
	setupConnections();
	loadSettings();
}

SettingsDialog::~SettingsDialog()
{
	// 析构前确保持久化所有未保存的配置变更
	m_settings->save();
	delete ui;
}

void SettingsDialog::setupUI()
{
#ifdef RD_HIDE_LOG_SETTINGS
	ui->loggingGroup->hide();
	// 隐藏日志设置后高级页为空。保留列表项供 retranslateUi 按索引更新。
	const int advanced = ui->settingsStackedWidget->indexOf(ui->advancedPage);
	ui->categoryListWidget->item(advanced)->setHidden(true);
	ui->settingsStackedWidget->removeWidget(ui->advancedPage);
#endif
	connect(ui->categoryListWidget, &QListWidget::currentRowChanged,
			ui->settingsStackedWidget, &QStackedWidget::setCurrentIndex);
	ui->categoryListWidget->setCurrentRow(0);
	updateLocalizedControls();
}

void SettingsDialog::setupConnections()
{
	// 常规 — 语言
	connect(ui->languageComboBox, QOverload<int>::of(&QComboBox::currentIndexChanged),
			this, &SettingsDialog::onLanguageChanged);

	// 常规 — 开机自动启动
	connect(ui->autoStartCheckBox, &QCheckBox::toggled,
	        this, &SettingsDialog::onAutoStartChanged);

	// 常规 — 关闭行为
	connect(ui->closeToTrayCheckBox, &QCheckBox::toggled,
	        this, &SettingsDialog::onCloseToTrayChanged);

	// 只在通信设置实际变化后通知服务。关闭其他页面不能把前端默认值写入已升级的服务。
	connect(m_settings, &SettingsManager::remoteAccessChanged, this, &SettingsDialog::refreshAccessCode);
	// 通信 — 监听端口
	connect(ui->listenPortSpinBox, QOverload<int>::of(&QSpinBox::valueChanged),
			this, &SettingsDialog::onListenPortChanged);

	connect(ui->accessCodeEdit, &QLineEdit::textChanged, this, [this](const QString& code) {
		m_editingCode = true;
		ui->copyAccessCodeBtn->setEnabled(RemoteAccessSettings::validCode(code));
		ui->authErrorLabel->hide();
		ui->discardAuthChangesBtn->hide();
	});
	connect(ui->copyAccessCodeBtn, &QPushButton::clicked, this, [this] {
		PrivateClipboard::copy(ui->accessCodeEdit->text());
	});
	connect(ui->regenerateAccessCodeBtn, &QPushButton::clicked, this, &SettingsDialog::regenerateAccessCode);
	connect(ui->applyAccessCodeBtn, &QPushButton::clicked, this, [this] {
		// 显式应用可将当前识别码重新同步给服务，即使本地文本未变。
		m_editingCode = true;
		if (saveAuthConfig()) notifyServerChanges();
	});
	connect(ui->discardAuthChangesBtn, &QPushButton::clicked, this, [this] {
		m_savingOnClose = true;
		notifyServerChanges();
		QDialog::done(QDialog::Rejected);
	});

#ifndef RD_HIDE_LOG_SETTINGS
	// 高级 — 日志级别
	connect(ui->logLevelComboBox, QOverload<int>::of(&QComboBox::currentIndexChanged),
			this, &SettingsDialog::onLogLevelChanged);

	// 高级 — 日志规则
	connect(ui->logRulesTextEdit, &QTextEdit::textChanged,
			this, &SettingsDialog::onLogRulesChanged);

	// 高级 — 预设/重置按钮
	connect(ui->presetDebugBtn, &QPushButton::clicked,
			this, &SettingsDialog::onPresetDebugClicked);
	connect(ui->resetRulesBtn, &QPushButton::clicked,
			this, &SettingsDialog::onResetRulesClicked);
#endif

	// 底部 — 恢复默认值
	connect(ui->restoreDefaultsBtn, &QPushButton::clicked,
			this, &SettingsDialog::onRestoreDefaultsClicked);
}

void SettingsDialog::updateLocalizedControls()
{
	// 阻止信号避免 setCurrentIndex 触发 onLanguageChanged 造成死循环
	ui->languageComboBox->blockSignals(true);

	ui->languageComboBox->clear();
	ui->languageComboBox->addItem(tr("中文"), QVariant(QStringLiteral("zh_CN")));
	ui->languageComboBox->addItem(tr("English"), QVariant(QStringLiteral("en_US")));

	const QString currentLang = m_settings->getString("General/language", "zh_CN");
	const int idx = ui->languageComboBox->findData(QVariant(currentLang));
	if (idx >= 0) ui->languageComboBox->setCurrentIndex(idx);

	ui->languageComboBox->blockSignals(false);
}

void SettingsDialog::loadSettings()
{
	// 常规 — 开机自启动：以 OS 实际状态为准
	const bool configAutoStart = m_settings->getBool("General/startWithSystem", false);
	const bool osAutoStart = m_autoStartMgr->isAutoStartEnabled();

	if (configAutoStart != osAutoStart) {
		// 配置与 OS 不一致 → 以 OS 为准，修正配置
		m_settings->setBool("General/startWithSystem", osAutoStart);
		if (configAutoStart && !osAutoStart) {
			qCWarning(lcUISettingsDialog) << "开机自启动注册失效（可能应用已移动），已自动禁用";
		}
	}

	// 使用 blockSignals 防止 setChecked 的 toggled 信号触发 onAutoStartChanged
	// 进而产生不必要的 OS API 调用（loadSettings 只是加载状态，不是用户操作）
	ui->autoStartCheckBox->blockSignals(true);
	ui->autoStartCheckBox->setChecked(osAutoStart);
	ui->autoStartCheckBox->blockSignals(false);

	const bool closeToTray = m_settings->getBool("UI/closeToTray", false);
	ui->closeToTrayCheckBox->setChecked(closeToTray);

	// 通信
	const int listenPort = m_settings->getInt("Server/listenPort", NetworkConstants::DefaultServerPort);
	const QSignalBlocker blockPort(ui->listenPortSpinBox);
	ui->listenPortSpinBox->setValue(listenPort);
	m_savedPort = ui->listenPortSpinBox->value();
	loadAuthConfig();

	// 隐藏的日志设置不参与加载和回写，运行时日志仍由应用入口按配置初始化。
#ifndef RD_HIDE_LOG_SETTINGS
	const QString logLevel = m_settings->getString("Logging/level", "info").toLower();
	int levelIdx = 2; // default: info
	if (logLevel == "error" || logLevel == QStringLiteral("错误")) levelIdx = 0;
	else if (logLevel == "warning" || logLevel == QStringLiteral("警告")) levelIdx = 1;
	else if (logLevel == "debug" || logLevel == QStringLiteral("调试")) levelIdx = 3;
	ui->logLevelComboBox->setCurrentIndex(levelIdx);

	const QString logRules = m_settings->getString("Logging/rules");
	ui->logRulesTextEdit->setPlainText(logRules);
#endif
}

// ===== 即时生效槽 =====

void SettingsDialog::onLanguageChanged(int index)
{
	const QString lang = ui->languageComboBox->itemData(index).toString();
	if (lang.isEmpty() || lang == m_lastLang) return;
	m_lastLang = lang;

	m_settings->setString("General/language", lang);
	switchTranslation(*qApp, lang);
	qCInfo(lcUISettingsDialog) << "SettingsDialog: language switched to" << lang;
}

void SettingsDialog::onAutoStartChanged(bool checked)
{
	// 先调用 OS API 注册/注销自启动，成功后再持久化配置
	if (!m_autoStartMgr->setAutoStart(checked)) {
		qCWarning(lcUISettingsDialog) << "开机自启动注册失败:"
		                              << m_autoStartMgr->lastError();
		// 回滚 UI 状态
		ui->autoStartCheckBox->blockSignals(true);
		ui->autoStartCheckBox->setChecked(!checked);
		ui->autoStartCheckBox->blockSignals(false);
		return;
	}

	m_settings->setBool("General/startWithSystem", checked);

	qCInfo(lcUISettingsDialog) << "开机自启动设置为" << checked;
}

void SettingsDialog::onCloseToTrayChanged(bool checked)
{
	m_settings->setBool("UI/closeToTray", checked);
	qCDebug(lcUISettingsDialog) << "SettingsDialog: close to tray set to" << checked;
}

void SettingsDialog::onListenPortChanged(int value)
{
	m_settings->setInt("Server/listenPort", value);
	qCDebug(lcUISettingsDialog) << "SettingsDialog: listen port set to" << value;
}

void SettingsDialog::loadAuthConfig()
{
	const auto code = RemoteAccessSettings::load(*m_settings);
	const QSignalBlocker blocker(ui->accessCodeEdit);
	ui->accessCodeEdit->setEchoMode(QLineEdit::Password);
	ui->accessCodeEdit->setText(code.value_or(QString{}));
	m_toggleCodeAction->setIcon(IconThemeProvider::icon("eye-off"));
	m_editingCode = false;
	ui->copyAccessCodeBtn->setEnabled(code.has_value());
	ui->authErrorLabel->setVisible(!code);
	ui->discardAuthChangesBtn->hide();
	if (!code) ui->authErrorLabel->setText(tr("无法读取本机识别码。请重新设置或生成识别码。"));
}

void SettingsDialog::refreshAccessCode()
{
	// 服务回填和用户编辑可同时发生。只替换未修改的输入框。
	if (!m_editingCode) loadAuthConfig();
	emit accessCodeChanged();
}

void SettingsDialog::regenerateAccessCode()
{
	const QString code = RemoteAccessSettings::generate();
	if (!RemoteAccessSettings::validCode(code)) {
		showAuthError(tr("无法生成识别码，原设置未更改。"));
		return;
	}
	ui->accessCodeEdit->setEchoMode(QLineEdit::Password);
	ui->accessCodeEdit->setText(code);
	m_toggleCodeAction->setIcon(IconThemeProvider::icon("eye-off"));
	if (saveAuthConfig()) notifyServerChanges();
}

void SettingsDialog::onLogLevelChanged(int index)
{
	static const char* levels[] = {"error", "warning", "info", "debug"};
	if (index < 0 || index > 3) return;

	m_settings->setString("Logging/level", levels[index]);
	qCDebug(lcUISettingsDialog) << "SettingsDialog: log level set to" << levels[index];
}

void SettingsDialog::onLogRulesChanged()
{
	const QString rules = ui->logRulesTextEdit->toPlainText();
	m_settings->setString("Logging/rules", rules);
	applyLogRules();
}

void SettingsDialog::applyLogRules()
{
	const QByteArray envRules = qgetenv("QT_LOGGING_RULES");
	if (envRules.isEmpty()) {
		const QString rules = ui->logRulesTextEdit->toPlainText().trimmed();
		if (!rules.isEmpty()) {
			QLoggingCategory::setFilterRules(rules);
		}
	}
}

// ===== 按钮槽 =====

void SettingsDialog::onRestoreDefaultsClicked()
{
	ui->languageComboBox->setCurrentIndex(0);
	onLanguageChanged(0);

	// 自启动：用 blockSignals 阻止 setChecked 触发 onAutoStartChanged
	// （直接设置配置 + 调用 OS API，避免信号竞态和提前 return）
	ui->autoStartCheckBox->blockSignals(true);
	ui->autoStartCheckBox->setChecked(false);
	ui->autoStartCheckBox->blockSignals(false);
	m_settings->setBool("General/startWithSystem", false);
	static_cast<void>(m_autoStartMgr->setAutoStart(false));

	ui->closeToTrayCheckBox->setChecked(false);
	onCloseToTrayChanged(false);

	ui->listenPortSpinBox->setValue(NetworkConstants::DefaultServerPort);
	onListenPortChanged(NetworkConstants::DefaultServerPort);
	regenerateAccessCode();

#ifndef RD_HIDE_LOG_SETTINGS
	ui->logLevelComboBox->setCurrentIndex(2);
	onLogLevelChanged(2);

	ui->logRulesTextEdit->clear();
	m_settings->remove("Logging/rules");
#endif

	qCDebug(lcUISettingsDialog) << "SettingsDialog: restored to defaults";
}

void SettingsDialog::onPresetDebugClicked()
{
	const QString coreRules =
		"lcApp.debug=true\n"
		"lcServer.debug=true\n"
		"lcClient.debug=true\n"
		"lcUISettingsDialog.debug=true\n"
		"lcCoreProtocol.debug=true\n"
		"core.*.debug=true\n"
		"qt.network.ssl.warning=false";
	ui->logRulesTextEdit->setPlainText(coreRules);
}

void SettingsDialog::onResetRulesClicked()
{
	ui->logRulesTextEdit->clear();
}

// ===== 语言切换事件 =====

void SettingsDialog::changeEvent(QEvent* event)
{
	QDialog::changeEvent(event);
	if (event->type() == QEvent::LanguageChange) {
		const QString currentLocale = ui->languageComboBox->currentData().toString();

		ui->retranslateUi(this);
		updateLocalizedControls();

		if (!currentLocale.isEmpty()) {
			// 静默恢复选中项（updateLocalizedControls 已设置正确索引，此处补充防御）
			const int idx = ui->languageComboBox->findData(currentLocale);
			if (idx >= 0) {
				ui->languageComboBox->blockSignals(true);
				ui->languageComboBox->setCurrentIndex(idx);
				ui->languageComboBox->blockSignals(false);
			}
		}

		if (ui->presetDebugBtn) ui->presetDebugBtn->setText(tr("启用核心调试"));
		if (ui->resetRulesBtn) ui->resetRulesBtn->setText(tr("重置规则"));
		if (ui->restoreDefaultsBtn) ui->restoreDefaultsBtn->setText(tr("恢复默认值"));
	}
}

void SettingsDialog::showAuthError(const QString& message)
{
	if (isVisible()) ui->categoryListWidget->setCurrentRow(ui->settingsStackedWidget->indexOf(ui->serverPage));
	ui->authErrorLabel->setText(message);
	ui->authErrorLabel->show();
	ui->discardAuthChangesBtn->show();
}

bool SettingsDialog::saveAuthConfig()
{
	if (!m_editingCode) return true;
	const QString code = ui->accessCodeEdit->text();
	if (!RemoteAccessSettings::validCode(code)) {
		showAuthError(tr("识别码不能为空、全为空白或超过 256 个字符。"));
		return false;
	}
	if (!m_settings->saveAccessCode(code)) {
		showAuthError(tr("无法保存识别码。请检查配置文件和写入权限。"));
		return false;
	}
	m_accessChanged = true;
	loadAuthConfig();
	return true;
}

void SettingsDialog::showEvent(QShowEvent* event)
{
	QDialog::showEvent(event);
	m_savingOnClose = false;
	// 每次显示对话框时重新应用标题栏主题
	//（hide()/exec() 返回后 Windows 可能重置 DWM 属性）
	TitleBarTheme::apply(this, IconThemeProvider::isDarkMode());
}

void SettingsDialog::adoptServicePort(quint16 port)
{
	// 服务启动可能晚于打开设置页。保留用户正在编辑的端口，避免把服务返回值当作手动更改。
	if (!port || m_savedPort != ui->listenPortSpinBox->value() || port == m_savedPort) return;
	const QSignalBlocker block(ui->listenPortSpinBox);
	ui->listenPortSpinBox->setValue(port);
	m_savedPort = port;
	m_settings->setInt("Server/listenPort", port);
}

void SettingsDialog::notifyServerChanges()
{
	const bool portChanged = m_savedPort != ui->listenPortSpinBox->value();
	if (!m_accessChanged && !portChanged) return;
	const bool codeChanged = m_accessChanged;
	m_accessChanged = false;
	m_savedPort = ui->listenPortSpinBox->value();
	emit serverSettingsSaved(portChanged, codeChanged);
}

void SettingsDialog::done(int result)
{
	// 标题栏关闭、Esc 和 accept/reject 都走这里。校验失败时保留编辑内容。
	if (m_savingOnClose || !saveAuthConfig()) return;
	m_savingOnClose = true;
	notifyServerChanges();
	QDialog::done(result);
}

void SettingsDialog::hideEvent(QHideEvent* event)
{
	// 直接调用 hide() 不经过 done()。失败时不通知监听器，也不替换原凭据。
	if (!m_savingOnClose && !event->spontaneous() && saveAuthConfig()) notifyServerChanges();
	if (!event->spontaneous()) loadAuthConfig();
	QDialog::hideEvent(event);
}
