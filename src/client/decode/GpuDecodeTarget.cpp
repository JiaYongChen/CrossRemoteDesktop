#include "GpuDecodeTarget.h"

#include <cstring>
#include <limits>

#include <QtCore/QMetaObject>
#include <QtCore/QThread>
#include <QtGui/QOffscreenSurface>
#include <QtGui/QOpenGLContext>
#include <QtGui/QOpenGLExtraFunctions>

#include "common/logging/LoggingCategories.h"

// ════════════════ 构造 / 析构 ════════════════

GpuDecodeTarget::GpuDecodeTarget(QOpenGLContext* shareContext)
    : m_shareContext(shareContext) {
    // 必须在 GUI 线程预创建 QOffscreenSurface——其内部 QWindow 不允许跨线程创建
    if (m_shareContext) {
        m_offSurface = new QOffscreenSurface();
        m_offSurface->setFormat(m_shareContext->format());
        m_offSurface->create();
    }
}

GpuDecodeTarget::~GpuDecodeTarget() {
    if (m_ready) {
        qCWarning(lcClientGL) << "GpuDecodeTarget: 未调用 cleanup() 即销毁——资源可能泄漏";
        m_ready = false;
    }
    delete m_workerContext;
    m_workerContext = nullptr;
    delete m_offSurface;
    m_offSurface = nullptr;
}

// ════════════════ 生命周期 ════════════════

bool GpuDecodeTarget::initialize() {
    if (!m_shareContext) {
        qCWarning(lcClientGL) << "GpuDecodeTarget::initialize() — 无共享上下文";
        return false;
    }

    // 工作线程 GL 上下文改为延迟创建——在首次使用的线程上创建，
    // 避免 QOpenGLContext 跨线程 makeCurrent 的限制。
    m_ready = true;
    qCInfo(lcClientGL) << "GpuDecodeTarget: 初始化完成";
    return true;
}

bool GpuDecodeTarget::ensureWorkerContext() {
    if (m_workerContext) return true;
    if (!m_shareContext) return false;

    // 释放共享上下文与创建工作上下文必须在同一次 GUI 调用中完成。
    // 否则 GUI 可在 doneCurrent 返回后立即重绘，导致 wglShareLists 再次遇到忙碌上下文。
    QThread* workerThread = QThread::currentThread();
    const auto createContext = [this, workerThread]() {
        if (QOpenGLContext::currentContext() == m_shareContext) {
            m_shareContext->doneCurrent();
        }
        auto* workerContext = new QOpenGLContext();
        workerContext->setShareContext(m_shareContext);
        workerContext->setFormat(m_shareContext->format());
        if (!workerContext->create()
            || !QOpenGLContext::areSharing(m_shareContext, workerContext)) {
            qCWarning(lcClientGL) << "GpuDecodeTarget: 创建共享工作上下文失败，回退 GUI 线程上传";
            delete workerContext;
            return;
        }
        workerContext->moveToThread(workerThread);
        m_workerContext = workerContext;
    };
    if (m_shareContext->thread() != workerThread) {
        if (!QMetaObject::invokeMethod(m_shareContext, createContext, Qt::BlockingQueuedConnection)) {
            return false;
        }
    } else {
        createContext();
    }
    if (!m_workerContext) return false;

    // m_offSurface 已在构造中预创建（GUI 线程），此处仅需绑定上下文
    if (!m_offSurface) {
        qCCritical(lcClientGL) << "GpuDecodeTarget: QOffscreenSurface 未预创建";
        delete m_workerContext;
        m_workerContext = nullptr;
        return false;
    }

    if (!m_workerContext->makeCurrent(m_offSurface)) {
        qCWarning(lcClientGL) << "GpuDecodeTarget: 工作线程 GL 上下文激活失败，回退 GUI 线程上传";
        delete m_workerContext;
        m_workerContext = nullptr;
        return false;
    }
    initializeOpenGLFunctions();
    m_workerContext->doneCurrent();

    qCInfo(lcClientGL) << "GpuDecodeTarget: 工作线程 GL 上下文就绪（延迟创建）";
    return true;
}

void GpuDecodeTarget::cleanup() {
    m_ready = false;
    m_uploadFailed = false;
    if (!m_workerContext || !m_offSurface) return;

    qCDebug(lcClientGL) << "GpuDecodeTarget::cleanup() — context thread:" << m_workerContext->thread()
                          << "current thread:" << QThread::currentThread();

    // 仅在上下文所属线程调用 makeCurrent（Qt 线程亲和性限制）
    if (m_workerContext->thread() != QThread::currentThread()) {
        qCDebug(lcClientGL) << "GpuDecodeTarget::cleanup() — 跨线程清理，跳过 makeCurrent";
        delete m_workerContext;
        m_workerContext = nullptr;
        delete m_offSurface;
        m_offSurface = nullptr;
        return;
    }

    qCDebug(lcClientGL) << "GpuDecodeTarget::cleanup() — 同线程清理 GL 资源";
    m_workerContext->makeCurrent(m_offSurface);

    destroyPersistentPBOs();

    if (m_textureId[0] != 0) {
        glDeleteTextures(GuiConstants::TexCount, m_textureId);
        m_textureId[0] = 0;
        m_textureId[1] = 0;
        m_displayTexIndex.store(0);
    }

    for (int i = 0; i < GuiConstants::PboCount; ++i) {
        if (m_pbo[i].isCreated()) m_pbo[i].destroy();
    }
    m_pboAllocatedBytes = 0;
    m_pboWriteIdx = 0;
    m_texWidth = 0;
    m_texHeight = 0;

    m_workerContext->doneCurrent();
    qCInfo(lcClientGL) << "GpuDecodeTarget: GL 资源已清理";
}

// ════════════════ mapWriteBuffer ════════════════

unsigned char* GpuDecodeTarget::mapWriteBuffer(int width, int height) {
    if (!m_ready || m_uploadFailed || !ensureWorkerContext()) return nullptr;
    if (QOpenGLContext::currentContext() != m_workerContext) return nullptr;
    const qint64 bytes = static_cast<qint64>(width) * height * GuiConstants::RgbChannels;
    if (width <= 0 || height <= 0 || bytes > std::numeric_limits<int>::max()) return nullptr;

    ensureTextureSize(width, height);
    if (!ensurePboSize(width, height)) {
        m_uploadFailed = true;
        return nullptr;
    }

    m_pendingWidth = width;
    m_pendingHeight = height;

    // 持久映射路径：直接返回已映射指针（零开销）
    if (m_usePersistent && m_persistentPtr[m_pboWriteIdx]) {
        return static_cast<unsigned char*>(m_persistentPtr[m_pboWriteIdx]);
    }

    // 标准 PBO 路径：每次帧均需调用 glMapBufferRange
    QOpenGLBuffer& pbo = m_pbo[m_pboWriteIdx];
    if (!pbo.bind()) return nullptr;

    auto* f = m_workerContext->extraFunctions();
    if (!f) { pbo.release(); return nullptr; }

    void* mapped = f->glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0,
        static_cast<GLsizeiptr>(width) * height * GuiConstants::RgbChannels,
        GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
    pbo.release();

    if (!mapped) {
        m_uploadFailed = true;
        qCWarning(lcClientGL) << "GpuDecodeTarget: PBO 映射失败，切换到 GUI 线程上传";
    }
    return static_cast<unsigned char*>(mapped);
}

// ════════════════ commitWriteBuffer ════════════════

GLsync GpuDecodeTarget::commitWriteBuffer() {
    if (!m_ready || m_uploadFailed || !m_workerContext
        || QOpenGLContext::currentContext() != m_workerContext) return nullptr;

    auto* f = m_workerContext->extraFunctions();
    if (!f) return nullptr;

    const int width = m_pendingWidth;
    const int height = m_pendingHeight;

    // 确保纹理已创建（首次调用时纹理 ID 可能为 0）
    ensureTextureSize(width, height);

    const int targetIdx = 1 - m_displayTexIndex.load();

    // IDecodeTarget 的 RGB 缓冲为紧密排列，不继承其他上传操作的行布局。
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);

    if (m_usePersistent && m_persistentPboId[m_pboWriteIdx]) {
        // 持久映射路径：PBO 始终处于映射状态，直接 glTexSubImage2D
        f->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, m_persistentPboId[m_pboWriteIdx]);
        glBindTexture(GL_TEXTURE_2D, m_textureId[targetIdx]);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height,
                        GL_RGB, GL_UNSIGNED_BYTE, nullptr);
        f->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    } else {
        // 标准 PBO 路径：解除映射 → glTexSubImage2D
        QOpenGLBuffer& pbo = m_pbo[m_pboWriteIdx];
        if (!pbo.bind()) return nullptr;
        if (!f->glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER)) {
            pbo.release();
            m_uploadFailed = true;
            qCWarning(lcClientGL) << "GpuDecodeTarget: PBO 数据失效，切换到 GUI 线程上传";
            return nullptr;
        }

        glBindTexture(GL_TEXTURE_2D, m_textureId[targetIdx]);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height,
                        GL_RGB, GL_UNSIGNED_BYTE, nullptr);
        pbo.release();
    }

    GLsync fence = finishUpload();
    if (fence) {
        m_uploadedIndex = targetIdx;
        m_pboWriteIdx = (m_pboWriteIdx + 1) % GuiConstants::PboCount;
    }
    return fence;
}

GLsync GpuDecodeTarget::finishUpload() {
    const GLenum error = glGetError();
    if (error != GL_NO_ERROR) {
        m_uploadFailed = true;
        qCWarning(lcClientGL) << "GpuDecodeTarget: 纹理上传失败，切换到 GUI 线程上传，GL 错误:"
                             << Qt::hex << error;
        return nullptr;
    }
    auto* f = m_workerContext->extraFunctions();
    GLsync fence = f->glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!fence) {
        m_uploadFailed = true;
        qCWarning(lcClientGL) << "GpuDecodeTarget: 上传同步对象创建失败，切换到 GUI 线程上传";
        return nullptr;
    }
    f->glFlush();
    return fence;
}

// ════════════════ uploadPixels ════════════════

GLsync GpuDecodeTarget::uploadPixels(const unsigned char* data,
                                      int width, int height) {
    unsigned char* dst = mapWriteBuffer(width, height);
    if (!dst) return nullptr;

    const int totalBytes = width * height * GuiConstants::RgbChannels;
    std::memcpy(dst, data, static_cast<size_t>(totalBytes));
    return commitWriteBuffer();
}

// ════════════════ swapDisplay / displayTexture ════════════════

void GpuDecodeTarget::swapDisplay() {
    m_displayTexIndex.store(1 - m_displayTexIndex.load(), std::memory_order_release);
}

void GpuDecodeTarget::displayUpload(int index) {
    // 连续两次上传可能共用同一后台纹理。按 fence 对应的索引显示，
    // 避免第二次盲目翻转后采样切换前的桌面。
    m_displayTexIndex.store(index, std::memory_order_release);
}

GLuint GpuDecodeTarget::displayTexture() const {
    return m_textureId[m_displayTexIndex.load(std::memory_order_acquire)];
}

// ════════════════ ensureTextureSize ════════════════

bool GpuDecodeTarget::ensureTextureSize(int width, int height) {
    if (width == m_texWidth && height == m_texHeight)
        return false;

    if (m_textureId[0] != 0) {
        glDeleteTextures(GuiConstants::TexCount, m_textureId);
        m_textureId[0] = 0;
        m_textureId[1] = 0;
    }

    glGenTextures(GuiConstants::TexCount, m_textureId);
    for (int i = 0; i < GuiConstants::TexCount; ++i) {
        glBindTexture(GL_TEXTURE_2D, m_textureId[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8,
                     width, height, 0, GL_RGB, GL_UNSIGNED_BYTE, nullptr);
    }

    m_texWidth = width;
    m_texHeight = height;
    m_displayTexIndex.store(0);
    qCDebug(lcClientGL) << "GpuDecodeTarget: 纹理重建" << width << "x" << height;
    return true;
}

// ════════════════ ensurePboSize ════════════════

bool GpuDecodeTarget::ensurePboSize(int width, int height) {
    const int need = width * height * GuiConstants::RgbChannels;
    if (need == m_pboAllocatedBytes) return true;

    // 首次分配时使用持久映射 PBO
    if (!m_usePersistent && m_persistentPboId[0] == 0) {
        createPersistentPBOs(need);
        m_pboAllocatedBytes = need;  // 立即标记，防止下一个条件重复创建
    }
    if (m_usePersistent && need != m_pboAllocatedBytes) {
        // 尺寸变更 → 重建持久映射 PBO
        destroyPersistentPBOs();
        createPersistentPBOs(need);
        m_pboAllocatedBytes = need;
    }

    if (!m_usePersistent) {
        // 标准 PBO 路径
        for (int i = 0; i < GuiConstants::PboCount; ++i) {
            if (!m_pbo[i].isCreated()) {
                if (!m_pbo[i].create()) {
                    qCCritical(lcClientGL) << "GpuDecodeTarget: PBO" << i << "创建失败";
                    return false;
                }
                m_pbo[i].setUsagePattern(QOpenGLBuffer::StreamDraw);
            }
            m_pbo[i].bind();
            m_pbo[i].allocate(nullptr, need);
            m_pbo[i].release();
        }
    }

    m_pboAllocatedBytes = need;
    return true;
}

// ════════════════ 持久映射 PBO ════════════════

void GpuDecodeTarget::createPersistentPBOs(int size) {
    if (!m_workerContext) return;

    const bool hasBufferStorage = m_workerContext->hasExtension(
        QByteArrayLiteral("GL_ARB_buffer_storage"));
    if (!hasBufferStorage) {
        qCInfo(lcClientGL) << "GpuDecodeTarget: GL_ARB_buffer_storage 不支持——回退到标准 PBO";
        m_usePersistent = false;
        return;
    }

    using GLBufferStorageProc = void (*)(GLenum, GLsizeiptr, const void*, GLbitfield);
    auto glBufferStorageFn = reinterpret_cast<GLBufferStorageProc>(
        m_workerContext->getProcAddress(QByteArrayLiteral("glBufferStorage")));
    if (!glBufferStorageFn) {
        qCInfo(lcClientGL) << "GpuDecodeTarget: glBufferStorage 不可解析——回退到标准 PBO";
        m_usePersistent = false;
        return;
    }

    auto* f = m_workerContext->extraFunctions();
    if (!f) { m_usePersistent = false; return; }

    for (int i = 0; i < GuiConstants::PboCount; ++i) {
        f->glGenBuffers(1, &m_persistentPboId[i]);
        f->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, m_persistentPboId[i]);

        const GLbitfield storageFlags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
        glBufferStorageFn(GL_PIXEL_UNPACK_BUFFER, size, nullptr, storageFlags);

        const GLbitfield mapFlags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
        m_persistentPtr[i] = f->glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, size, mapFlags);

        if (!m_persistentPtr[i]) {
            qCCritical(lcClientGL) << "GpuDecodeTarget: 持久 PBO 映射失败，槽位" << i;
            destroyPersistentPBOs();
            m_usePersistent = false;
            return;
        }

        f->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }

    m_usePersistent = true;
    qCInfo(lcClientGL) << "GpuDecodeTarget: 持久 PBO 已创建 —"
                          << size << "bytes x" << GuiConstants::PboCount;
}

void GpuDecodeTarget::destroyPersistentPBOs() {
    auto* f = m_workerContext ? m_workerContext->extraFunctions() : nullptr;
    for (int i = 0; i < GuiConstants::PboCount; ++i) {
        if (m_persistentPboId[i] != 0 && f) {
            f->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, m_persistentPboId[i]);
            if (m_persistentPtr[i]) {
                f->glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
                m_persistentPtr[i] = nullptr;
            }
            f->glDeleteBuffers(1, &m_persistentPboId[i]);
            m_persistentPboId[i] = 0;
        } else if (m_persistentPboId[i] != 0) {
            // 无 GL 上下文时仅重置状态（闭包安全）
            m_persistentPtr[i] = nullptr;
            m_persistentPboId[i] = 0;
        }
    }
    m_usePersistent = false;
}

