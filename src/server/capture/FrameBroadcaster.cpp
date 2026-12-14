// src/server/capture/FrameBroadcaster.cpp
#include "server/capture/FrameBroadcaster.h"

#include <QtCore/QDateTime>
#include <QtCore/QMetaObject>

#include "common/logging/LoggingCategories.h"
#include "server/dataflow/DataFlowStructures.h"
#include "server/dataflow/QueueManager.h"
#include "server/session/ServerSession.h"

FrameBroadcaster::FrameBroadcaster(QueueManager* queueMgr, QObject* parent)
    : QObject(parent)
    , m_queueManager(queueMgr) {
}

void FrameBroadcaster::start() {
    m_active = true;
    qCDebug(lcServerCapture) << "FrameBroadcaster started";
}

void FrameBroadcaster::stop() {
    m_active = false;
    m_latestFrame = {};
    qCDebug(lcServerCapture) << "FrameBroadcaster stopped";
}

void FrameBroadcaster::addSubscriber(ServerSession* session) {
    if (session && !m_subscribers.contains(session)) {
        m_subscribers.insert(session);
        // 新会话不能依赖下一次桌面变化才收到首帧。
        if (m_active && m_latestFrame.isValid()) {
            CapturedFrame snapshot = m_latestFrame;
            // 这是本次订阅的快照，排队时限从补发时刻计算。
            snapshot.timestamp = QDateTime::currentDateTime();
            QMetaObject::invokeMethod(session, "enqueueFrame", Qt::QueuedConnection,
                                      Q_ARG(CapturedFrame, snapshot));
        }
        qCDebug(lcServerCapture) << "FrameBroadcaster: subscriber added, total:" << m_subscribers.size();
    }
}

void FrameBroadcaster::removeSubscriber(ServerSession* session) {
    if (m_subscribers.remove(session)) {
        qCDebug(lcServerCapture) << "FrameBroadcaster: subscriber removed, total:" << m_subscribers.size();
    }
}

void FrameBroadcaster::onFrameReady() {
    if (!m_active) return;

    CapturedFrame frame;
    if (!m_queueManager->dequeueCapturedFrame(frame) || !frame.isValid()) return;

    m_latestFrame = frame;
    broadcastFrame(frame);
}

void FrameBroadcaster::broadcastFrame(const CapturedFrame& frame) {
    for (auto* session : m_subscribers) {
        if (!session) continue;
        // frame 通过 Q_ARG 拷贝到 session 线程（CapturedFrame::image 是 shared_ptr，浅拷贝）
        QMetaObject::invokeMethod(session, "enqueueFrame", Qt::QueuedConnection,
                                  Q_ARG(CapturedFrame, frame));
    }
}
