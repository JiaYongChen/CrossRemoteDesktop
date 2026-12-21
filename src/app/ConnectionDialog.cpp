#include "ConnectionDialog.h"
#include "AccessCodeClipboard.h"
#include "ui_ConnectionDialog.h"
#include "common/config/NetworkConstants.h"
#include "common/config/RemoteAccessSettings.h"
#include "common/config/RuntimeProfile.h"
#include "common/platform/LoopbackIdentity.h"
#include "common/theme/IconThemeProvider.h"
#include "common/theme/TitleBarTheme.h"

#include <QtCore/QEvent>
#include <QtGui/QAction>
#include <QtNetwork/QHostAddress>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>
#include <QtGui/QIcon>

namespace {
QString accessCodePlaceholder(bool required)
{
	return required ? ConnectionDialog::tr("12 位小写字母和数字，不含 0、1、l")
	                : ConnectionDialog::tr("本机自连无需识别码");
}
}

ConnectionDialog::ConnectionDialog(QWidget* parent)
	: QDialog(parent)
	, ui(new Ui::ConnectionDialog)
	, m_defaultPort(NetworkConstants::DefaultServerPort)
{
	ui->setupUi(this);
	ui->accessCodeLineEdit->setPlaceholderText(accessCodePlaceholder(true));
	new AccessCodeClipboard(ui->accessCodeLineEdit);
	m_toggleCodeAction = ui->accessCodeLineEdit->addAction(
		IconThemeProvider::icon("eye-off"), QLineEdit::TrailingPosition);
	connect(m_toggleCodeAction, &QAction::triggered,
	        this, &ConnectionDialog::onToggleCodeClicked);
	setupConnections();
	for (QAbstractButton* button : ui->buttonBox->buttons()) {
		button->installEventFilter(this);
	}
	retranslateButtons();
}

ConnectionDialog::~ConnectionDialog()
{
	delete ui;
}

void ConnectionDialog::changeEvent(QEvent* event)
{
	QDialog::changeEvent(event);
	if (event->type() == QEvent::LanguageChange) {
		ui->retranslateUi(this);
		ui->accessCodeLineEdit->setPlaceholderText(accessCodePlaceholder(ui->accessCodeLineEdit->isEnabled()));
		retranslateButtons();
	}
}

bool ConnectionDialog::eventFilter(QObject* watched, QEvent* event)
{
	if (event->type() == QEvent::LanguageChange && watched->parent() == ui->buttonBox) {
		// 按钮盒先重置标准文字，再向子按钮发送语言事件，此时恢复应用按钮文案。
		retranslateButtons();
	}
	return QDialog::eventFilter(watched, event);
}

void ConnectionDialog::setupConnections()
{
	connect(ui->hostLineEdit, &QLineEdit::textChanged, this, &ConnectionDialog::updateEndpoint);
	connect(ui->fullScreenCheckBox, &QCheckBox::toggled,
	        this, &ConnectionDialog::onFullScreenToggled);
}

void ConnectionDialog::onToggleCodeClicked()
{
	const bool isMasked = (ui->accessCodeLineEdit->echoMode() == QLineEdit::Password);
	ui->accessCodeLineEdit->setEchoMode(isMasked ? QLineEdit::Normal : QLineEdit::Password);
	m_toggleCodeAction->setIcon(IconThemeProvider::icon(isMasked
		? "eye"
		: "eye-off"));
}

void ConnectionDialog::onFullScreenToggled(bool checked)
{
	ui->windowWidthSpinBox->setEnabled(!checked);
	ui->windowHeightSpinBox->setEnabled(!checked);
	ui->multiplyLabel->setEnabled(!checked);
}

void ConnectionDialog::retranslateButtons()
{
	if (QPushButton* okBtn = ui->buttonBox->button(QDialogButtonBox::Ok)) {
		okBtn->setText(tr("连接"));
	}
	if (QPushButton* cancelBtn = ui->buttonBox->button(QDialogButtonBox::Cancel)) {
		cancelBtn->setText(tr("取消"));
	}
}

bool ConnectionDialog::validateConnectionInfo(QString& errorMessage) const
{
	const QString input = ui->hostLineEdit->text().trimmed();
	if (input.isEmpty()) {
		errorMessage = tr("请输入有效的主机地址");
		return false;
	}
	if (input.contains(' ')) {
		errorMessage = tr("主机地址不能包含空格");
		return false;
	}
	QString host;
	int port;
	parseHostPort(input, m_defaultPort, host, port);
	if (host.isEmpty() || (host.contains(':') && QHostAddress(host).protocol() != QAbstractSocket::IPv6Protocol)) {
		errorMessage = tr("请输入有效的主机地址");
		return false;
	}
	if (port < 1 || port > 65535) {
		errorMessage = tr("端口号必须在1-65535之间");
		return false;
	}
	if (requiresAccessCode(host) && !RemoteAccessSettings::validCode(ui->accessCodeLineEdit->text())) {
		errorMessage = tr("识别码须为 12 位，只能使用小写英文字母和数字，两者都要有，不能含 0、1 或 l。");
		return false;
	}
	return true;
}

void ConnectionDialog::parseHostPort(const QString& input, int defaultPort,
                                     QString& host, int& port)
{
	host.clear();
	port = 0;
	if (input.startsWith('[')) {
		const auto close = input.indexOf(']');
		if (close <= 1) return;
		const QString address = input.mid(1, close - 1);
		if (QHostAddress(address).protocol() != QAbstractSocket::IPv6Protocol) return;
		const auto suffix = input.mid(close + 1);
		if (!suffix.isEmpty() && !suffix.startsWith(':')) return;
		host = address;
		port = suffix.isEmpty() ? defaultPort : suffix.mid(1).toInt();
		return;
	}
	if (input.contains('[') || input.contains(']')) return;
	// IPv6 的端口必须写在方括号后。裸 ::1 的最后一段属于地址。
	const auto colon = input.indexOf(':');
	if (colon >= 0 && colon == input.lastIndexOf(':')) {
		host = input.left(colon);
		port = input.mid(colon + 1).toInt();
		return;
	}
	host = input;
	port = defaultPort;
}

void ConnectionDialog::accept()
{
	QString errorMessage;
	if (!validateConnectionInfo(errorMessage)) {
		QMessageBox::warning(this, tr("验证错误"), errorMessage);
		return;
	}
	QDialog::accept();
}

void ConnectionDialog::showEvent(QShowEvent* event)
{
	QDialog::showEvent(event);
	// 每次显示对话框时重新应用标题栏主题
	//（exec() 返回后 Windows 可能重置 DWM 属性）
	TitleBarTheme::apply(this, IconThemeProvider::isDarkMode());
}

void ConnectionDialog::setDefaultPort(int port)
{
	if (m_defaultPort == port) return;
	m_defaultPort = port;
	updateEndpoint();
}

bool ConnectionDialog::requiresAccessCode(const QString& host)
{
#ifdef Q_OS_WIN
	return !RuntimeProfile::usesService() || !LocalDesktop::isSelfHost(host);
#else
	Q_UNUSED(host)
	return true;
#endif
}

void ConnectionDialog::updateEndpoint()
{
	QString host;
	int port;
	parseHostPort(ui->hostLineEdit->text().trimmed(), m_defaultPort, host, port);
	const bool required = requiresAccessCode(host);
	ui->accessCodeLabel->setEnabled(required);
	ui->accessCodeLineEdit->setEnabled(required);
	ui->rememberAccessCodeCheckBox->setEnabled(required);
	ui->accessCodeLineEdit->setPlaceholderText(accessCodePlaceholder(required));
	// 跨主机或端口不能携带上一个目标的识别码。
	setAccessCode({}, false);
	if (required && !host.isEmpty() && port > 0 && port <= 65535) emit endpointChanged(host, port);
}

void ConnectionDialog::setAccessCode(const QString& code, bool remember)
{
	const bool fill = ui->accessCodeLineEdit->isEnabled() && RemoteAccessSettings::validCode(code);
	ui->accessCodeLineEdit->setEchoMode(QLineEdit::Password);
	m_toggleCodeAction->setIcon(IconThemeProvider::icon("eye-off"));
	ui->accessCodeLineEdit->setText(fill ? code : QString{});
	ui->rememberAccessCodeCheckBox->setChecked(fill && remember);
}

void ConnectionDialog::resetToDefaults()
{
	// 连接信息（清空上次残留输入）
	ui->hostnameLineEdit->clear();
	ui->hostLineEdit->clear();
	setAccessCode({}, false);

	// 显示 & 功能（复位到默认值）
	ui->colorDepthComboBox->setCurrentIndex(2);      // 32 位真彩色（ConnectionParams 默认）
	ui->fullScreenCheckBox->setChecked(false);       // 联动启用窗口尺寸输入
	ui->windowWidthSpinBox->setValue(1600);
	ui->windowHeightSpinBox->setValue(900);
	ui->qualitySlider->setValue(85);
	ui->clipboardCheckBox->setChecked(true);
	ui->cursorCheckBox->setChecked(true);
	ui->viewOnlyCheckBox->setChecked(false);

	// 网络（复位到默认值）
	ui->timeoutSpinBox->setValue(30);
	ui->autoReconnectCheckBox->setChecked(false);    // 联动禁用重连间隔
	ui->reconnectIntervalSpinBox->setValue(5);

	// 回到第一个标签页（连接信息）
	ui->tabWidget->setCurrentIndex(0);
}

void ConnectionDialog::setConnectionParams(const ConnectionParams& params)
{
	ui->hostnameLineEdit->setText(params.hostname);
	const auto format = params.host.contains(':') ? QStringLiteral("[%1]:%2") : QStringLiteral("%1:%2");
	ui->hostLineEdit->setText(format.arg(params.host).arg(params.port));
	setAccessCode(params.accessCode, params.rememberAccessCode);
	ui->fullScreenCheckBox->setChecked(params.fullScreen);
	ui->windowWidthSpinBox->setValue(params.windowWidth);
	ui->windowHeightSpinBox->setValue(params.windowHeight);
	ui->colorDepthComboBox->setCurrentIndex(
		params.colorDepth == 16 ? 0 : (params.colorDepth == 24 ? 1 : 2));
	ui->qualitySlider->setValue(params.imageQuality);
	ui->viewOnlyCheckBox->setChecked(params.viewOnly);
	ui->clipboardCheckBox->setChecked(params.shareClipboard);
	ui->cursorCheckBox->setChecked(params.showCursor);
	// ConnectionParams 单位为毫秒，spinbox 单位为秒——双向转换保持一致
	ui->timeoutSpinBox->setValue(params.connectionTimeout / 1000);
	ui->autoReconnectCheckBox->setChecked(params.autoReconnect);
	ui->reconnectIntervalSpinBox->setValue(params.reconnectInterval / 1000);
}

ConnectionParams ConnectionDialog::getConnectionParams() const
{
	ConnectionParams p;
	p.host     = getHostAddress();
	p.hostname = getHostname();
	p.port     = getPort();
	if (requiresAccessCode(p.host)) {
		p.accessCode = ui->accessCodeLineEdit->text();
		p.rememberAccessCode = ui->rememberAccessCodeCheckBox->isChecked();
	}
	p.colorDepth     = getColorDepth();
	p.fullScreen     = getFullScreen();
	p.windowWidth    = getWindowWidth();
	p.windowHeight   = getWindowHeight();
	p.imageQuality   = getImageQuality();
	p.viewOnly       = getViewOnly();
	p.shareClipboard = getShareClipboard();
	p.showCursor     = getShowCursor();
	// spinbox 单位为秒，ConnectionParams 单位为毫秒——×1000 转换（与 setConnectionParams 的 ÷1000 对称）
	p.connectionTimeout  = getConnectionTimeout() * 1000;
	p.autoReconnect      = getAutoReconnect();
	p.reconnectInterval  = getReconnectInterval() * 1000;
	return p;
}

QString ConnectionDialog::getHostname() const
{
	return ui->hostnameLineEdit->text().trimmed();
}

QString ConnectionDialog::getHostAddress() const
{
	QString host;
	int port;
	parseHostPort(ui->hostLineEdit->text().trimmed(), m_defaultPort, host, port);
	return host;
}

int ConnectionDialog::getPort() const
{
	QString host;
	int port;
	parseHostPort(ui->hostLineEdit->text().trimmed(), m_defaultPort, host, port);
	return port;
}

int ConnectionDialog::getColorDepth() const
{
	switch (ui->colorDepthComboBox->currentIndex()) {
		case 0: return 16;
		case 1: return 24;
		case 2: return 32;
		default: return 32;
	}
}

bool ConnectionDialog::getFullScreen() const
{
	return ui->fullScreenCheckBox->isChecked();
}

int ConnectionDialog::getWindowWidth() const
{
	return ui->windowWidthSpinBox->value();
}

int ConnectionDialog::getWindowHeight() const
{
	return ui->windowHeightSpinBox->value();
}

int ConnectionDialog::getImageQuality() const
{
	return ui->qualitySlider->value();
}

bool ConnectionDialog::getViewOnly() const
{
	return ui->viewOnlyCheckBox->isChecked();
}

bool ConnectionDialog::getShareClipboard() const
{
	return ui->clipboardCheckBox->isChecked();
}

bool ConnectionDialog::getShowCursor() const
{
	return ui->cursorCheckBox->isChecked();
}

int ConnectionDialog::getConnectionTimeout() const
{
	return ui->timeoutSpinBox->value();
}

bool ConnectionDialog::getAutoReconnect() const
{
	return ui->autoReconnectCheckBox->isChecked();
}

int ConnectionDialog::getReconnectInterval() const
{
	return ui->reconnectIntervalSpinBox->value();
}
