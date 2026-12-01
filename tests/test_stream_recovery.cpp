#include "harmonycast/StreamSession.h"
#include "harmonycast/VideoDecoder.h"
#include "harmonycast/Logger.h"
#include "harmonycast/ScreenView.h"
#include "harmonycast/IconManager.h"
#include "harmonycast/SnapshotCapture.h"
#include <QApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QDir>
#include <QImage>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QNetworkProxy>
#include <QImageReader>
#include <iostream>
#include <cstring>
#include <stdexcept>

using namespace harmonycast;

static void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template<class Predicate> static void waitUntil(Predicate predicate, int timeout = 8000) {
    QElapsedTimer timer;
    timer.start();
    while (!predicate() && timer.elapsed() < timeout) {
        QCoreApplication::processEvents();
        QThread::msleep(2);
    }
    check(predicate(), "stream recovery did not finish in time");
}

static QByteArray rawFrame() {
    QByteArray data(32 + 16, '\0');
    std::memcpy(data.data(), "HCR2", 4);
    data[7] = 2; data[11] = 2; data[15] = 8; data[19] = 16; data[23] = 2; data[27] = 2;
    std::fill(data.begin() + 32, data.end(), char(127));
    return data;
}

static void testSoftwareMode() {
    const auto oldOpenGl = qgetenv("QT_OPENGL"), oldMode = qgetenv("HARMONYCAST_SOFTWARE_RENDERING");
    for (const auto* flag : {"QT_OPENGL", "HARMONYCAST_SOFTWARE_RENDERING"}) {
        qunsetenv("QT_OPENGL");
        qunsetenv("HARMONYCAST_SOFTWARE_RENDERING");
        qputenv(flag, QByteArray(flag) == "QT_OPENGL" ? "software" : "1");
        VideoDecoder decoder;
        check(decoder.init(64, 48, true), "software mode could not initialize decoder");
        check(!decoder.isHardwareAccelerated(), "software rendering mode still enables GPU video decoding");
    }
    if (oldOpenGl.isNull()) qunsetenv("QT_OPENGL"); else qputenv("QT_OPENGL", oldOpenGl);
    if (oldMode.isNull()) qunsetenv("HARMONYCAST_SOFTWARE_RENDERING"); else qputenv("HARMONYCAST_SOFTWARE_RENDERING", oldMode);
}

static std::shared_ptr<HdcClient> fakeClient() {
    return std::make_shared<HdcClient>(QCoreApplication::applicationFilePath().toStdString());
}

static Device testDevice() { Device device; device.serial = "stream-recovery-test"; return device; }

static QByteArray commandLog() {
    QFile file(QString::fromUtf8(qgetenv("HC_STREAM_TEST_CALLS")));
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

static void resetCommands(const char* mode) {
    qputenv("HC_STREAM_TEST_MODE", mode);
    qputenv("HC_STREAM_TEST_CALLS", (QString::fromUtf8(qgetenv("HC_STREAM_TEST_DIR")) +
                                    "/" + QString::fromLatin1(mode) + ".log").toUtf8());
    QFile file(QString::fromUtf8(qgetenv("HC_STREAM_TEST_CALLS")));
    check(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "command log unavailable");
}

static void testLocalProxyBypass() {
    const auto oldProxy = QNetworkProxy::applicationProxy();
    QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::HttpProxy, "192.0.2.1", 1));
    QTcpServer server;
    server.setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
    check(server.listen(QHostAddress::LocalHost, 0), "proxy bypass test server unavailable");
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
        auto* peer = server.nextPendingConnection(); peer->setParent(&server); peer->write(rawFrame());
    });
    StreamSession session(fakeClient(), testDevice(), 60, 8000000, 0, nullptr, {3000, 1000});
    bool frame = false;
    QObject::connect(&session, &StreamSession::frameReady, &session, [&](const DecodedFrame&) { frame = true; });
    session.start();
    auto* socket = session.findChild<QTcpSocket*>();
    check(socket && socket->proxy().type() == QNetworkProxy::NoProxy, "video loopback inherits the system proxy");
    socket->connectToHost(QHostAddress::LocalHost, server.serverPort());
    waitUntil([&] { return frame; });
    check(session.controlChannel()->connectToHost("127.0.0.1", server.serverPort()), "control loopback inherits the system proxy");
    session.stop();
    QNetworkProxy::setApplicationProxy(oldProxy);
}

static void testSilentConnection() {
    qputenv("HC_STREAM_TEST_MODE", "normal");
    QTcpServer server;
    check(server.listen(QHostAddress::LocalHost, 0), "test stream server could not listen");
    QPointer<QTcpSocket> peer;
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] { peer = server.nextPendingConnection(); peer->setParent(&server); });
    StreamSession session(fakeClient(), testDevice(), 60, 8000000, 0, nullptr, {3000, 250});
    QStringList statuses;
    QString failure;
    QObject::connect(&session, &StreamSession::statusChanged, &session, [&](const QString& text) { statuses << text; });
    QObject::connect(&session, &StreamSession::streamFinished, &session, [&](const QString& text) { failure = text; });
    session.start();
    auto* socket = session.findChild<QTcpSocket*>();
    check(socket, "video socket missing");
    socket->connectToHost(QHostAddress::LocalHost, server.serverPort());
    waitUntil([&] { return session.isFallbackSnapshot(); });
    check(statuses.join('\n').contains("首帧"), "silent TCP connection has no first-frame explanation");
    waitUntil([&] { return !failure.isEmpty(); });
    check(!session.isActive() && failure.contains("兼容截图"), "failed snapshot recovery keeps the session connected forever");
}

static void testStalledFramesAndStop() {
    qputenv("HC_STREAM_TEST_MODE", "normal");
    QTcpServer server;
    check(server.listen(QHostAddress::LocalHost, 0), "frame server unavailable");
    QPointer<QTcpSocket> peer;
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
        peer = server.nextPendingConnection(); peer->setParent(&server); peer->write(rawFrame());
    });
    StreamSession session(fakeClient(), testDevice(), 60, 8000000, 0, nullptr, {3000, 350});
    int frames = 0;
    QObject::connect(&session, &StreamSession::frameReady, &session, [&](const DecodedFrame&) { ++frames; });
    session.start();
    auto* socket = session.findChild<QTcpSocket*>();
    socket->connectToHost(QHostAddress::LocalHost, server.serverPort());
    waitUntil([&] { return frames == 1; });
    QTimer sender;
    sender.setInterval(70);
    QObject::connect(&sender, &QTimer::timeout, &server, [&] { if (peer) peer->write(rawFrame()); });
    sender.start();
    waitUntil([&] { return frames >= 8; });
    check(!session.isFallbackSnapshot(), "healthy frames triggered recovery");
    sender.stop();
    waitUntil([&] { return session.isFallbackSnapshot(); });
    session.stop();
    bool finishedAfterStop = false;
    QObject::connect(&session, &StreamSession::streamFinished, &session, [&](const QString&) { finishedAfterStop = true; });
    QElapsedTimer after;
    after.start();
    waitUntil([&] { return after.elapsed() > 450; });
    check(!finishedAfterStop && !session.isActive(), "stopped session emitted a stale recovery failure");
}

static void testLaunchFailure() {
    qputenv("HC_STREAM_TEST_MODE", "push-failed");
    StreamSession session(fakeClient(), testDevice(), 60, 8000000, 0, nullptr, {3000, 1200});
    QStringList statuses;
    QObject::connect(&session, &StreamSession::statusChanged, &session, [&](const QString& text) { statuses << text; });
    session.start();
    waitUntil([&] { return session.isFallbackSnapshot(); });
    check(statuses.join('\n').contains("采屏程序传输失败"), "capture binary upload failure was hidden");
    session.stop();
}

static void testCompatibilitySummaryAndRecovery() {
    resetCommands("snapshot-success");
    StreamSession session(fakeClient(), testDevice(), 60, 8000000, 0, nullptr, {3000, 1500});
    QStringList statuses;
    int frames = 0;
    QObject::connect(&session, &StreamSession::statusChanged, &session, [&](const QString& text) { statuses << text; });
    QObject::connect(&session, &StreamSession::frameReady, &session, [&](const DecodedFrame&) { ++frames; });
    session.start();
    waitUntil([&] { return frames >= 2; });
    const auto visible = statuses.join('\n');
    check(session.isFallbackSnapshot() && visible.contains("系统") && visible.contains("已启用兼容截图"),
          "missing device APIs do not lead to a confirmed snapshot recovery");
    check(!visible.contains("libnative_display_manager") && !visible.contains("symbol not found") &&
          !visible.contains("__HC_CAPTURE_FAILED__"), "raw loader diagnostics fill the user-facing status");
    QStringList diagnostics;
    for (const auto& line : Logger::getRecentLogs(100)) diagnostics << line;
    check(diagnostics.join('\n').contains("libnative_display_manager.so"), "native launch diagnostics were lost");
    check(commandLog().contains("&& snapshot_display"), "each capture does not remove the previous remote image");
    const QString artifacts = QString::fromUtf8(qgetenv("HC_STREAM_TEST_ARTIFACTS"));
    if (!artifacts.isEmpty()) {
        ScreenView view;
        view.setPalette(IconManager::getAppPalette());
        view.resize(960, 640);
        for (const auto& status : statuses) {
            if (status.contains("正在切换兼容截图")) view.setStatusMessage(status);
        }
        view.show();
        QCoreApplication::processEvents();
        check(view.grab().save(artifacts + "/capture-fallback.png"), "fallback preview unavailable");
    }
    session.stop();
}

static void testStopOnRecoveryStatus() {
    resetCommands("snapshot-success");
    StreamSession session(fakeClient(), testDevice());
    bool recovered = false;
    int frames = 0;
    QObject::connect(&session, &StreamSession::statusChanged, &session, [&](const QString& status) {
        if (status.contains("已启用兼容截图")) {
            recovered = true;
            session.stop();
        }
    });
    QObject::connect(&session, &StreamSession::frameReady, &session, [&](const DecodedFrame&) { ++frames; });
    session.start();
    waitUntil([&] { return recovered; });
    check(!session.isActive() && frames == 0, "stopping from the recovery notification still delivers a frame");
}

static void testUnavailableHdc() {
    StreamSession session(nullptr, testDevice());
    QString error;
    QObject::connect(&session, &StreamSession::streamFinished, &session, [&](const QString& text) { error = text; });
    session.start();
    waitUntil([&] { return !error.isEmpty(); });
    check(!session.isActive() && error.contains("HDC"), "missing HDC leaves a snapshot worker running");
}

static void testSnapshotFailures(const char* mode, const QString& expected, int validFrames = 0) {
    resetCommands(mode);
    StreamSession session(fakeClient(), testDevice(), 60, 8000000, 0, nullptr, {3000, 1500});
    QString failure;
    int frames = 0;
    QObject::connect(&session, &StreamSession::frameReady, &session, [&](const DecodedFrame&) { ++frames; });
    QObject::connect(&session, &StreamSession::streamFinished, &session, [&](const QString& text) { failure = text; });
    session.start();
    // Both native services can be tried before the snapshot watchdog starts.
    waitUntil([&] { return !failure.isEmpty(); }, 8000);
    check(!session.isActive() && failure.contains(expected), "snapshot failure loses its stage or leaves the session running");
    check(validFrames == 0 ? frames == 0 : frames > 0 && frames <= validFrames,
          "failed capture or transfer reused a stale local/remote image");
    if (QByteArray(mode) == "snapshot-permission") {
        check(!commandLog().contains("file recv"), "exit-zero snapshot failure still attempts a transfer");
    }
}

static void testLegacySnapshotResize(const char* mode = "snapshot-no-resize") {
    resetCommands(mode);
    StreamSession session(fakeClient(), testDevice(), 60, 8000000, 0, nullptr, {3000, 1500});
    session.setQuality(3, 2500000);
    int frames = 0;
    QString failure;
    QObject::connect(&session, &StreamSession::frameReady, &session, [&](const DecodedFrame&) { ++frames; });
    QObject::connect(&session, &StreamSession::streamFinished, &session, [&](const QString& text) { failure = text; });
    session.start();
    waitUntil([&] { return frames >= 3; });
    check(failure.isEmpty() && session.isActive(), "legacy screenshot tool cannot recover without resize options");
    int resizeCalls = 0;
    for (const auto& line : commandLog().split('\n')) if (line.contains("snapshot_display") && line.contains(" -w ")) ++resizeCalls;
    check(resizeCalls == 1, "unsupported resize options keep being sent to the device");
    session.stop();
}

static void testSnapshotTransferTimeout() {
    resetCommands("snapshot-slow-transfer");
    // Allow instrumented HDC children to reach recv before the watchdog fires.
    StreamSession session(fakeClient(), testDevice(), 60, 8000000, 0, nullptr, {3000, 900});
    QString failure;
    QObject::connect(&session, &StreamSession::streamFinished, &session, [&](const QString& error) { failure = error; });
    session.start();
    waitUntil([&] { return !failure.isEmpty(); });
    check(failure.contains("截图传输"), "timeout during a transfer reports the original native API failure");
}

static void testDestroyDuringSnapshotTransfer() {
    resetCommands("snapshot-destroy-transfer");
    auto session = std::make_unique<StreamSession>(fakeClient(), testDevice());
    session->start();
    waitUntil([&] { return commandLog().contains("file recv"); });
    session.reset();
    // The worker still holds an HDC process. Let its completion and queued
    // deliveries run after the session itself has been destroyed.
    QElapsedTimer elapsed;
    elapsed.start();
    waitUntil([&] { return elapsed.elapsed() > 800; });
}

static void testAdditionalSnapshotRecovery(const char* mode, bool expectUitest = false) {
    resetCommands(mode);
    StreamSession session(fakeClient(), testDevice(), 60, 8000000, 0, nullptr, {4000, 1500});
    int frames = 0;
    QObject::connect(&session, &StreamSession::frameReady, &session, [&](const DecodedFrame& frame) {
        check(frame.source_width == 720 && frame.source_height == 1280, "compatibility source dimensions lost");
        ++frames;
    });
    session.start(); waitUntil([&] { return frames >= 2; }, 7000);
    const auto calls = commandLog();
    check(session.isFallbackSnapshot(), "additional screenshot recovery did not enter compatibility mode");
    if (expectUitest) check(calls.contains("uitest screenCap -p"), "alternate PNG screenshot command was not used");
    if (QByteArray(mode) == "snapshot-text-recovery") {
        check(calls.contains("base64") && calls.count("file recv") <= 1, "failed Windows file transfer is retried instead of selecting text delivery");
    }
    session.stop();
}

static void testSlowFirstSnapshot() {
    resetCommands("snapshot-destroy-transfer");
    StreamSession session(fakeClient(), testDevice(), 60, 8000000, 0, nullptr, {4000, 350});
    bool frame = false;
    QObject::connect(&session, &StreamSession::frameReady, &session, [&](const DecodedFrame&) { frame = true; });
    session.start(); waitUntil([&] { return frame; });
    check(session.isActive(), "first compatibility frame uses the short steady-state deadline");
    session.stop();
}

static void testSnapshotImageValidation() {
    QFile jpeg(QString::fromUtf8(qgetenv("HC_STREAM_TEST_JPEG")));
    QFile png(QString::fromUtf8(qgetenv("HC_STREAM_TEST_PNG")));
    check(jpeg.open(QIODevice::ReadOnly) && png.open(QIODevice::ReadOnly), "snapshot validation fixtures unavailable");
    const auto jpegBytes = jpeg.readAll(), pngBytes = png.readAll();
    check(!SnapshotCapture::decodeImage(jpegBytes).isNull() && !SnapshotCapture::decodeImage(pngBytes).isNull(),
          "compatibility image signature detection failed");
    check(SnapshotCapture::decodeImage(pngBytes.left(pngBytes.size() - 1)).isNull() &&
          SnapshotCapture::decodeImage(jpegBytes.left(jpegBytes.size() - 1)).isNull(), "truncated snapshot was accepted");
    resetCommands("snapshot-text-recovery");
    const auto bounded = fakeClient()->runWithOutputLimit({"shell", "base64"}, testDevice().serial, 2000, 1024);
    check(bounded.exit_code == -4 && bounded.out.empty(), "screenshot text transport has no output bound");
}

static void testSnapshotTextValidation() {
    for (const auto* mode : {"snapshot-text-malformed", "snapshot-text-truncated", "snapshot-text-missing-end", "snapshot-text-error-suffix"}) {
        resetCommands(mode);
        std::atomic<bool> cancelled{false};
        SnapshotCapture capture(fakeClient(), testDevice().serial, cancelled, [](const QString&) {});
        const auto result = capture.next();
        check(result.image.isNull() && !result.error.isEmpty(), "invalid shell screenshot was displayed");
        check(!result.detail.contains("__HC_IMAGE_BEGIN__"), "encoded screenshot leaked into diagnostic details");
    }
    resetCommands("snapshot-text-toybox");
    std::atomic<bool> cancelled{false};
    SnapshotCapture capture(fakeClient(), testDevice().serial, cancelled, [](const QString&) {});
    for (int i = 0; i < 2; ++i) {
        const auto result = capture.next();
        check(!result.image.isNull() && result.route.contains("toybox base64"), "toybox text transport did not recover");
    }
    check(commandLog().count("; base64 ") == 1, "unavailable base64 encoder is retried for each frame");
}

static void testPngWithoutJpegPlugin() {
    resetCommands("snapshot-uitest-only");
    const auto probe = HdcClient::runProcess(QCoreApplication::applicationFilePath().toStdString(), {"--png-only-probe"}, "", 6000);
    check(probe.success(), "PNG recovery failed without the JPEG plugin");
}

static void testSlowFileOnlyDevice() {
    resetCommands("snapshot-long-file-transfer");
    std::atomic<bool> cancelled{false};
    SnapshotCapture capture(fakeClient(), testDevice().serial, cancelled, [](const QString&) {});
    check(!capture.next().image.isNull(), "slow file-only device lost its existing transfer timeout budget");
}

static void testApi10NativeLaunch(const char* mode, const char* binary, bool legacy = true) {
    resetCommands(mode);
    QTcpServer server;
    check(server.listen(QHostAddress::LocalHost, 0), "API 10 test stream unavailable");
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
        auto* peer = server.nextPendingConnection(); peer->setParent(&server); peer->write(rawFrame());
    });
    StreamSession session(fakeClient(), testDevice(), 60, 8000000, 0, nullptr, {5000, 1500});
    bool frame = false;
    QObject::connect(&session, &StreamSession::frameReady, &session, [&](const DecodedFrame&) { frame = true; });
    session.start();
    const bool drm = QString::fromUtf8(binary).contains("_drm_");
    waitUntil([&] { return commandLog().contains(drm ? "nohup /data/local/tmp/harmonycast_capture_drm" :
        legacy ? "nohup /data/local/tmp/harmonycast_capture_api10" : "nohup"); });
    const auto calls = commandLog();
    check(calls.contains(binary) && (!legacy || calls.contains(" -w 720 -h 1280")), "API 10 did not select a compatible service with display geometry");
    if (drm) check(calls.contains(QString(" -r %1").arg(QString::fromUtf8(mode).endsWith("-table") ? 1 : 0).toUtf8()),
                   "DRM capture lost the logical display rotation");
    if (drm) check(calls.contains("grep -q 'capture ready:'"), "DRM capture connects before read-only preflight completes");
    auto* socket = session.findChild<QTcpSocket*>();
    socket->abort(); socket->connectToHost(QHostAddress::LocalHost, server.serverPort());
    waitUntil([&] { return frame; });
    check(!session.isFallbackSnapshot(), "API 10 native stream immediately downgraded to snapshots");
    session.stop();
}

static void testInvalidApi10DisplayTable() {
    resetCommands("api10-display-table-zero");
    StreamSession session(fakeClient(), testDevice());
    QStringList statuses;
    QObject::connect(&session, &StreamSession::statusChanged, &session, [&](const QString& text) { statuses << text; });
    session.start();
    waitUntil([&] { return session.isFallbackSnapshot(); });
    check(statuses.join('\n').contains("无法读取有效屏幕尺寸") && !commandLog().contains("nohup"),
          "invalid display table launched native capture with unusable dimensions");
    session.stop();
}

static int fakeHdc(int argc, char** argv) {
    QStringList args;
    for (int i = 1; i < argc; ++i) args << QString::fromUtf8(argv[i]);
    const QByteArray mode = qgetenv("HC_STREAM_TEST_MODE");
    if (!qgetenv("HC_STREAM_TEST_CALLS").isEmpty()) {
        QFile file(QString::fromUtf8(qgetenv("HC_STREAM_TEST_CALLS")));
        if (file.open(QIODevice::WriteOnly | QIODevice::Append)) file.write(args.join(' ').toUtf8() + '\n');
    }
    if (args.join(' ').contains("base64") && mode.startsWith("snapshot-text-")) {
        // HDC 3.2.0c strips the last quote when a shell command ends in a quote.
        if (mode == "snapshot-text-trailing-quote" && args.last().endsWith('\'')) {
            std::cerr << "/bin/sh: no closing quote\n"; return 1;
        }
        if (mode == "snapshot-text-toybox" && !args.join(' ').contains("toybox base64")) {
            std::cerr << "base64: not found\n"; return 127;
        }
        QFile file(QString::fromUtf8(qgetenv(mode == "snapshot-text-png" ? "HC_STREAM_TEST_PNG" : "HC_STREAM_TEST_JPEG")));
        if (!file.open(QIODevice::ReadOnly)) return 1;
        auto bytes = file.readAll();
        if (mode == "snapshot-text-truncated") bytes.chop(1);
        auto encoded = bytes.toBase64();
        if (mode == "snapshot-text-malformed") encoded.insert(encoded.size() / 2, '!');
        std::cout << "__HC_IMAGE_BEGIN__\r\n" << encoded.constData();
        if (mode != "snapshot-text-missing-end") std::cout << "\r\n__HC_IMAGE_END__\r\n";
        if (mode == "snapshot-text-error-suffix") std::cout << "[Fail] transfer failed\n";
    } else if (args.join(' ').contains("uitest screenCap")) {
        if (mode == "snapshot-uitest-only") std::cout << "Screen capture saved\n";
        else if (mode == "snapshot-permission" || mode == "snapshot-denied-zero") { std::cerr << "uitest: permission denied\n"; return 1; }
        else { std::cerr << "uitest: not found\n"; return 127; }
    } else if (args.contains("fport")) std::cout << "Forwardport result:OK\n";
    else if (args.contains("send")) {
        if (qgetenv("HC_STREAM_TEST_MODE") == "push-failed") std::cout << "[Fail]file transfer denied\n";
        else std::cout << "FileTransfer finish\n";
    } else if (args.contains("uname")) std::cout << (mode == "api10-riscv64" ? "riscv64\n" : mode == "api10-armv7" ? "armv7l\n" : "aarch64\n");
    else if (args.join(' ').contains("const.ohos.apiversion")) std::cout << (mode == "api-unknown-legacy" ? "unknown\n" : mode == "api11-arm64" ? "11\n" : mode.startsWith("api10-") ? "10\n" : "12\n");
    else if (args.join(' ').contains("DisplayManagerService")) {
        if (mode.startsWith("api10-display-table") || mode == "api10-drm-table") {
            if (args.last().contains("\"-d -a\";")) {
                std::cout << "DisplayId ScreenId RefreshRate VPR Rotation Orientation DisplayOrientation FreezeFlag [ x y w h ]\n"
                             "0 0 59 1.343751 2 1 1 [ 0 0 " << (mode.endsWith("-zero") ? "0" : "720") << " 1280 ]\n";
            } else std::cout << "The arguments are illegal and you can enter '-h' for help.\n";
        } else std::cout << "displayId: 0, width=720, height=1280, rotation=0\n";
    }
    else if (args.contains("recv") && mode.startsWith("snapshot-")) {
        const int index = args.indexOf("recv");
        if (index + 2 >= args.size()) return 1;
        if (mode == "snapshot-recv-denied" || mode.startsWith("snapshot-text-")) { std::cout << "[Fail] FileTransfer rejected\n"; return 0; }
        if (mode == "snapshot-slow-transfer") QThread::msleep(1800);
        if (mode == "snapshot-long-file-transfer") QThread::msleep(4000);
        if (mode == "snapshot-destroy-transfer") QThread::msleep(600);
        if (mode == "snapshot-stale" && commandLog().count("file recv") > 2) return 0;
        if (mode == "snapshot-invalid-image") {
            QFile file(args[index + 2]);
            if (file.open(QIODevice::WriteOnly)) file.write("incomplete JPEG");
        } else QFile::copy(QString::fromUtf8(qgetenv(mode == "snapshot-uitest-only" || mode == "snapshot-png-payload" ?
            "HC_STREAM_TEST_PNG" : "HC_STREAM_TEST_JPEG")), args[index + 2]);
    } else if (args.join(' ').contains("snapshot_display")) {
        if (mode == "snapshot-permission") { std::cout << "[Fail] snapshot permission denied\n"; return 0; }
        if (mode == "snapshot-denied-zero") { std::cerr << "snapshot_display: Operation not permitted\n"; return 0; }
        if (mode.startsWith("snapshot-missing") || mode == "snapshot-uitest-only") {
            std::cerr << "/bin/sh: snapshot_display: not found\n"; return mode.endsWith("zero") ? 0 : 127;
        }
        if (mode.startsWith("snapshot-no-resize") && args.join(' ').contains(" -w ")) {
            std::cerr << "snapshot_display: invalid option -- w\n"; return mode.endsWith("zero") ? 0 : 1;
        }
        if (mode.startsWith("snapshot-")) std::cout << "snapshot success\n";
        else { std::cerr << "snapshot unavailable\n"; return 1; }
    } else if (args.contains("shell") && args.last().contains("nohup")) {
        if (args.last().contains("harmonycast_capture_drm") && !mode.startsWith("api10-drm")) {
            std::cout << "__HC_CAPTURE_FAILED__\nDRM capture unavailable\n";
        } else if (mode.startsWith("snapshot-") || (mode == "api-unknown-legacy" && !args.last().contains("harmonycast_capture_api10"))) {
            std::cout << "__HC_CAPTURE_FAILED__\nError loading shared library libnative_display_manager.so: No such file or directory\n"
                         "Error relocating harmonycast_capture: OH_AVScreenCapture_SetDataCallback: symbol not found\n";
        } else std::cout << "__HC_CAPTURE_READY__\n";
    }
    return 0;
}

int main(int argc, char** argv) {
    const bool pngProbe = argc == 2 && std::strcmp(argv[1], "--png-only-probe") == 0;
    if (argc > 1 && !pngProbe) return fakeHdc(argc, argv);
    if (!qEnvironmentVariableIsSet("HC_STREAM_TEST_NATIVE")) qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    if (pngProbe) {
        QCoreApplication::setLibraryPaths({});
        if (QImageReader::supportedImageFormats().contains("jpeg")) return 2;
        std::atomic<bool> cancelled{false};
        SnapshotCapture capture(fakeClient(), testDevice().serial, cancelled, [](const QString&) {});
        const auto result = capture.next();
        return !result.image.isNull() && result.route.contains("uitest screenCap") ? 0 : 3;
    }
    QTemporaryDir temporary;
    qputenv("HC_STREAM_TEST_DIR", temporary.path().toUtf8());
    qputenv("HC_STREAM_TEST_CALLS", temporary.filePath("commands.log").toUtf8());
    qputenv("HC_STREAM_TEST_JPEG", temporary.filePath("snapshot.jpeg").toUtf8());
    qputenv("HC_STREAM_TEST_PNG", temporary.filePath("snapshot.png").toUtf8());
    QImage fixture(720, 1280, QImage::Format_RGB32);
    fixture.fill(Qt::gray);
    check(fixture.save(QString::fromUtf8(qgetenv("HC_STREAM_TEST_JPEG")), "JPEG"), "snapshot fixture unavailable");
    check(fixture.save(QString::fromUtf8(qgetenv("HC_STREAM_TEST_PNG")), "PNG"), "PNG snapshot fixture unavailable");
    Logger::init(temporary.filePath("logs"));
    try {
        testApi10NativeLaunch("api10-display-table", "harmonycast_capture_api10_arm64");
        testInvalidApi10DisplayTable();
        testAdditionalSnapshotRecovery("snapshot-text-trailing-quote");
        testSoftwareMode();
        testLocalProxyBypass();
        testSilentConnection();
        testStalledFramesAndStop();
        testLaunchFailure();
        testCompatibilitySummaryAndRecovery();
        testSnapshotFailures("snapshot-permission", "截图权限");
        testSnapshotFailures("snapshot-missing", "截图命令不可用");
        testSnapshotFailures("snapshot-missing-zero", "截图命令不可用");
        testSnapshotFailures("snapshot-denied-zero", "截图权限");
        testSnapshotFailures("snapshot-recv-denied", "截图传输失败");
        testSnapshotFailures("snapshot-invalid-image", "截图图片");
        testSnapshotFailures("snapshot-stale", "截图传输失败", 2);
        testLegacySnapshotResize();
        testLegacySnapshotResize("snapshot-no-resize-zero");
        testStopOnRecoveryStatus();
        testUnavailableHdc();
        testSnapshotTransferTimeout();
        testDestroyDuringSnapshotTransfer();
        testAdditionalSnapshotRecovery("snapshot-png-payload");
        testAdditionalSnapshotRecovery("snapshot-text-recovery");
        testAdditionalSnapshotRecovery("snapshot-text-png");
        testAdditionalSnapshotRecovery("snapshot-uitest-only", true);
        testSlowFirstSnapshot();
        testSnapshotImageValidation();
        testSnapshotTextValidation();
        testPngWithoutJpegPlugin();
        testSlowFileOnlyDevice();
        testApi10NativeLaunch("api10-arm64", "harmonycast_capture_api10_arm64");
        testApi10NativeLaunch("api10-armv7", "harmonycast_capture_api10_armv7");
        testApi10NativeLaunch("api10-drm", "harmonycast_capture_drm_arm64");
        testApi10NativeLaunch("api10-drm-table", "harmonycast_capture_drm_arm64");
        testApi10NativeLaunch("api11-arm64", "harmonycast_capture_api10_arm64");
        testApi10NativeLaunch("api-unknown-legacy", "harmonycast_capture_api10_arm64");
        testApi10NativeLaunch("api10-riscv64", "harmonycast_capture_riscv64", false);
        std::cout << "Stream recovery tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
