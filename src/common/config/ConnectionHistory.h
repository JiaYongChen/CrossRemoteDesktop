#pragma once

#include <optional>

#include <QtCore/QDateTime>
#include <QtCore/QJsonArray>
#include <QtCore/QList>
#include <QtCore/QString>

#include "common/data/ConnectionParams.h"

/// 单条历史连接记录
struct HistoryEntry {
    ConnectionParams params;
    QDateTime        lastConnected;

    /// 显示名称：优先 hostname，回退 host
    [[nodiscard]] QString displayName() const;

    /// 搜索键："host:port"（用于过滤匹配）
    [[nodiscard]] QString searchKey() const;

private:
    friend class ConnectionHistory;
    // 解密失败时仅供原条目写回，不向连接参数、自动填充或认证流程暴露。
    QString m_unreadableAccessCode;
};

/// 连接历史数据管理（纯数据类，无 Qt 对象继承）
/// 不持有 QSettings，由调用方传入
class ConnectionHistory {
public:
    /// 从 JSON 数组加载历史
    void load(const QJsonArray &entries);

    /// 保存历史为 JSON 数组
    [[nodiscard]] QJsonArray save() const;
    /// 加密失败时调用方必须保留原有记录。
    [[nodiscard]] std::optional<QJsonArray> saveChecked() const;

    /// 去重：同 host+port 则更新时间戳 + 置顶；否则新增
    void addOrUpdate(const HistoryEntry &entry);

    /// 移除指定条目，返回是否确实移除了
    [[nodiscard]] bool remove(const QString &host, int port);

    /// 按关键词模糊匹配（host:port、hostname），关键词为空返回全部
    [[nodiscard]] QList<HistoryEntry> filter(const QString &keyword) const;

    /// 全部条目（按时间倒序：最新在前）
    [[nodiscard]] const QList<HistoryEntry> &entries() const;

private:
    QList<HistoryEntry> m_entries;
};
