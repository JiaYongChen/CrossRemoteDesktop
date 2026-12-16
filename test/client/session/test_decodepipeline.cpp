#include <memory>

#include <QtCore/QBuffer>
#include <QtCore/QString>
#include <QtGui/QColor>
#include <QtGui/QImage>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>
#include <QtWidgets/QApplication>

#include "client/decode/GpuDecodeTarget.h"
#include "client/session/DecodePipeline.h"
#include "client/window/GLTextureViewport.h"

/// DecodePipeline 重启机制：GL 上下文重建后管线必须可经 stop() → start() 重启
/// （RemoteDesktopSession 的 glContextReady 处理器依赖此重启路径恢复解码）
class DecodePipelineRestartTest : public QObject {
    Q_OBJECT
private slots:
    void startStopStartCycleRestartsPipeline();
    void desktopChangeDiscardsQueuedFrames();
    void decodedJpegReachesViewport_data();
    void decodedJpegReachesViewport();
};

void DecodePipelineRestartTest::desktopChangeDiscardsQueuedFrames() {
    DecodePipeline pipeline(QStringLiteral("generation-test"));
    pipeline.start();
    QImage image(32, 16, QImage::Format_RGB888);
    image.fill(Qt::cyan);
    ScreenData data;
    QBuffer buffer(&data.imageData);
    QVERIFY(buffer.open(QIODevice::WriteOnly));
    QVERIFY(image.save(&buffer, "JPEG"));
    data.width = 32;
    data.height = 16;
    data.dataSize = static_cast<quint32>(data.imageData.size());
    QVERIFY(pipeline.enqueueFrame(data, image.size()));
    pipeline.invalidateFrames();
    QVERIFY(pipeline.isRunning());
    QVERIFY(pipeline.enqueueFrame(data, image.size()));
    FrameSlot* slot = nullptr;
    const auto received = [&] {
        pipeline.frameBuffer()->getReadSlot(slot);
        return slot && slot->generation == 1 && !slot->image.isNull();
    };
    QTRY_VERIFY_WITH_TIMEOUT(received(), 3000);
    QCOMPARE(slot->remoteSize, image.size());
    pipeline.stop();
}

void DecodePipelineRestartTest::decodedJpegReachesViewport_data() {
    QTest::addColumn<bool>("workerUpload");
    QTest::addColumn<bool>("unavailableTarget");
    QTest::addColumn<QSize>("sourceSize");
    for (const QSize& size : {QSize(64, 32), QSize(1365, 33), QSize(1366, 768), QSize(1367, 35)}) {
        const QByteArray prefix = QStringLiteral("%1x%2-").arg(size.width()).arg(size.height()).toUtf8();
        QTest::newRow((prefix + "worker-gl-upload").constData()) << true << false << size;
        QTest::newRow((prefix + "cpu-gui-upload").constData()) << false << false << size;
        QTest::newRow((prefix + "unavailable-gl-target").constData()) << true << true << size;
    }
}

void DecodePipelineRestartTest::decodedJpegReachesViewport() {
    QFETCH(bool, workerUpload);
    QFETCH(bool, unavailableTarget);
    QFETCH(QSize, sourceSize);
    if (QApplication::platformName() == QStringLiteral("offscreen")
        || QApplication::platformName() == QStringLiteral("minimal")) {
        QSKIP("当前 Qt 平台插件不支持 QOpenGLWidget");
    }
    std::unique_ptr<GpuDecodeTarget> failedTarget;
    DecodePipeline pipeline(QStringLiteral("render-test"));
    GLTextureViewport viewport;
    viewport.setAttribute(Qt::WA_DontShowOnScreen);
    viewport.resize(128, 64);
    connect(&viewport, &GLTextureViewport::glResourcesAboutToBeDestroyed,
            &pipeline, &DecodePipeline::stop);
    viewport.show();
    QTRY_VERIFY(viewport.isValid());
    viewport.attachFrameBuffer(pipeline.frameBuffer());
    pipeline.setGLViewport(&viewport);
    if (workerUpload) {
        if (unavailableTarget) {
            failedTarget = std::make_unique<GpuDecodeTarget>(nullptr);
            QVERIFY(!failedTarget->initialize());
        }
        pipeline.setDecodeTarget(unavailableTarget ? failedTarget.get() : viewport.decodeTarget());
        pipeline.notifyGLReady();
    }
    QSignalSpy errors(&pipeline, &DecodePipeline::decodeError);

    const QColor expected(32, 96, 192);
    QImage source(sourceSize, QImage::Format_RGB888);
    source.fill(expected);
    ScreenData data;
    QBuffer buffer(&data.imageData);
    QVERIFY(buffer.open(QIODevice::WriteOnly));
    QVERIFY(source.save(&buffer, "JPEG", 95));
    data.width = static_cast<quint16>(source.width());
    data.height = static_cast<quint16>(source.height());
    data.dataSize = static_cast<quint32>(data.imageData.size());

    pipeline.start();
    // 首帧可能在解码线程完成 GL 初始化前到达，必须一次投递成功。
    QVERIFY(pipeline.enqueueFrame(data, source.size()));
    const auto renderedExpectedColor = [&]() {
        const QImage rendered = viewport.grabFramebuffer();
        if (rendered.isNull()) return false;
        const QColor actual = rendered.pixelColor(rendered.width() / 2, rendered.height() / 2);
        return qAbs(actual.red() - expected.red()) <= 4
            && qAbs(actual.green() - expected.green()) <= 4
            && qAbs(actual.blue() - expected.blue()) <= 4;
    };
    QTRY_VERIFY_WITH_TIMEOUT(renderedExpectedColor(), 3000);
    QCOMPARE(errors.count(), 0);
    pipeline.stop();
}

void DecodePipelineRestartTest::startStopStartCycleRestartsPipeline() {
    DecodePipeline pipeline(QStringLiteral("restart-test"));
    QVERIFY(!pipeline.isRunning());

    pipeline.start();
    QVERIFY(pipeline.isRunning());

    pipeline.stop();
    QVERIFY(!pipeline.isRunning());

    // GL 上下文重建场景：先 stop 再 start，管线必须恢复运行
    pipeline.start();
    QVERIFY(pipeline.isRunning());

    pipeline.stop();
    QVERIFY(!pipeline.isRunning());
}

QTEST_MAIN(DecodePipelineRestartTest)
#include "test_decodepipeline.moc"
