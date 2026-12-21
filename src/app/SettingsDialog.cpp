#include "SettingsDialog.h"
#include "ui_SettingsDialog.h"

#include <QtCore/QByteArray>
#include <QtCore/QEvent>
#include <QtCore/QFileInfo>
#include <QtCore/QSignalBlocker>
#include <QtCore/QUrl>
#include <QtCore/QVariant>
#include <QtGui/QDesktopServices>
#include <QtGui/QHideEvent>
#include <QtGui/QShowEvent>
#include <QtWidgets/QApplication>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QGroupBox>
#include <QtWidgets/QLabel>
#include <QtWidgets/QListWidget>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSpinBox>
#include <QtWidgets/QStackedWidget>
#include <QtWidgets/QTextEdit>
#include <QtWidgets/QVBoxLayout>

#include "common/config/NetworkConstants.h"
#include "common/config/RuntimeProfile.h"
#include "common/config/SettingsManager.h"
#include "common/config/TranslationUtils.h"
#include "common/logging/LoggingCategories.h"
#include "common/platform/AutoStartManager.h"
#include "common/theme/IconThemeProvider.h"
#include "common/theme/TitleBarTheme.h"

SettingsDialog::SettingsDialog(SettingsManager *settings,
                               AutoStartManager *autoStartMgr,
                               QWidget *parent)
	: QDialog(parent)
	, ui(new Ui::SettingsDialog)
	, m_settings(settings)
	, m_autoStartMgr(autoStartMgr)
{
	ui->setupUi(this);
#ifdef Q_OS_WIN
	if (!RuntimeProfile::installed()) m_autoStartMgr = nullptr;
#else
	ui->openDataDirectoryBtn->hide();
	ui->importConfigBtn->hide();
#endif
	if (!m_autoStartMgr) ui->startupGroup->hide();
	setWindowIcon(IconThemeProvider::icon("settings"));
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
	if (m_autoStartMgr)
		connect(ui->autoStartCheckBox, &QCheckBox::toggled, this, &SettingsDialog::onAutoStartChanged);

	// 常规 — 关闭行为
	connect(ui->closeToTrayCheckBox, &QCheckBox::toggled,
	        this, &SettingsDialog::onCloseToTrayChanged);

	// 通信 — 监听端口
	connect(ui->listenPortSpinBox, QOverload<int>::of(&QSpinBox::valueChanged),
			this, &SettingsDialog::onListenPortChanged);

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
	connect(ui->importConfigBtn, &QPushButton::clicked, this, &SettingsDialog::onImportConfig);
	connect(ui->openDataDirectoryBtn, &QPushButton::clicked, this, [this] {
		const auto directory = m_settings->dataDirectory();
		if (!QFileInfo(directory).isDir() || !QDesktopServices::openUrl(QUrl::fromLocalFile(directory)))
			QMessageBox::warning(this, tr("打开数据目录"), tr("无法打开数据目录。"));
	});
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
	const bool osAutoStart = m_autoStartMgr && m_autoStartMgr->isAutoStartEnabled();

	if (m_autoStartMgr && configAutoStart != osAutoStart) {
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
	if (!m_autoStartMgr) return;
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
	if (m_autoStartMgr) {
		m_settings->setBool("General/startWithSystem", false);
		static_cast<void>(m_autoStartMgr->setAutoStart(false));
	}

	ui->closeToTrayCheckBox->setChecked(false);
	onCloseToTrayChanged(false);

	ui->listenPortSpinBox->setValue(NetworkConstants::DefaultServerPort);
	onListenPortChanged(NetworkConstants::DefaultServerPort);
	notifyPortChange();

#ifndef RD_HIDE_LOG_SETTINGS
	ui->logLevelComboBox->setCurrentIndex(2);
	onLogLevelChanged(2);

	ui->logRulesTextEdit->clear();
	m_settings->remove("Logging/rules");
#endif

	qCDebug(lcUISettingsDialog) << "SettingsDialog: restored to defaults";
}

void SettingsDialog::onImportConfig()
{
	const auto title = tr("导入旧配置");
	const auto file = QFileDialog::getOpenFileName(this, title, {}, tr("JSON 配置文件 (*.json)"));
	if (file.isEmpty()) return;

	QDialog dialog(this);
	dialog.setWindowTitle(title);
	QVBoxLayout layout(&dialog);
	QLabel notice(tr("保留已有连接。导入前自动备份当前配置。\n不导入本机识别码、证书、授权和开机启动设置。"));
	QCheckBox history(tr("合并连接历史"));
	history.setChecked(true);
	QCheckBox codes(tr("同时导入可解密且有效的远端识别码"));
	QCheckBox preferences(tr("语言、主题和关闭行为"));
	preferences.setChecked(true);
	QCheckBox port(tr("监听端口（可能中断连接）"));
	QDialogButtonBox buttons(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
	buttons.button(QDialogButtonBox::Ok)->setText(tr("导入"));
	buttons.button(QDialogButtonBox::Cancel)->setText(tr("取消"));
	layout.addWidget(&notice);
	layout.addWidget(&history);
	layout.addWidget(&codes);
	layout.addWidget(&preferences);
	layout.addWidget(&port);
	layout.addWidget(&buttons);
	connect(&history, &QCheckBox::toggled, &codes, &QCheckBox::setEnabled);
	connect(&buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
	connect(&buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	if (dialog.exec() != QDialog::Accepted) return;

	const auto result = m_settings->importConfig(file, {history.isChecked(), history.isChecked() && codes.isChecked(),
	                                                    preferences.isChecked(), port.isChecked()});
	if (!result) {
		QMessageBox::warning(this, title, tr("导入失败。请检查源文件、数据目录权限和备份空间。当前配置未被覆盖。"));
		return;
	}
	if (result->backup.isEmpty()) {
		QMessageBox::information(this, title, tr("没有可合并的新记录或偏好变更。"));
		return;
	}
	const int previousPort = m_savedPort;
	updateLocalizedControls();
	if (preferences.isChecked()) onLanguageChanged(ui->languageComboBox->currentIndex());
	loadSettings();
	emit settingsImported();
	if (m_savedPort != previousPort) emit listenPortChanged();
	QMessageBox::information(this, title,
		tr("新增 %1 条连接，导入 %2 个远端识别码，跳过 %3 条重复或无效记录。\n备份文件位于数据目录中，文件名为 %4。")
			.arg(result->added).arg(result->codes).arg(result->skipped).arg(QFileInfo(result->backup).fileName()));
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

void SettingsDialog::showEvent(QShowEvent* event)
{
	QDialog::showEvent(event);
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

void SettingsDialog::notifyPortChange()
{
	const int port = ui->listenPortSpinBox->value();
	if (m_savedPort == port) return;
	m_savedPort = port;
	emit listenPortChanged();
}

void SettingsDialog::hideEvent(QHideEvent* event)
{
	// 关闭、Esc 和直接隐藏都在这里提交端口变化，最小化不触发同步。
	if (!event->spontaneous()) notifyPortChange();
	QDialog::hideEvent(event);
}
