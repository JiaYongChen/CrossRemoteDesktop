#pragma once

#include <QtCore/QCoreApplication>
#include <QtCore/QObject>
#include <QtGui/QContextMenuEvent>
#include <QtGui/QKeyEvent>
#include <QtGui/QKeySequence>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QMenu>

#include "common/clipboard/PrivateClipboard.h"

// 明文显示时，QLineEdit 默认复制操作会把识别码作为普通文本同步到远端。
// 在写剪贴板之前标记数据，避免依赖剪贴板变化信号的处理顺序。
class AccessCodeClipboard final : public QObject {
    Q_DECLARE_TR_FUNCTIONS(AccessCodeClipboard)
public:
    explicit AccessCodeClipboard(QLineEdit* edit) : QObject(edit), m_edit(edit) {
        edit->installEventFilter(this);
    }

protected:
    bool eventFilter(QObject*, QEvent* event) override {
        if (event->type() == QEvent::KeyPress) {
            auto* key = static_cast<QKeyEvent*>(event);
            const bool cut = key->matches(QKeySequence::Cut);
            if (!cut && !key->matches(QKeySequence::Copy)) return false;
            copySelection(cut);
            return true;
        }
        if (event->type() != QEvent::ContextMenu) return false;
        auto* menu = new QMenu(m_edit);
        menu->setAttribute(Qt::WA_DeleteOnClose);
        const bool editable = !m_edit->isReadOnly();
        const bool canCopy = m_edit->hasSelectedText() && m_edit->echoMode() == QLineEdit::Normal;
        if (editable) {
            menu->addAction(tr("撤销"), m_edit, &QLineEdit::undo)->setEnabled(m_edit->isUndoAvailable());
            menu->addAction(tr("重做"), m_edit, &QLineEdit::redo)->setEnabled(m_edit->isRedoAvailable());
            menu->addSeparator();
            menu->addAction(tr("剪切"), this, [this] { copySelection(true); })->setEnabled(canCopy);
        }
        menu->addAction(tr("复制"), this, [this] { copySelection(false); })->setEnabled(canCopy);
        if (editable) menu->addAction(tr("粘贴"), m_edit, &QLineEdit::paste);
        menu->addSeparator();
        menu->addAction(tr("全选"), m_edit, &QLineEdit::selectAll);
        menu->popup(static_cast<QContextMenuEvent*>(event)->globalPos());
        return true;
    }

private:
    void copySelection(bool cut) {
        if (m_edit->echoMode() != QLineEdit::Normal || !m_edit->hasSelectedText()) return;
        if (cut && m_edit->isReadOnly()) return;
        PrivateClipboard::copy(m_edit->selectedText());
        if (cut) m_edit->insert(QString{});
    }
    QLineEdit* m_edit;
};
