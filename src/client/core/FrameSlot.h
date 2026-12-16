#pragma once

#include <chrono>

#include <QtCore/QSize>
#include <QtGui/QImage>
#include <QtGui/qopengl.h>

struct FrameSlot {
    QImage image;
    QSize   remoteSize;
    std::chrono::steady_clock::time_point arrivalTs;
    GLsync  uploadFence = nullptr;  // Set by worker thread when GL upload is done
    quint64 generation = 0;        // 入队时所在的桌面，切换后不再显示
    int textureIndex = -1;         // 与本次上传 fence 对应的纹理
};
