#pragma once

#include <QtCore/QObject>
#include <QtCore/QString>
#include <QtWidgets/QDialog>

#include "common/data/ConnectionParams.h"

class QAction;

QT_BEGIN_NAMESPACE
namespace Ui { class ConnectionDialog; }
QT_END_NAMESPACE

class ConnectionDialog : public QDialog {
	Q_OBJECT

public:
	explicit ConnectionDialog(QWidget* parent = nullptr);
	~ConnectionDialog();

	void setDefaultPort(int port);
	void setAccessCode(const QString& code, bool remember);
	static bool requiresAccessCode(const QString& host);

	/// 重置全部控件到默认状态（新建连接每次打开时调用，清除上次残留输入）
	void resetToDefaults();

	/// 从 ConnectionParams 设置全部控件值
	void setConnectionParams(const ConnectionParams& params);
	/// 从控件读取并构建 ConnectionParams（内部复用已有 getter）
	ConnectionParams getConnectionParams() const;

	QString getHostname() const;
	QString getHostAddress() const;
	int getPort() const;

	int getColorDepth() const;
	bool getFullScreen() const;
	int getWindowWidth() const;
	int getWindowHeight() const;
	int getImageQuality() const;

	bool getViewOnly() const;
	bool getShareClipboard() const;
	bool getShowCursor() const;

	int getConnectionTimeout() const;
	bool getAutoReconnect() const;
	int getReconnectInterval() const;

	/// 校验当前主机地址/端口输入，失败时填充错误信息
	bool validateConnectionInfo(QString& errorMessage) const;
	/// 解析 "host[:port]" 输入；未携带端口时回退 defaultPort（纯函数）
	static void parseHostPort(const QString& input, int defaultPort,
	                          QString& host, int& port);

signals:
	void endpointChanged(const QString& host, int port);

protected:
	void accept() override;
	void changeEvent(QEvent* event) override;
	bool eventFilter(QObject* watched, QEvent* event) override;
	void showEvent(QShowEvent* event) override;

private slots:
	void onToggleCodeClicked();
	void onFullScreenToggled(bool checked);

private:
	void setupConnections();
	void updateEndpoint();
	void retranslateButtons();

	Ui::ConnectionDialog* ui;
	int m_defaultPort;
	QAction* m_toggleCodeAction = nullptr;
};
