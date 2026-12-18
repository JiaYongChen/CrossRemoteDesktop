#pragma once

#include <QtCore/QtGlobal>

#ifdef Q_OS_WIN
#include <memory>

#include <QtCore/QCoreApplication>
#include <QtCore/QJsonObject>
#include <QtCore/QList>
#include <QtCore/QPair>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtWidgets/QWidget>

/// 单次安装、启动或更新的诊断。结果由进程退出码决定，管道仅传递显示信息。
class ServiceUpdateDiagnostics final {
    Q_DECLARE_TR_FUNCTIONS(ServiceUpdateDiagnostics)
public:
    enum class Operation { Inspect, Install, Start, Update };

    explicit ServiceUpdateDiagnostics(Operation operation, const QString& logDirectory = {});
    ~ServiceUpdateDiagnostics();

    [[nodiscard]] QStringList powershellArguments(const QString& script, const QString& source,
        const QString& version, const QString& configuration, const QString& digest, const QString& frontendDigest,
        const QString& providerContract);
    void drain(quint32 pid);
    void record(const QJsonObject& event);
    void finish(unsigned long code, bool scriptResult = true);
    [[nodiscard]] QString logPath() const;
    [[nodiscard]] QString summary() const;
    [[nodiscard]] bool rebootRequired() const;
    [[nodiscard]] bool canRetry() const;
    [[nodiscard]] bool showFailure(QWidget* parent) const;

private:
    struct Channel;
    [[nodiscard]] QString title() const;
    [[nodiscard]] QList<QPair<QString, QString>> details() const;
    [[nodiscard]] static QString stageName(const QString& stage);
    void append(const QString& line);

    const Operation m_operation;
    std::unique_ptr<Channel> m_channel;
    QString m_path;
    QString m_id;
    QString m_stage;
    QString m_file;
    QStringList m_holders;
    QString m_reason;
    QString m_detailCode;
    QString m_rollback;
    QString m_rollbackError;
    QString m_backup;
    unsigned long m_exitCode = 0;
    bool m_scriptResult = true;
    bool m_hasError = false;
};
#endif
