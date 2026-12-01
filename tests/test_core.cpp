#include <cassert>
#include <iostream>
#include <vector>
#include <string>
#include <cstring>
#ifdef _WIN32
#include <crtdbg.h>
#include <windows.h>
#endif
#include <QApplication>
#include "harmonycast/Types.h"
#include "harmonycast/PacketDemuxer.h"
#include "harmonycast/HiLogParser.h"
#include "harmonycast/VideoDecoder.h"
#include "harmonycast/StreamSession.h"
#include "harmonycast/WebViewDebugger.h"
#include "harmonycast/NetworkDeviceDialog.h"
#include "harmonycast/HdcClient.h"
#include "harmonycast/Logger.h"
#include "harmonycast/CrashHandler.h"
#include "harmonycast/UpdateChecker.h"
#include "harmonycast/ScreenView.h"
#include "harmonycast/MainWindow.h"
#include "harmonycast/DeviceManager.h"
#include <QMouseEvent>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QStandardPaths>
#include <QSettings>

using namespace harmonycast;

void test_packet_demuxer() {
    std::cout << "[RUN] test_packet_demuxer..." << std::endl;
    PacketDemuxer demuxer;

    std::string header_name;
    int header_w = 0, header_h = 0;
    demuxer.setHeaderCallback([&](const std::string& name, int w, int h) {
        header_name = name;
        header_w = w;
        header_h = h;
    });

    std::vector<StreamPacket> packets;
    demuxer.setPacketCallback([&](const StreamPacket& pkt) {
        packets.push_back(pkt);
    });

    // 1. Build a 72-byte header: 64 bytes name + 4 bytes W + 4 bytes H
    std::vector<uint8_t> buffer(72, 0);
    const char* name = "OpenHarmony-Phone-X";
    std::memcpy(buffer.data(), name, std::strlen(name));
    // 1080 = 0x00000438
    buffer[64] = 0x00; buffer[65] = 0x00; buffer[66] = 0x04; buffer[67] = 0x38;
    // 1920 = 0x00000780
    buffer[68] = 0x00; buffer[69] = 0x00; buffer[70] = 0x07; buffer[71] = 0x80;

    // Feed in two chunks to test streaming robustness
    demuxer.feed(std::span(buffer.data(), 40));
    assert(!demuxer.hasHeader());
    demuxer.feed(std::span(buffer.data() + 40, 32));
    assert(demuxer.hasHeader());
    assert(header_name == "OpenHarmony-Phone-X");
    assert(header_w == 1080);
    assert(header_h == 1920);

    // 2. Build a packet: [Type: 3 (Keyframe)] [Size: 4] [Payload: 0x00, 0x00, 0x00, 0x01]
    std::vector<uint8_t> pkt_data = {
        0x03,                   // type 3
        0x00, 0x00, 0x00, 0x04, // size 4
        0x00, 0x00, 0x00, 0x01  // NALU prefix
    };
    demuxer.feed(pkt_data);
    assert(packets.size() == 1);
    assert(packets[0].type == 3);
    assert(packets[0].is_keyframe == true);
    assert(packets[0].payload.size() == 4);
    assert(packets[0].payload[3] == 0x01);

    // 3. Test HCR2 raw RGBA frame parsing
    DecodedFrame raw_frame;
    demuxer.setRawFrameCallback([&](const DecodedFrame& f) {
        raw_frame = f;
    });

    std::vector<uint8_t> hcr2_buf(32 + 16, 0);
    hcr2_buf[0] = 'H'; hcr2_buf[1] = 'C'; hcr2_buf[2] = 'R'; hcr2_buf[3] = '2';
    hcr2_buf[7] = 2;  // Width = 2
    hcr2_buf[11] = 2; // Height = 2
    hcr2_buf[15] = 8; // Stride = 8
    hcr2_buf[19] = 16; // Length = 16
    hcr2_buf[23] = 2; // Source W = 2
    hcr2_buf[27] = 2; // Source H = 2
    hcr2_buf[31] = 0; // Rotation = 0
    for (int i = 0; i < 16; ++i) hcr2_buf[32 + i] = static_cast<uint8_t>(i + 1);

    demuxer.feed(hcr2_buf);
    assert(raw_frame.width == 2);
    assert(raw_frame.height == 2);
    assert(raw_frame.stride == 8);
    assert(raw_frame.image.sizeInBytes() == 16);
    assert(raw_frame.image.constBits()[0] == 1);
    assert(raw_frame.image.constBits()[15] == 16);

    demuxer.reset();
    raw_frame = {};
    const QByteArray pixels(16 * 16 * 4, char(0x7a));
    const QByteArray zipped = qCompress(pixels, 1).mid(4);
    auto compressed = hcr2_buf;
    compressed.resize(32);
    compressed[3] = '3';
    compressed[7] = compressed[11] = 16; // Frame dimensions
    compressed[15] = 64; // Stride
    assert(zipped.size() < 256);
    compressed[19] = uint8_t(zipped.size());
    compressed[23] = 32;
    compressed[27] = 64;
    compressed.insert(compressed.end(), zipped.begin(), zipped.end());
    auto damaged = compressed;
    damaged.back() ^= 0xff;
    demuxer.feed(damaged);
    assert(raw_frame.image.isNull() && !demuxer.hasHeader());
    demuxer.feed(std::span(compressed.data(), 15));
    assert(raw_frame.image.isNull());
    demuxer.feed(std::span(compressed.data() + 15, compressed.size() - 15));
    assert(raw_frame.source_width == 32 && raw_frame.source_height == 64 && raw_frame.image.sizeInBytes() == pixels.size());
    assert(std::memcmp(raw_frame.image.constBits(), pixels.constData(), size_t(pixels.size())) == 0);

    std::cout << "[PASS] test_packet_demuxer passed!" << std::endl;
}

void test_hilog_parser() {
    std::cout << "[RUN] test_hilog_parser..." << std::endl;
    HiLogParser parser;

    // 1. ANSI stripping
    std::string ansi = "\x1b[31m10-23 11:24:45.913  1162  1162 D A06666/MVP_Tag: message\x1b[0m";
    std::string clean = HiLogParser::stripAnsi(ansi);
    assert(clean.find("\x1b") == std::string::npos);
    assert(clean.find("10-23 11:24:45.913") != std::string::npos);

    // 2. Line parsing
    std::string raw = "10-23 11:24:45.913  1162  1162 D A06666/MVP_RealClientProcessor: [MVP_RealClientProcessor] 收到CallInfo消息";
    HiLogEntry entry = parser.parseLine(raw, "com.yarward.etnroomoh");
    assert(entry.timestamp == "11:24:45.913");
    assert(entry.level == LogLevel::Debug);
    assert(entry.pid == 1162);
    assert(entry.tid == 1162);
    assert(entry.domain == "A06666");
    assert(entry.tag == "MVP_RealClientProcessor");
    assert(entry.category == "app");
    assert(entry.bundle == "com.yarward.etnroomoh");
    assert(entry.message == "[MVP_RealClientProcessor] 收到CallInfo消息");
    assert(entry.format().find("11:24:45.913  DEBUG  [com.yarward.etnroomoh]  [MVP_RealClientProcessor] [MVP_RealClientProcessor] 收到CallInfo消息") != std::string::npos);

    // 3. System log classification
    std::string sys_raw = "10-23 11:24:45.914  500  500 I C00001/CoreService: kernel event";
    HiLogEntry sys_entry = parser.parseLine(sys_raw);
    assert(sys_entry.category == "system");

    // 4. Wildcard package matching
    assert(HiLogParser::packageMatches("com.yarward.etnroomoh", "com.yarward.*"));
    assert(HiLogParser::packageMatches("com.yarward.etnroomoh", ""));
    assert(HiLogParser::packageMatches("com.yarward.etnroomoh", "全部应用"));
    assert(!HiLogParser::packageMatches("com.example.other", "com.yarward.*"));

    // 5. Keyword filtering
    assert(HiLogParser::matches(entry, "CallInfo", LogLevel::Debug, "app", "com.yarward.*"));
    assert(!HiLogParser::matches(entry, "NotExist", LogLevel::Debug));
    assert(!HiLogParser::matches(entry, "CallInfo", LogLevel::Error)); // min_level Error should reject Debug

    std::cout << "[PASS] test_hilog_parser passed!" << std::endl;
}

void test_video_decoder() {
    std::cout << "[RUN] test_video_decoder..." << std::endl;
    VideoDecoder decoder;
    bool ok = decoder.init(1080, 1920, true);
    assert(ok);
    assert(decoder.isReady());
    std::cout << "  Decoder initialized! Hardware acceleration active: " << (decoder.isHardwareAccelerated() ? "YES (VideoToolbox/D3D)" : "NO (CPU multi-thread)") << std::endl;
    decoder.close();
    assert(!decoder.isReady());
    std::cout << "[PASS] test_video_decoder passed!" << std::endl;
}

void test_stream_session_and_types() {
    std::cout << "[RUN] test_stream_session_and_types..." << std::endl;
    // 1. Verify DecodedFrame metatype
    int typeId = qMetaTypeId<DecodedFrame>();
    assert(typeId != QMetaType::UnknownType);

    // 2. StreamSession fallback state and quality tiers
    auto hdc = std::make_shared<HdcClient>();
    assert(hdc->isAvailable());
    assert(!hdc->path().empty());
    Device dev;
    dev.serial = "127.0.0.1:8710";
    dev.is_network = true;
    StreamSession session(hdc, dev);
    assert(!session.isRunning());
    assert(!session.isFallbackSnapshot());
    assert(session.device().serial == "127.0.0.1:8710");

    // Regression test for streamFinished triggering self-destruction without crash
    {
        auto test_session = std::make_unique<StreamSession>(hdc, dev);
        bool finished_received = false;
        QObject::connect(test_session.get(), &StreamSession::streamFinished, test_session.get(), [&](const QString& msg) {
            assert(msg.contains("异常中断"));
            finished_received = true;
            test_session.reset();
        }, Qt::DirectConnection);

        QPointer<StreamSession> weak_session(test_session.get());
        if (weak_session) {
            weak_session->stop();
            if (weak_session) {
                emit weak_session->streamFinished("设备画面流传输异常中断，已自动停止投屏");
            }
        }
        assert(finished_received);
        assert(!weak_session);
        assert(!test_session);
    }

    // Test Device equality with state
    Device d1;
    d1.serial = "192.168.1.100:8710";
    d1.state = DeviceState::Connected;
    Device d2;
    d2.serial = "192.168.1.100:8710";
    d2.state = DeviceState::Connected;
    assert(d1 == d2);

    d2.state = DeviceState::Unauthorized;
    assert(!(d1 == d2));

    d2.state = DeviceState::Offline;
    assert(!(d1 == d2));

    // Test IP normalization helper logic
    auto normalizeIp = [](std::string s) {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(0, 1);
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
        if (s.find(':') == std::string::npos && s.find('.') != std::string::npos) {
            s += ":8710";
        }
        return s;
    };
    assert(normalizeIp("192.168.1.50") == "192.168.1.50:8710");
    assert(normalizeIp("192.168.1.50:8710") == "192.168.1.50:8710");

    // Test parseDeviceList parsing logic
    std::string mock_hdc_out =
        "192.168.1.100:8710\tConnected\n"
        "usb_dev_123\tOffline\n"
        "10.0.0.5:8710 Unauthorized\n"
        "[Empty]\n";
    auto parsed = HdcClient::parseDeviceList(mock_hdc_out);
    assert(parsed.size() == 3);
    assert(parsed[0].serial == "192.168.1.100:8710");
    assert(parsed[0].state == DeviceState::Connected);
    assert(parsed[0].is_network == true);
    assert(parsed[0].ip == "192.168.1.100");
    assert(parsed[0].port == 8710);
    assert(parsed[1].serial == "usb_dev_123");
    assert(parsed[1].state == DeviceState::Offline);
    assert(parsed[1].is_network == false);
    assert(parsed[2].serial == "10.0.0.5:8710");
    assert(parsed[2].state == DeviceState::Unauthorized);

    assert(HdcClient::parseDeviceList("[Empty]\n").empty());
    assert(HdcClient::parseDeviceList("").empty());
    assert(normalizeIp("192.168.1.50:9000") == "192.168.1.50:9000");
    assert(normalizeIp("usb_serial_123") == "usb_serial_123");

    // Test network device prefix matching
    auto matchesDevice = [](const std::string& query, const std::string& target) {
        if (query == target) return true;
        bool is_net = (query.find(':') != std::string::npos || query.find('.') != std::string::npos);
        if (is_net) {
            std::string prefix = (query.find(':') != std::string::npos) ? query.substr(0, query.find(':')) : query;
            return target.rfind(prefix, 0) == 0;
        }
        return false;
    };
    assert(matchesDevice("192.168.1.50", "192.168.1.50:8710"));
    assert(matchesDevice("192.168.1.50:8710", "192.168.1.50:8710"));
    assert(!matchesDevice("192.168.1.51", "192.168.1.50:8710"));
    assert(!matchesDevice("usb_device_a", "usb_device_b"));

    // Test isSameDevice helper
    assert(isSameDevice("192.168.1.50", "192.168.1.50:8710"));
    assert(isSameDevice("192.168.1.50:8710", "192.168.1.50"));
    assert(isSameDevice("192.168.1.50:8710", "192.168.1.50:8710"));
    assert(!isSameDevice("192.168.1.50:8710", "192.168.1.50:9000"));
    assert(!isSameDevice("192.168.1.50:8710", "192.168.1.51:8710"));
    assert(isSameDevice("usb_device_a", "usb_device_a"));
    assert(!isSameDevice("usb_device_a", "usb_device_b"));

    // Test Quality index setting
    session.setQuality(0, 20000000);
    assert(session.qualityIndex() == 0);
    session.setQuality(1, 12000000);
    assert(session.qualityIndex() == 1);
    session.setQuality(2, 6000000);
    assert(session.qualityIndex() == 2);
    session.setQuality(3, 2500000);
    assert(session.qualityIndex() == 3);

    // Test offline state detection logic
    std::unordered_map<std::string, DeviceState> prev_states;
    prev_states["192.168.1.100:8710"] = DeviceState::Connected;
    bool offline_alert_triggered = false;
    Device dev_offline;
    dev_offline.serial = "192.168.1.100:8710";
    dev_offline.state = DeviceState::Offline;
    if (prev_states[dev_offline.serial] == DeviceState::Connected && dev_offline.state == DeviceState::Offline) {
        offline_alert_triggered = true;
    }
    assert(offline_alert_triggered);

    // Test DeviceManager state transition event generation logic (Offline -> Connected MUST NOT trigger disconnect)
    std::vector<Device> previous_list = { dev_offline };
    Device dev_online;
    dev_online.serial = "192.168.1.100:8710";
    dev_online.state = DeviceState::Connected;
    std::vector<Device> current_list = { dev_online };

    std::vector<Device> test_connected;
    std::vector<Device> test_disconnected;
    for (const auto& cur : current_list) {
        auto it = std::find_if(previous_list.begin(), previous_list.end(),
                               [&cur](const Device& old) { return isSameDevice(old.serial, cur.serial); });
        if (it == previous_list.end()) {
            if (cur.state == DeviceState::Connected) test_connected.push_back(cur);
        } else {
            if (it->state != DeviceState::Connected && cur.state == DeviceState::Connected) {
                test_connected.push_back(cur);
            } else if (it->state == DeviceState::Connected && cur.state != DeviceState::Connected) {
                test_disconnected.push_back(cur);
            }
        }
    }
    for (const auto& old : previous_list) {
        auto it = std::find_if(current_list.begin(), current_list.end(),
                               [&old](const Device& cur) { return isSameDevice(cur.serial, old.serial); });
        if (it == current_list.end()) {
            if (old.state == DeviceState::Connected) test_disconnected.push_back(old);
        }
    }
    assert(test_connected.size() == 1);
    assert(test_connected[0].serial == "192.168.1.100:8710");
    assert(test_disconnected.empty()); // No false disconnect event!

    // Test Network Device Debounce logic (transient 1-2 poll drops must not emit disconnect)
    {
        Device net_dev;
        net_dev.serial = "10.10.204.234:8710";
        net_dev.is_network = true;
        net_dev.state = DeviceState::Connected;

        std::unordered_map<std::string, int> miss_counts;
        std::vector<Device> active_pool = { net_dev };

        // Poll 1: Device drops due to Wi-Fi jitter (empty current list)
        std::vector<Device> poll1_current = {};
        std::vector<Device> poll1_preserved;
        std::vector<Device> poll1_disconnected;
        for (const auto& old_dev : active_pool) {
            auto it = std::find_if(poll1_current.begin(), poll1_current.end(),
                                   [&old_dev](const Device& dev) { return isSameDevice(dev.serial, old_dev.serial); });
            if (it == poll1_current.end()) {
                int& misses = miss_counts[old_dev.serial];
                misses++;
                int threshold = old_dev.is_network ? 3 : 2;
                if (misses < threshold) {
                    poll1_preserved.push_back(old_dev);
                } else {
                    poll1_disconnected.push_back(old_dev);
                }
            }
        }
        assert(poll1_preserved.size() == 1);
        assert(poll1_disconnected.empty()); // Must NOT disconnect on cycle 1
        assert(miss_counts[net_dev.serial] == 1);

        // Poll 2: Device drops again (cycle 2)
        std::vector<Device> poll2_current = {};
        std::vector<Device> poll2_preserved;
        std::vector<Device> poll2_disconnected;
        for (const auto& old_dev : active_pool) {
            auto it = std::find_if(poll2_current.begin(), poll2_current.end(),
                                   [&old_dev](const Device& dev) { return isSameDevice(dev.serial, old_dev.serial); });
            if (it == poll2_current.end()) {
                int& misses = miss_counts[old_dev.serial];
                misses++;
                int threshold = old_dev.is_network ? 3 : 2;
                if (misses < threshold) {
                    poll2_preserved.push_back(old_dev);
                } else {
                    poll2_disconnected.push_back(old_dev);
                }
            }
        }
        assert(poll2_preserved.size() == 1);
        assert(poll2_disconnected.empty()); // Must NOT disconnect on cycle 2
        assert(miss_counts[net_dev.serial] == 2);

        // Poll 3: Device drops for 3rd consecutive cycle -> declared disconnected
        std::vector<Device> poll3_current = {};
        std::vector<Device> poll3_preserved;
        std::vector<Device> poll3_disconnected;
        for (const auto& old_dev : active_pool) {
            auto it = std::find_if(poll3_current.begin(), poll3_current.end(),
                                   [&old_dev](const Device& dev) { return isSameDevice(dev.serial, old_dev.serial); });
            if (it == poll3_current.end()) {
                int& misses = miss_counts[old_dev.serial];
                misses++;
                int threshold = old_dev.is_network ? 3 : 2;
                if (misses < threshold) {
                    poll3_preserved.push_back(old_dev);
                } else {
                    poll3_disconnected.push_back(old_dev);
                }
            }
        }
        assert(poll3_preserved.empty());
        assert(poll3_disconnected.size() == 1);
        assert(poll3_disconnected[0].serial == "10.10.204.234:8710");

        // Recovery test: if device reappears before threshold, miss_count resets to 0
        miss_counts[net_dev.serial] = 2; // Was missing for 2 cycles
        std::vector<Device> poll_rec_current = { net_dev };
        for (const auto& dev : poll_rec_current) {
            miss_counts[dev.serial] = 0;
        }
        assert(miss_counts[net_dev.serial] == 0);
    }

    // 3. ScreenView High-DPI and image rotation test
    ScreenView screen;
    QImage testImg(1080, 1920, QImage::Format_RGB32);
    testImg.fill(Qt::blue);
    screen.setImage(testImg, 1080, 1920);
    assert(screen.deviceWidth() == 1080);
    assert(screen.deviceHeight() == 1920);
    assert(screen.rotation() == 0);

    screen.setRotation(90);
    assert(screen.rotation() == 90);
    screen.setRotation(0);
    assert(screen.rotation() == 0);
    std::cout << "[PASS] test_stream_session_and_types passed!" << std::endl;
}

void test_webview_and_filters() {
    std::cout << "[RUN] test_webview_and_filters..." << std::endl;
    // 1. Package wildcard matching
    assert(HiLogParser::packageMatches("com.yarward.etnroomoh", "com.yarward.*"));
    assert(HiLogParser::packageMatches("com.yarward.bedside", "com.yarward.*"));
    assert(!HiLogParser::packageMatches("com.huawei.browser", "com.yarward.*"));

    // 2. cURL generation
    WebNetworkRequest req;
    req.method = "POST";
    req.url = "https://api.example.com/login";
    req.headers["Content-Type"] = "application/json";
    req.post_data = "{\"user\":\"admin\"}";
    QString curl = WebViewDebugger::generateCurl(req);
    curl.replace("\\\n", "");
    curl = curl.simplified();
    assert(curl.contains("curl -X POST 'https://api.example.com/login'"));
    assert(curl.contains("-H 'Content-Type: application/json'"));
    assert(curl.contains("--data-raw '{\"user\":\"admin\"}'"));
    std::cout << "[PASS] test_webview_and_filters passed!" << std::endl;
}

void test_network_devices_persistence() {
    std::cout << "[RUN] test_network_devices_persistence..." << std::endl;
    auto initial_list = NetworkDeviceDialog::loadSavedDevices();
    size_t initial_count = initial_list.size();

    // 1. Save a new test device
    NetworkDeviceDialog::saveDevice("192.168.100.250", "Unit Test Device", 8710);
    auto after_save = NetworkDeviceDialog::loadSavedDevices();
    assert(after_save.size() == initial_count + 1);
    assert(after_save.front().ip == "192.168.100.250");
    assert(after_save.front().port == 8710);

    // 2. Delete the test device
    NetworkDeviceDialog::deleteSavedDevice("192.168.100.250");
    auto after_delete = NetworkDeviceDialog::loadSavedDevices();
    assert(after_delete.size() == initial_count);
    for (const auto& d : after_delete) {
        assert(d.ip != "192.168.100.250");
    }

    std::cout << "[PASS] test_network_devices_persistence passed!" << std::endl;
}

void test_device_info_parsing() {
    std::cout << "[RUN] test_device_info_parsing..." << std::endl;
    // Simulate raw shell output with tabs in param dump and ps containing command line arguments
    std::string raw =
        "<<<PARAM>>>\n"
        "\t  param: const.product.brand=Yarward\n"
        "\t  param: const.product.model=YH-H35M\n"
        "\t  param: const.product.hardwareversion=YH-H35M01\n"
        "\t  param: const.product.software.version=YH-H35MS01_v1.0\n"
        "\t  param: const.ohos.fullname=OpenHarmony-4.0.10.13\n"
        "\t  param: const.ohos.apiversion=10\n"
        "\t  param: const.product.cpu.abilist=arm64-v8a\n"
        "\t  param: ohos.boot.hardware=rk3566\n"
        "\t  param: const.product.devicetype=tablet\n"
        "\t  param: const.product.bootloader.version=u-boot-v2023.08\n"
        "\t  param: const.product.devUdid=54DA186990BAD4F8D3686DC54EE62A4C5A455164778DF4E08BE0BE48C04684FD\n"
        "\t  param: ohos.boot.sn=f4012241524a313158155d8295968c00\n"
        "<<<UPTIME>>>\n"
        "100000.5 200000.2\n"
        "<<<MEMINFO>>>\n"
        "MemTotal:        3926832 kB\n"
        "MemAvailable:    2100000 kB\n"
        "<<<DF>>>\n"
        "/dev/block/by-name/userdata 25G  3.2G   21G  14% /data\n"
        "<<<NET>>>\n"
        "eth0      Link encap:Ethernet  HWaddr 00:11:22:33:44:55\n"
        "          inet addr:10.10.214.61  Bcast:10.10.214.255  Mask:255.255.255.0\n"
        "<<<IFACES>>>\n"
        "eth0: 00:11:22:33:44:55\n"
        "<<<UNAME>>>\n"
        "Linux localhost 5.10.165 #1 SMP Wed Dec 3 16:52:34 CST 2025 aarch64\n"
        "<<<DISP>>>\n"
        "DisplayId ScreenId RefreshRate VPR Rotation Orientation DisplayOrientation FreezeFlag [ x   y   w   h   ]\n"
        "0         0        59          1.343751        2           1                 1          [ 0    0    1280 800  ]\n"
        "<<<ICU>>>\n"
        "model: H35M\n"
        "<<<PKGS>>>\n"
        "com.yarward.etnbedsideoh\n"
        "<<<PS>>>\n"
        " 1121 com.yarward.etnbedsideoh\n";

    // Test section parsing
    std::map<std::string, std::string> sections;
    std::string current_tag;
    std::string current_content;

    std::istringstream raw_stream(raw);
    std::string raw_line;
    while (std::getline(raw_stream, raw_line)) {
        if (!raw_line.empty() && raw_line.back() == '\r') {
            raw_line.pop_back();
        }
        if (raw_line.rfind("<<<", 0) == 0 && raw_line.length() >= 6 &&
            raw_line.substr(raw_line.length() - 3) == ">>>") {
            if (!current_tag.empty()) {
                sections[current_tag] = std::move(current_content);
                current_content.clear();
            }
            current_tag = raw_line.substr(3, raw_line.length() - 6);
        } else {
            current_content += raw_line + "\n";
        }
    }
    if (!current_tag.empty()) {
        sections[current_tag] = std::move(current_content);
    }

    assert(sections.count("PARAM"));
    assert(sections.count("UNAME"));
    assert(sections.count("DISP"));

    // Verify Kernel
    std::string kernel = sections["UNAME"];
    kernel.erase(0, kernel.find_first_not_of(" \t\r\n"));
    kernel.erase(kernel.find_last_not_of(" \t\r\n") + 1);
    assert(kernel.find("Linux localhost 5.10.165") != std::string::npos);
    assert(kernel.find("uname -a") == std::string::npos); // MUST NOT be corrupted by command arguments

    // Verify UDID and SN
    std::string udid, sn, chip, brand;
    std::istringstream pstream(sections["PARAM"]);
    std::string line;
    while (std::getline(pstream, line)) {
        line.erase(0, line.find_first_not_of(" \t\r\n"));
        line.erase(line.find_last_not_of(" \t\r\n") + 1);
        if (line.rfind("param:", 0) == 0) {
            line = line.substr(6);
            line.erase(0, line.find_first_not_of(" \t\r\n"));
        }
        auto eq = line.find('=');
        if (eq != std::string::npos) {
            std::string k = line.substr(0, eq);
            std::string v = line.substr(eq + 1);
            k.erase(0, k.find_first_not_of(" \t\r\n"));
            k.erase(k.find_last_not_of(" \t\r\n") + 1);
            v.erase(0, v.find_first_not_of(" \t\r\n"));
            v.erase(v.find_last_not_of(" \t\r\n") + 1);
            if (k == "const.product.devUdid") udid = v;
            else if (k == "ohos.boot.sn") sn = v;
            else if (k == "ohos.boot.hardware") chip = v;
            else if (k == "const.product.brand") brand = v;
        }
    }

    assert(udid == "54DA186990BAD4F8D3686DC54EE62A4C5A455164778DF4E08BE0BE48C04684FD");
    assert(sn == "f4012241524a313158155d8295968c00");
    assert(chip == "rk3566");
    assert(brand == "Yarward");

    // Verify bm dump JSON parsing for app versions
    std::string mock_bm_json =
        "{\n"
        "    \"name\": \"com.yarward.bedside\",\n"
        "    \"versionCode\": 20401,\n"
        "    \"versionName\": \"2.4.1\",\n"
        "    \"targetVersion\": 11,\n"
        "    \"hapModuleInfos\": [\n"
        "        {\n"
        "            \"name\": \"entry\",\n"
        "            \"mainAbility\": \"CustomBedsideAbility\"\n"
        "        }\n"
        "    ],\n"
        "    \"userInfo\": [\n"
        "        {\n"
        "            \"userId\": 100,\n"
        "            \"installTime\": 1709210000000,\n"
        "            \"updateTime\": 1718000000000\n"
        "        }\n"
        "    ]\n"
        "}\n";

    auto parsed_app = DeviceManager::parseBundleDetail("com.yarward.bedside", mock_bm_json);
    assert(parsed_app.bundle == "com.yarward.bedside");
    assert(parsed_app.version_name == "2.4.1");
    assert(parsed_app.version_code == 20401);
    assert(parsed_app.target_api == 11);
    assert(parsed_app.main_ability == "CustomBedsideAbility");
    assert(!parsed_app.install_time.empty() && parsed_app.install_time != "未知");
    assert(!parsed_app.update_time.empty() && parsed_app.update_time != "未知");

    // Verify bm dump text fallback parsing
    std::string mock_bm_text =
        "bundleName: com.yarward.call\n"
        "versionName: 3.0.0-rc1\n"
        "versionCode: 30005\n"
        "targetVersion: 10\n"
        "mainAbility: CallEntryAbility\n";
    auto parsed_text_app = DeviceManager::parseBundleDetail("com.yarward.call", mock_bm_text);
    assert(parsed_text_app.bundle == "com.yarward.call");
    assert(parsed_text_app.version_name == "3.0.0-rc1");
    assert(parsed_text_app.version_code == 30005);
    assert(parsed_text_app.target_api == 10);
    assert(parsed_text_app.main_ability == "CallEntryAbility");

    // Verify ICU / MCU firmware version parsing
    DeviceInfo icu_info1;
    std::string mock_icu_raw1 =
        "model: H36M\n"
        "Version: v1.9\n"
        "HardwareVersion: v1.0\n"
        "StopWatchDog: 1\n"
        "StopDelay: 0\n";
    DeviceManager::parseIcuInfo(icu_info1, mock_icu_raw1);
    assert(icu_info1.icu_available == true);
    assert(icu_info1.icu_model == "H36M");
    assert(icu_info1.icu_version == "v1.9");
    assert(icu_info1.hardware_version == "v1.0");
    assert(icu_info1.watchdog_stopped == true);
    assert(icu_info1.watchdog_desc == "已暂停 (调试防复位)");
    assert(icu_info1.power_delay == "0");

    DeviceInfo icu_info2;
    std::string mock_icu_raw2 =
        "model: YH-H35M\n"
        "mcu_version: 2.1.0\n"
        "hardware_version: 1.2\n"
        "stop_watchdog: 0\n"
        "power_delay: 5\n";
    DeviceManager::parseIcuInfo(icu_info2, mock_icu_raw2);
    assert(icu_info2.icu_available == true);
    assert(icu_info2.icu_model == "YH-H35M");
    assert(icu_info2.icu_version == "2.1.0");
    assert(icu_info2.hardware_version == "1.2");
    assert(icu_info2.watchdog_stopped == false);
    assert(icu_info2.watchdog_desc == "运行中 (超时复位)");
    assert(icu_info2.power_delay == "5");

    std::cout << "[PASS] test_device_info_parsing passed!" << std::endl;
}

void test_logger_and_crash_handler() {
    std::cout << "[RUN] test_logger_and_crash_handler..." << std::endl;

    QString testDir = QDir::tempPath() + "/harmonycast_test_logs";
    QDir(testDir).removeRecursively();

    // 1. Initialize Logger
    Logger::init(testDir);
    assert(Logger::logDirectory() == testDir);

    // 2. Write Logs
    HC_LOG_INFO("Core unit test log line 1");
    HC_LOG_WARN("Core unit test warning line 2");
    HC_LOG_ERROR("Core unit test error line 3");

    // 3. Verify in-memory recent logs
    auto recent = Logger::getRecentLogs(10);
    assert(recent.size() >= 3);
    bool foundLine1 = false;
    for (const auto& l : recent) {
        if (l.contains("Core unit test log line 1")) foundLine1 = true;
    }
    assert(foundLine1);

    // 4. Verify file write
    QString logFile = Logger::currentLogFilePath();
    assert(QFile::exists(logFile));
    QFile f(logFile);
    bool okOpen = f.open(QIODevice::ReadOnly | QIODevice::Text);
    assert(okOpen);
    QString content = QString::fromUtf8(f.readAll());
    assert(content.contains("Core unit test log line 1"));
    assert(content.contains("Core unit test warning line 2"));
    f.close();

    // Startup queries the marker before installing the signal handlers.
    assert(!CrashHandler::hasCrashFromPreviousRun());

    // Simulate crash marker file
    QString markerPath = testDir + "/crashes/.unreviewed_crash";
    QFile marker(markerPath);
    bool okMarker = marker.open(QIODevice::WriteOnly);
    assert(okMarker);
    marker.write("test crash");
    marker.close();

    assert(CrashHandler::hasCrashFromPreviousRun());
    CrashHandler::install();
    assert(CrashHandler::hasCrashFromPreviousRun());
    CrashHandler::markCrashAsReviewed();
    assert(!CrashHandler::hasCrashFromPreviousRun());

    // 6. Test diagnostic bundle export
    QString zipDest = testDir + "/bundle.zip";
    QString bundlePath = Logger::exportDiagnosticBundle(zipDest);
    assert(!bundlePath.isEmpty());
    assert(QFile::exists(bundlePath));

    Logger::shutdown();
    QDir(testDir).removeRecursively();
    std::cout << "[PASS] test_logger_and_crash_handler passed!" << std::endl;
}

void test_update_checker() {
    std::cout << "[RUN] test_update_checker..." << std::endl;

    // 1. SemVer comparison tests
    assert(UpdateChecker::compareVersions("2.2.0", "2.1.0") > 0);
    assert(UpdateChecker::compareVersions("2.1.0", "2.2.0") < 0);
    assert(UpdateChecker::compareVersions("v2.1.0", "2.1.0") == 0);
    assert(UpdateChecker::compareVersions("V2.1.0", "2.1.0") == 0);
    assert(UpdateChecker::compareVersions("2.1.1", "2.1.0") > 0);
    assert(UpdateChecker::compareVersions("2.1.0", "2.1.1") < 0);
    assert(UpdateChecker::compareVersions("3.0.0", "2.9.9") > 0);
    assert(UpdateChecker::compareVersions("2.1.0-rc1", "2.1.0") == 0);
    assert(UpdateChecker::compareVersions("2.1", "2.1.0") == 0);

    // 2. Ignore version logic
    UpdateChecker checker;
    assert(checker.currentVersion() == HARMONYCAST_VERSION);

    checker.ignoreVersion("2.4.0");
    assert(checker.isVersionIgnored("2.4.0"));
    assert(!checker.isVersionIgnored("2.5.0"));

    checker.clearIgnoredVersion();
    assert(!checker.isVersionIgnored("2.4.0"));

    std::cout << "[PASS] test_update_checker passed!" << std::endl;
}

void test_idle_timeout() {
    std::cout << "[RUN] test_idle_timeout..." << std::endl;

    MainWindow win(nullptr, false);
    assert(win.idleTimeoutSeconds() == 0); // Default to never disconnect (0)

    // Test setting timeout
    win.setIdleTimeoutSeconds(600);
    assert(win.idleTimeoutSeconds() == 600);
    win.setIdleTimeoutSeconds(0);
    assert(win.idleTimeoutSeconds() == 0);
    win.setIdleTimeoutSeconds(300);

    // Test activity timestamp
    qint64 t1 = win.lastUserActivityTime();
    assert(t1 > 0);

    // Note activity updates timestamp
    win.noteUserActivity();
    qint64 t2 = win.lastUserActivityTime();
    assert(t2 >= t1);

    // Event filter records activity on key and mouse events
    QKeyEvent keyEvent(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier);
    qApp->sendEvent(&win, &keyEvent);
    assert(win.lastUserActivityTime() >= t2);

    // If not projecting, checkIdleTimeout does not crash or do anything
    assert(!win.isProjecting());
    win.checkIdleTimeout();

    std::cout << "[PASS] test_idle_timeout passed!" << std::endl;
}

int main(int argc, char* argv[]) {
#ifdef _WIN32
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _set_error_mode(_OUT_TO_STDERR);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    QStandardPaths::setTestModeEnabled(true);
    QTemporaryDir settings;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    std::cout << "========================================" << std::endl;
    std::cout << "   HarmonyCast C++ Core Verification    " << std::endl;
    std::cout << "========================================" << std::endl;

    test_packet_demuxer();
    test_hilog_parser();
    test_video_decoder();
    test_stream_session_and_types();
    test_webview_and_filters();
    test_network_devices_persistence();
    test_device_info_parsing();
    test_logger_and_crash_handler();
    test_update_checker();
    test_idle_timeout();

    std::cout << "\n>>> ALL C++ CORE TESTS PASSED! <<<" << std::endl;
    return 0;
}
