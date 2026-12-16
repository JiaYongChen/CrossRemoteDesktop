#include <cstring>

#include <QtCore/QCoreApplication>
#include <QtGui/QColor>
#include <QtGui/QImage>
#include <QtGui/QOpenGLContext>
#include <QtGui/QOpenGLFunctions>
#include <QtGui/QOpenGLExtraFunctions>
#include <QtTest/QTest>
#include <QtWidgets/QApplication>

#include "client/decode/GpuDecodeTarget.h"
#include "client/window/GLTextureViewport.h"

class TestViewport : public GLTextureViewport {
public:
    // 模拟 Qt 丢弃上一帧 FBO 后留下的任意像素，再检查本次绘制结果。
    QColor paintOverColor(const QColor& color, const QPoint& point)
    {
        makeCurrent();
        auto* f = context()->functions();
        f->glClearColor(color.redF(), color.greenF(), color.blueF(), 1.0f);
        f->glClear(GL_COLOR_BUFFER_BIT);
        f->glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        paintGL();
        unsigned char pixel[4] = {};
        const qreal dpr = devicePixelRatioF();
        f->glReadPixels(static_cast<int>(point.x() * dpr),
                        static_cast<int>((height() - point.y() - 1) * dpr),
                        1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        doneCurrent();
        return QColor(pixel[0], pixel[1], pixel[2], pixel[3]);
    }
};

class TestRenderSurface : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        if (!QApplication::instance()) {
            int argc = 0;
            char **argv = nullptr;
            m_app = new QApplication(argc, argv);
        }
    }

    void cleanupTestCase()
    {
        delete m_app;
        m_app = nullptr;
    }

    void testViewportCreatesWithoutCrash()
    {
        GLTextureViewport vp;
        vp.resize(960, 540);
        QVERIFY(vp.decodeTarget() == nullptr);  // GL 未初始化前无解码目标
    }

    void testCoordinateMappingIdentityWithoutTexture()
    {
        // 坐标映射在没有纹理上传时使用空尺寸（此时映射为恒等）
        GLTextureViewport vp;
        vp.resize(960, 540);

        // 无纹理时 mapToRemote 为恒等映射
        QPoint local(480, 270);
        QPoint remote = vp.mapToRemote(local);
        QCOMPARE(remote, local);
    }

    void testBeforeFirstFrameClearsFramebuffer()
    {
        if (QApplication::platformName() == QStringLiteral("offscreen")
            || QApplication::platformName() == QStringLiteral("minimal")) {
            QSKIP("当前 Qt 平台插件不支持 QOpenGLWidget");
        }
        TestViewport vp;
        vp.setAttribute(Qt::WA_DontShowOnScreen);
        vp.resize(128, 128);
        vp.show();
        QTRY_VERIFY(vp.isValid());
        QCOMPARE(vp.paintOverColor(Qt::magenta, QPoint(64, 64)), QColor(Qt::black));
        vp.forceRepaint();
        QCOMPARE(vp.paintOverColor(Qt::green, QPoint(64, 64)), QColor(Qt::black));
    }

    void testUploadErrorFallsBackToCpuImage()
    {
        if (QApplication::platformName() == QStringLiteral("offscreen")
            || QApplication::platformName() == QStringLiteral("minimal")) {
            QSKIP("当前 Qt 平台插件不支持 QOpenGLWidget");
        }
        TestViewport viewport;
        viewport.setAttribute(Qt::WA_DontShowOnScreen);
        viewport.resize(128, 64);
        viewport.show();
        QTRY_VERIFY(viewport.isValid());
        auto* target = viewport.decodeTarget();
        QVERIFY(target->ensureWorkerContext());
        QVERIFY(target->workerContext()->makeCurrent(target->offscreenSurface()));
        QImage image(64, 32, QImage::Format_RGB888);
        image.fill(Qt::cyan);
        unsigned char* pixels = target->mapWriteBuffer(image.width(), image.height());
        QVERIFY(pixels);
        std::memcpy(pixels, image.constBits(), static_cast<size_t>(image.width() * image.height() * 3));

        // 缩小后台纹理，制造真实的上传范围错误，验证失败不能返回有效 fence。
        auto* gl = target->workerContext()->extraFunctions();
        gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, 1, 1, 0, GL_RGB, GL_UNSIGNED_BYTE, nullptr);
        QCOMPARE(gl->glGetError(), GLenum(GL_NO_ERROR));
        QVERIFY(target->commitWriteBuffer() == nullptr);
        QCOMPARE(gl->glGetError(), GLenum(GL_NO_ERROR));
        QVERIFY(target->mapWriteBuffer(image.width(), image.height()) == nullptr);
        target->workerContext()->doneCurrent();

        TripleBuffer<FrameSlot> frames;
        viewport.attachFrameBuffer(&frames);
        FrameSlot* slot = nullptr;
        const int index = frames.acquireWrite(slot);
        slot->image = image;
        slot->remoteSize = image.size();
        frames.commitWrite(index);
        QCOMPARE(viewport.paintOverColor(Qt::magenta, QPoint(64, 32)), QColor(Qt::cyan));
    }

    void testRepaintWithoutNewFrame_data()
    {
        QTest::addColumn<bool>("workerUpload");
        QTest::newRow("cpu-image") << false;
        QTest::newRow("shared-texture") << true;
    }

    void testDesktopChangeRejectsLateFrame_data() { testRepaintWithoutNewFrame_data(); }

    void testDesktopChangeRejectsLateFrame()
    {
        QFETCH(bool, workerUpload);
        if (QApplication::platformName() == QStringLiteral("offscreen")
            || QApplication::platformName() == QStringLiteral("minimal"))
            QSKIP("当前 Qt 平台插件不支持 QOpenGLWidget");
        TripleBuffer<FrameSlot> frames;
        TestViewport vp;
        vp.setAttribute(Qt::WA_DontShowOnScreen);
        vp.resize(128, 128);
        vp.show();
        QTRY_VERIFY(vp.isValid());
        vp.attachFrameBuffer(&frames);
        auto* target = vp.decodeTarget();
        QVERIFY(target && target->ensureWorkerContext());
        const QPoint center(64, 64);
        const auto publish = [&](quint64 generation, Qt::GlobalColor color) {
            FrameSlot* slot = nullptr;
            const int index = frames.acquireWrite(slot);
            QImage image(64, 32, QImage::Format_RGB888);
            image.fill(color);
            slot->generation = generation;
            slot->remoteSize = image.size();
            if (workerUpload) {
                QVERIFY(target->workerContext()->makeCurrent(target->offscreenSurface()));
                slot->uploadFence = target->uploadPixels(image.constBits(), 64, 32);
                slot->textureIndex = target->uploadedTextureIndex();
                target->workerContext()->doneCurrent();
                QVERIFY(slot->uploadFence);
            } else {
                slot->image = image;
            }
            frames.commitWrite(index);
        };
        publish(0, Qt::red);
        QCOMPARE(vp.paintOverColor(Qt::green, center), QColor(Qt::red));
        publish(0, Qt::magenta);
        vp.invalidateFrames(1);
        QCOMPARE(vp.paintOverColor(Qt::green, center), QColor(Qt::black));
        QCOMPARE(vp.mapToRemote(center), center);
        publish(0, Qt::yellow); // 切换之前已开始、切换之后才完成的帧
        QCOMPARE(vp.paintOverColor(Qt::red, center), QColor(Qt::black));
        vp.forceRepaint();
        QCOMPARE(vp.paintOverColor(Qt::red, center), QColor(Qt::black));
        publish(1, Qt::cyan);
        QCOMPARE(vp.paintOverColor(Qt::green, center), QColor(Qt::cyan));
        QCOMPARE(vp.mapToRemote(center), QPoint(32, 16));
    }

    void testRepaintWithoutNewFrame()
    {
        QFETCH(bool, workerUpload);
        if (QApplication::platformName() == QStringLiteral("offscreen")
            || QApplication::platformName() == QStringLiteral("minimal")) {
            QSKIP("当前 Qt 平台插件不支持 QOpenGLWidget");
        }
        TripleBuffer<FrameSlot> frames;
        TestViewport vp;
        vp.setAttribute(Qt::WA_DontShowOnScreen);
        vp.resize(128, 128);
        vp.show();
        QTRY_VERIFY(vp.isValid());
        QVERIFY(vp.decodeTarget());
        auto* target = vp.decodeTarget();
        QVERIFY(target->ensureWorkerContext());
        QVERIFY(target->workerContext()->makeCurrent(target->offscreenSurface()));

        const QColor remoteColor(32, 96, 192);
        QImage remoteFrame(64, 32, QImage::Format_RGB888);
        remoteFrame.fill(remoteColor);
        FrameSlot* slot = nullptr;
        const int index = frames.acquireWrite(slot);
        if (workerUpload) {
            slot->uploadFence = target->uploadPixels(remoteFrame.constBits(), 64, 32);
            QVERIFY(slot->uploadFence);
        } else {
            slot->image = remoteFrame;
        }
        slot->remoteSize = remoteFrame.size();
        target->workerContext()->doneCurrent();
        frames.commitWrite(index);
        vp.attachFrameBuffer(&frames);

        QCOMPARE(vp.paintOverColor(Qt::magenta, QPoint(64, 64)), remoteColor);
        // 不提交新帧：窗口曝光、光标更新和网络帧间隔均应继续显示远程纹理。
        QCOMPARE(vp.paintOverColor(Qt::green, QPoint(64, 64)), remoteColor);
        QCOMPARE(vp.paintOverColor(Qt::magenta, QPoint(64, 8)), QColor(Qt::black));
        vp.resize(160, 128);
        QCoreApplication::processEvents();
        QCOMPARE(vp.paintOverColor(Qt::green, QPoint(80, 64)), remoteColor);
        QCOMPARE(vp.paintOverColor(Qt::magenta, QPoint(80, 8)), QColor(Qt::black));

        // 下一帧改变分辨率和宽高比时，显示区域也必须随远程帧更新。
        remoteFrame = QImage(32, 64, QImage::Format_RGB888);
        remoteFrame.fill(Qt::yellow);
        const int nextIndex = frames.acquireWrite(slot);
        if (workerUpload) {
            QVERIFY(target->workerContext()->makeCurrent(target->offscreenSurface()));
            slot->uploadFence = target->uploadPixels(remoteFrame.constBits(), 32, 64);
            QVERIFY(slot->uploadFence);
            target->workerContext()->doneCurrent();
        } else {
            slot->image = remoteFrame;
        }
        slot->remoteSize = remoteFrame.size();
        frames.commitWrite(nextIndex);
        QCOMPARE(vp.paintOverColor(Qt::magenta, QPoint(80, 64)), QColor(Qt::yellow));
        QCOMPARE(vp.paintOverColor(Qt::green, QPoint(8, 64)), QColor(Qt::black));

        if (!workerUpload) {
            // CPU 回退后恢复共享纹理，再退回 CPU 时，必须使用最近一帧的来源。
            remoteFrame.fill(Qt::red);
            const int gpuIndex = frames.acquireWrite(slot);
            QVERIFY(target->workerContext()->makeCurrent(target->offscreenSurface()));
            slot->image = QImage();
            slot->uploadFence = target->uploadPixels(remoteFrame.constBits(), 32, 64);
            QVERIFY(slot->uploadFence);
            target->workerContext()->doneCurrent();
            frames.commitWrite(gpuIndex);
            QCOMPARE(vp.paintOverColor(Qt::magenta, QPoint(80, 64)), QColor(Qt::red));

            remoteFrame.fill(Qt::green);
            const int cpuIndex = frames.acquireWrite(slot);
            slot->image = remoteFrame;
            slot->uploadFence = nullptr;
            frames.commitWrite(cpuIndex);
            QCOMPARE(vp.paintOverColor(Qt::magenta, QPoint(80, 64)), QColor(Qt::green));
        }
    }

private:
    QApplication *m_app = nullptr;
};

QTEST_MAIN(TestRenderSurface)
#include "test_render_surface.moc"
