#include "harmonycast/MainWindow.h"
#include "harmonycast/HdcClient.h"
#include "harmonycast/DeviceCommandSafety.h"
#include <QApplication>
#include <QDialogButtonBox>
#include <QElapsedTimer>
#include <QFile>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <iostream>
#include <stdexcept>

using namespace harmonycast;

static void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }

static QByteArray commandTrace() {
    QFile file(QString::fromUtf8(qgetenv("HC_DEVICE_SAFETY_LOG")));
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

static void testCommandClassification() {
    for (const auto& command : QStringList{"ls -la /data", "cat /proc/uptime", "pwd", "id", "whoami", "uname -a", "uptime",
            "df -h /data", "du -h /data", "free", "ps -A -o PID,NAME", "pidof com.yarward.etnroomoh", "date", "date +%s",
            "getprop", "getprop ro.build.version.sdk", "param get", "param get const.product.model", "param dump", "bm dump -a",
            "bm dump -n com.yarward.etnroomoh", "pm list packages", "ifconfig", "ifconfig eth0", "ip addr", "ip address",
            "ip addr show", "ip address show", "ip route", "ip route show", "ip link show"})
        check(DeviceCommandSafety::isReadOnly(HdcClient::commandArguments(command)), "a simple device query is classified as a mutation");
    for (const auto& command : QStringList{"list targets", "list targets -v", "devices", "devices -l", "version", "get-state",
            "get-serialno", "file recv /data/log.txt local.txt", "pull /data/log.txt local.txt"})
        check(DeviceCommandSafety::isReadOnly(HdcClient::commandArguments(command, false)), "a simple host query is classified as a mutation");
    for (const auto& command : QStringList{"", "shell", "rm -rf /data", "echo 1 > /sys/class/ICU/version/StopWatchDog",
            "ls; reboot", "ls && reboot", "ls | sh", "cat `reboot`", "cat $(reboot)", "sh -c ifconfig", "find /data -delete",
            "param set test true", "pm clear com.yarward.etnroomoh", "bm clean -d -n com.yarward.etnroomoh", "date 010100002026",
            "getprop key value", "ifconfig eth0 down", "ip link set eth0 down", "ps\nreboot"})
        check(!DeviceCommandSafety::isReadOnly(HdcClient::commandArguments(command)), "a modifying or compound command bypasses confirmation");
    check(!DeviceCommandSafety::isExactPackage("com.yarward.*") && DeviceCommandSafety::isExactPackage("com.yarward.etnroomoh"),
          "package validation accepts wildcard or rejects a complete bundle");
    check(DeviceCommandSafety::impact({"shell", "reboot"}).contains("中断") &&
          DeviceCommandSafety::impact({"uninstall", "com.test.app"}).contains("卸载") &&
          DeviceCommandSafety::impact({"install", "test.apk"}).contains("覆盖") &&
          DeviceCommandSafety::impact({"push", "local", "remote"}).contains("写入") &&
          DeviceCommandSafety::impact({"target", "mount"}).contains("可写") &&
          DeviceCommandSafety::impact({"shell", "pm clear com.test.app"}).contains("登录") &&
          DeviceCommandSafety::impact({"shell", "bm clean -d -n com.test.app"}).contains("登录") &&
          DeviceCommandSafety::impact({"shell", "bm clean -c -n com.test.app"}).contains("缓存") &&
          DeviceCommandSafety::impact({"shell", "am force-stop com.test.app"}).contains("中断") &&
          DeviceCommandSafety::impact({"shell", "echo 1 > /sys/class/ICU/version/StopWatchDog"}).contains("保护") &&
          DeviceCommandSafety::impact({"tcpip", "5555"}).contains("权限"), "operation consequences are missing");
}

template<class Predicate> static void waitUntil(Predicate predicate) {
    QElapsedTimer timer;
    timer.start();
    while (!predicate() && timer.elapsed() < 4000) { QCoreApplication::processEvents(); QThread::msleep(2); }
    check(predicate(), "cleanup command did not finish");
}

static void testExactCleanupTarget() {
    QSettings("HarmonyCast", "HarmonyCast").setValue("auto_start_mirror", false);
    const auto tool = QCoreApplication::applicationFilePath().toStdString();
    MainWindow window(nullptr, false, tool, tool);
    QMetaObject::invokeMethod(&window, "switchModule", Qt::DirectConnection, Q_ARG(int, 2));
    Device harmony; harmony.serial = "cleanup-oh-usb";
    Device android; android.serial = "cleanup-android-usb"; android.platform = DevicePlatform::Android;
    std::vector<Device> devices{harmony, android};
    check(QMetaObject::invokeMethod(&window, "onDevicesUpdated", Qt::DirectConnection,
        Q_ARG(std::vector<Device>, devices)), "device update unavailable");
    auto* picker = window.findChild<QComboBox*>("DeviceSelector");
    auto* clean = window.findChild<QPushButton*>("ClearAppData");
    auto* input = window.findChild<QLineEdit*>("HdcCommandInput");
    auto* terminal = window.findChild<QTextEdit*>("HdcTerminal");
    check(picker && clean && input && terminal, "cleanup controls missing");
    const QString bundle = "com.yarward.etnroomoh";
    auto choose = [&](const std::string& target) { picker->setCurrentIndex(picker->findData(QString::fromStdString(target))); };
    auto interact = [&](const std::function<void(QInputDialog*)>& select,
                        const std::function<void(QMessageBox*)>& confirm) {
        bool selected = false;
        QElapsedTimer elapsed; elapsed.start();
        QTimer responder;
        responder.setInterval(2);
        QObject::connect(&responder, &QTimer::timeout, &window, [&] {
            auto* active = QApplication::activeModalWidget();
            if (elapsed.elapsed() > 3000) {
                if (auto* dialog = qobject_cast<QDialog*>(active)) dialog->reject();
                return;
            }
            if (auto* dialog = qobject_cast<QInputDialog*>(active)) {
                if (!selected) { selected = true; select(dialog); }
            } else if (auto* dialog = qobject_cast<QMessageBox*>(active)) confirm(dialog);
        });
        responder.start();
        clean->click();
        responder.stop();
        check(selected && elapsed.elapsed() < 3000, "cleanup target dialog missing or did not close");
    };

    choose(harmony.id());
    QMetaObject::invokeMethod(&window, "refreshDeviceInfo", Qt::DirectConnection);
    waitUntil([&] {
        for (const auto* table : window.findChildren<QTableWidget*>()) {
            if (table->columnCount() == 3 && table->horizontalHeaderItem(1) &&
                table->horizontalHeaderItem(1)->text() == "应用包名" && table->rowCount() == 3) return true;
        }
        return false;
    });
    bool emptyByDefault = false, invalidBlocked = true, exactEnabled = false, unexpectedConfirmation = false;
    bool suggestions = false;
    interact([&](QInputDialog* dialog) {
        emptyByDefault = dialog->textValue().isEmpty();
        const auto artifacts = qEnvironmentVariable("HC_DEVICE_SAFETY_ARTIFACTS");
        if (!artifacts.isEmpty()) dialog->grab().save(artifacts + "/application-picker.png");
        suggestions = dialog->comboBoxItems().contains(bundle) && !dialog->comboBoxItems().contains("com.yarward.*");
        auto* buttons = dialog->findChild<QDialogButtonBox*>();
        invalidBlocked = buttons && !buttons->button(QDialogButtonBox::Ok)->isEnabled();
        for (const auto& invalid : QStringList{"com.yarward.*", "com.yarward.?", "com.yarward.[ab]", "com.yarward.",
                "com.yarward.one com.yarward.two", "com.yarward.one;reboot", "$(reboot)", "com.yarward.one\nreboot"}) {
            dialog->setTextValue(invalid);
            invalidBlocked = invalidBlocked && buttons && !buttons->button(QDialogButtonBox::Ok)->isEnabled();
        }
        dialog->setTextValue(bundle);
        exactEnabled = buttons && buttons->button(QDialogButtonBox::Ok)->isEnabled();
        dialog->reject();
    }, [&](QMessageBox* dialog) { unexpectedConfirmation = true; dialog->reject(); });
    check(emptyByDefault && suggestions && invalidBlocked && exactEnabled && !unexpectedConfirmation,
          "cleanup preselects a wildcard or allows ambiguous targets");

    const auto previousCommand = input->text();
    interact([&](QInputDialog* dialog) { dialog->setTextValue("com.yarward.*"); dialog->accept(); },
        [&](QMessageBox* dialog) { unexpectedConfirmation = true; dialog->reject(); });
    check(input->text() == previousCommand && !unexpectedConfirmation, "forced wildcard acceptance reaches the command runner");

    bool sawConfirmation = false, exactConfirmation = false, safeDefault = false;
    auto inspectConfirmation = [&](QMessageBox* dialog) {
        sawConfirmation = true;
        exactConfirmation = dialog->text().contains(bundle) && dialog->text().contains("cleanup-oh-usb");
        safeDefault = dialog->defaultButton() == dialog->button(QMessageBox::No);
        const auto artifacts = qEnvironmentVariable("HC_DEVICE_SAFETY_ARTIFACTS");
        if (!artifacts.isEmpty()) dialog->grab().save(artifacts + "/cache-confirmation.png");
    };
    interact([&](QInputDialog* dialog) { dialog->setTextValue(bundle); dialog->accept(); }, [&](QMessageBox* dialog) {
        inspectConfirmation(dialog);
        dialog->button(QMessageBox::No)->click();
    });
    check(sawConfirmation && exactConfirmation && safeDefault && input->text() == previousCommand,
          "cleanup does not confirm the exact device and package before running");

    sawConfirmation = false;
    interact([&](QInputDialog* dialog) { dialog->setTextValue(bundle); dialog->accept(); }, [&](QMessageBox* dialog) {
        inspectConfirmation(dialog);
        dialog->button(QMessageBox::Yes)->click();
    });
    check(sawConfirmation, "cache cleanup skipped confirmation");
    waitUntil([&] { return terminal->toPlainText().contains("ARGS:[\"-t\",\"cleanup-oh-usb\",\"shell\",\"bm clean -c -n " + bundle + "\"]"); });
    check(input->text() == "bm clean -c -n " + bundle && !terminal->toPlainText().contains("bm clean -d"),
          "cache cleanup clears application data or targets the wrong bundle");
    auto* uninstall = [&]() -> QPushButton* {
        for (auto* button : window.findChildren<QPushButton*>()) if (button->text() == "卸载应用...") return button;
        return nullptr;
    }();
    check(uninstall, "uninstall shortcut missing");
    const auto cacheOutput = terminal->toPlainText();
    clean = uninstall;
    bool uninstallConfirmed = false;
    interact([&](QInputDialog* dialog) { dialog->setTextValue(bundle); dialog->accept(); }, [&](QMessageBox* dialog) {
        uninstallConfirmed = dialog->text().contains("卸载") && dialog->text().contains(bundle);
        dialog->button(QMessageBox::No)->click();
    });
    check(uninstallConfirmed && terminal->toPlainText() == cacheOutput, "uninstall skips confirmation or executes after cancellation");
    clean = window.findChild<QPushButton*>("ClearAppData");

    const auto executed = terminal->toPlainText();
    interact([&](QInputDialog* dialog) { dialog->setTextValue(bundle); dialog->accept(); }, [&](QMessageBox* dialog) {
        choose(android.id());
        dialog->button(QMessageBox::Yes)->click();
    });
    check(terminal->toPlainText() == executed, "device switch redirects a confirmed cleanup to another device");

    check(clean->text().contains("清除应用数据"), "Android data cleanup is labeled cache-only");
    bool androidWarning = false;
    interact([&](QInputDialog* dialog) { dialog->setTextValue(bundle); dialog->accept(); }, [&](QMessageBox* dialog) {
        androidWarning = dialog->text().contains("数据") && dialog->text().contains("登录") &&
            dialog->text().contains(bundle) && dialog->text().contains("cleanup-android-usb");
        dialog->button(QMessageBox::Yes)->click();
    });
    waitUntil([&] { return terminal->toPlainText().contains("ARGS:[\"-s\",\"cleanup-android-usb\",\"shell\",\"pm clear " + bundle + "\"]"); });
    check(androidWarning, "Android cleanup hides its full data deletion scope");
}

static void testDeviceOperationConfirmation() {
    const auto tool = QCoreApplication::applicationFilePath().toStdString();
    MainWindow window(nullptr, false, tool, tool);
    QMetaObject::invokeMethod(&window, "switchModule", Qt::DirectConnection, Q_ARG(int, 2));
    Device first; first.serial = "safety-device-1";
    Device second; second.serial = "safety-device-2";
    std::vector<Device> devices{first, second};
    QMetaObject::invokeMethod(&window, "onDevicesUpdated", Qt::DirectConnection, Q_ARG(std::vector<Device>, devices));
    auto* picker = window.findChild<QComboBox*>("DeviceSelector");
    auto* input = window.findChild<QLineEdit*>("HdcCommandInput");
    auto* mode = window.findChild<QComboBox*>("HdcCommandMode");
    auto* terminal = window.findChild<QTextEdit*>("HdcTerminal");
    check(picker && input && mode && terminal, "device operation controls missing");
    picker->setCurrentIndex(picker->findData("safety-device-1"));
    auto withConfirmation = [&](const std::function<void()>& action, bool accept = false, bool switchDevice = false) {
        int prompts = 0;
        bool identifiesDevice = true, safeDefault = true;
        QTimer responder;
        responder.setInterval(2);
        QObject::connect(&responder, &QTimer::timeout, &window, [&] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                ++prompts;
                identifiesDevice = identifiesDevice && box->text().contains("safety-device-1");
                safeDefault = safeDefault && box->defaultButton() == box->button(QMessageBox::No);
                if (switchDevice) picker->setCurrentIndex(picker->findData("safety-device-2"));
                box->button(accept && prompts == 1 ? QMessageBox::Yes : QMessageBox::No)->click();
            }
        });
        responder.start();
        action();
        responder.stop();
        QCoreApplication::processEvents();
        check(prompts == 1 && identifiesDevice && safeDefault, "device-changing operation lacks exactly one safe confirmation");
    };
    const QString initial = terminal->toPlainText();
    const QByteArray initialTrace = commandTrace();
    const QStringList changingCommands{
        "reboot", "rm -rf /data/local/tmp/test", "bm clean -c -n com.yarward.etnroomoh",
        "bm clean -d -n com.yarward.etnroomoh", "pm clear com.yarward.etnroomoh", "param set test.value true",
        "ifconfig eth0 down", "ip link set eth0 down", "find /data -delete", "echo 1 > /sys/class/ICU/version/StopWatchDog",
        "ls /data; reboot", "cat /data/$(reboot)", "sh -c reboot", "date 010100002026", "unknown-command"};
    mode->setCurrentIndex(0);
    for (const auto& command : changingCommands) {
        input->setText(command);
        withConfirmation([&] { QMetaObject::invokeMethod(&window, "executeCustomHdc", Qt::DirectConnection); });
        check(terminal->toPlainText() == initial, "declined shell operation was executed");
    }
    mode->setCurrentIndex(1);
    for (const auto& command : QStringList{"target mount", "app install -r test.hap", "app uninstall com.yarward.etnroomoh",
            "file send local.txt /data/local/tmp/", "tcpip 5555", "root", "kill-server"}) {
        input->setText(command);
        withConfirmation([&] { QMetaObject::invokeMethod(&window, "executeCustomHdc", Qt::DirectConnection); });
        check(terminal->toPlainText() == initial, "declined host operation was executed");
    }
    withConfirmation([&] { QMetaObject::invokeMethod(&window, "setWatchdogStatusAction", Qt::DirectConnection, Q_ARG(bool, true)); });
    withConfirmation([&] { QMetaObject::invokeMethod(&window, "setWatchdogStatusAction", Qt::DirectConnection, Q_ARG(bool, false)); });
    withConfirmation([&] { QMetaObject::invokeMethod(&window, "feedWatchdogAction", Qt::DirectConnection); });
    withConfirmation([&] { QMetaObject::invokeMethod(&window, "startYarwardApp", Qt::DirectConnection,
        Q_ARG(QString, QString("com.yarward.etnroomoh")), Q_ARG(QString, QString("EntryAbility"))); });
    withConfirmation([&] { QMetaObject::invokeMethod(&window, "stopYarwardApp", Qt::DirectConnection, Q_ARG(QString, QString("com.yarward.etnroomoh"))); });
    withConfirmation([&] { QMetaObject::invokeMethod(&window, "sendKey", Qt::DirectConnection, Q_ARG(QString, QString("power"))); });
    withConfirmation([&] { QMetaObject::invokeMethod(&window, "autoConnectWebView", Qt::DirectConnection); });
    QElapsedTimer settle; settle.start();
    waitUntil([&] { return settle.elapsed() >= 100; });
    check(terminal->toPlainText() == initial && commandTrace() == initialTrace, "declined device shortcut was executed");

    mode->setCurrentIndex(0);
    input->setText("reboot");
    withConfirmation([&] { QMetaObject::invokeMethod(&window, "executeCustomHdc", Qt::DirectConnection); }, true, true);
    check(terminal->toPlainText() == initial, "confirmation executes on a newly selected device");
    picker->setCurrentIndex(picker->findData("safety-device-1"));
    withConfirmation([&] { QMetaObject::invokeMethod(&window, "executeCustomHdc", Qt::DirectConnection); }, true);
    waitUntil([&] { return terminal->toPlainText().contains("ARGS:[\"-t\",\"safety-device-1\",\"shell\",\"reboot\"]"); });
    const auto rebootCount = terminal->toPlainText().count("ARGS:");
    input->setText("ifconfig");
    QMetaObject::invokeMethod(&window, "executeCustomHdc", Qt::DirectConnection);
    waitUntil([&] { return terminal->toPlainText().count("ARGS:") == rebootCount + 1; });
    QPushButton* reboot = nullptr;
    for (auto* button : window.findChildren<QPushButton*>()) if (button->text() == "重启设备") reboot = button;
    check(reboot, "reboot shortcut missing");
    withConfirmation([&] { reboot->click(); }, true);
    waitUntil([&] { return terminal->toPlainText().contains("ARGS:[\"-t\",\"safety-device-1\",\"reboot\"]"); });
}

static void testPlatformCommandBar() {
    const auto executable = QCoreApplication::applicationFilePath().toStdString();
    MainWindow window(nullptr, false, executable, executable);
    QMetaObject::invokeMethod(&window, "switchModule", Qt::DirectConnection, Q_ARG(int, 2));
    auto devices = HdcClient::parseDeviceList("192.168.2.190:8710 TCP Connected Board\nsame-usb USB Connected Board\n");
    const auto android = AdbClient::parseDeviceList("List of devices attached\n192.168.2.190:5555 device\nsame-usb device\n");
    devices.insert(devices.end(), android.begin(), android.end());
    QMetaObject::invokeMethod(&window, "onDevicesUpdated", Qt::DirectConnection, Q_ARG(std::vector<Device>, devices));
    auto* picker = window.findChild<QComboBox*>("DeviceSelector");
    auto* input = window.findChild<QLineEdit*>("HdcCommandInput");
    auto* mode = window.findChild<QComboBox*>("HdcCommandMode");
    auto* presets = window.findChild<QComboBox*>("HdcPresets");
    auto* terminal = window.findChild<QTextEdit*>("HdcTerminal");
    auto* tool = input ? input->parentWidget()->findChild<QLabel*>("Brand") : nullptr;
    auto* prefix = input ? input->parentWidget()->findChild<QLabel*>("TagMuted") : nullptr;
    check(picker && input && mode && presets && terminal && tool && prefix, "platform command controls missing");
    auto choose = [&](const QString& target) {
        const int index = picker->findData(target);
        check(index >= 0, "command target missing from picker");
        picker->setCurrentIndex(index);
    };
    auto openCommands = [&] { QMetaObject::invokeMethod(&window, "switchModule", Qt::DirectConnection, Q_ARG(int, 2)); };
    auto capture = [&](const QString& name) {
        const auto directory = qEnvironmentVariable("HC_COMMAND_PLATFORM_ARTIFACTS");
        if (directory.isEmpty()) return;
        window.resize(1240, 800);
        window.show();
        QCoreApplication::processEvents();
        check(input->parentWidget()->grab().save(directory + '/' + name + ".png"), "command bar preview unavailable");
    };

    choose("android:192.168.2.190:5555");
    openCommands();
    capture("android-commands");
    check(tool->text() == "adb" && prefix->text() == "-s 192.168.2.190:5555" && mode->itemText(1) == "ADB 命令",
          "Android command bar displays an HDC tool, target flag or internal platform prefix");
    check(input->placeholderText().contains("getprop") && presets->findText("getprop") >= 0 && presets->findText("target mount") < 0,
          "Android command hints or templates still use Harmony commands");
    mode->setCurrentIndex(1);
    check(input->placeholderText().contains("devices -l"), "ADB host mode keeps the shell placeholder");
    presets->setCurrentIndex(presets->findText("getprop"));
    check(mode->currentData().toBool() && input->text() == "getprop", "Android shell preset uses host mode");
    QMetaObject::invokeMethod(&window, "executeCustomHdc", Qt::DirectConnection);
    waitUntil([&] { return terminal->toPlainText().contains("ARGS:[\"-s\",\"192.168.2.190:5555\",\"shell\",\"getprop\"]"); });
    check(terminal->toPlainText().contains("$ adb -s 192.168.2.190:5555 shell getprop"), "Android command echo disagrees with the command bar");
    auto updated = devices;
    updated.front().model = "Updated Board";
    QMetaObject::invokeMethod(&window, "onDevicesUpdated", Qt::DirectConnection, Q_ARG(std::vector<Device>, updated));
    openCommands();
    check(tool->text() == "adb" && prefix->text() == "-s 192.168.2.190:5555", "refresh or reopening commands restores an HDC prefix");

    choose("192.168.2.190:8710");
    openCommands();
    capture("harmony-commands");
    check(tool->text() == "hdc" && prefix->text() == "-t 192.168.2.190:8710" && mode->itemText(1) == "HDC 命令",
          "Harmony command bar retains Android transport information");
    check(input->text().isEmpty() && input->placeholderText().contains("ifconfig") && presets->findText("getprop") < 0,
          "platform switch retains an Android command or placeholder");
    mode->setCurrentIndex(1);
    check(input->placeholderText().contains("list targets"), "HDC host mode keeps the shell placeholder");
    presets->setCurrentIndex(presets->findText("ifconfig"));
    QMetaObject::invokeMethod(&window, "executeCustomHdc", Qt::DirectConnection);
    waitUntil([&] { return terminal->toPlainText().contains("ARGS:[\"-t\",\"192.168.2.190:8710\",\"shell\",\"ifconfig\"]"); });
    check(terminal->toPlainText().contains("$ hdc -t 192.168.2.190:8710 shell ifconfig"), "Harmony command echo disagrees with the command bar");

    choose("android:same-usb");
    openCommands();
    check(tool->text() == "adb" && prefix->text() == "-s same-usb", "Android USB target formatting differs from TCP");
    choose("same-usb");
    openCommands();
    check(tool->text() == "hdc" && prefix->text() == "-t same-usb", "Harmony USB target formatting differs from TCP");
    picker->setCurrentIndex(-1);
    openCommands();
    check(tool->text() == "工具" && prefix->text().isEmpty(), "empty device selection leaves a stale command tool or target");
    check(terminal->toPlainText().count("ARGS:") == 2, "switching platform or mode executes a command implicitly");
}

int main(int argc, char** argv) {
    if (argc > 1) {
        QJsonArray args;
        for (int i = 1; i < argc; ++i) args.append(QString::fromUtf8(argv[i]));
        QFile trace(QString::fromUtf8(qgetenv("HC_DEVICE_SAFETY_LOG")));
        if (trace.open(QIODevice::WriteOnly | QIODevice::Append))
            trace.write(QJsonDocument(args).toJson(QJsonDocument::Compact) + '\n');
        if (args.last().toString().contains("<<<PKGS>>>")) {
            std::cout << "<<<PKGS>>>\ncom.yarward.etnroomoh\ncom.yarward.etnbedsideoh\ncom.yarward.*\n<<<PS>>>\n<<<BM_DETAILS>>>\n";
            return 0;
        }
        std::cout << "ARGS:" << QJsonDocument(args).toJson(QJsonDocument::Compact).toStdString();
        return 0;
    }
#if defined(Q_OS_WIN) && QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    qputenv("QT_QPA_PLATFORM", "windows");
#else
    qputenv("QT_QPA_PLATFORM", "offscreen");
#endif
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    QStandardPaths::setTestModeEnabled(true);
    QTemporaryDir temp;
    qputenv("HC_DEVICE_SAFETY_LOG", temp.filePath("device-commands.jsonl").toUtf8());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, temp.path());
    try {
        testCommandClassification();
        testExactCleanupTarget();
        testDeviceOperationConfirmation();
        testPlatformCommandBar();
        check(HdcClient::commandArguments("ls -la /data") == std::vector<std::string>{"shell", "ls -la /data"}, "default is not hdc shell");
        const QString expression = "echo 'hello world' | cat > /data/local/tmp/test.txt";
        check(HdcClient::commandArguments(expression) == std::vector<std::string>{"shell", expression.toStdString()}, "shell expression was split or unquoted");
        check(HdcClient::commandArguments("shell ifconfig") == std::vector<std::string>{"shell", "ifconfig"}, "explicit shell prefix duplicated");
        check(HdcClient::commandArguments("hdc shell ifconfig") == std::vector<std::string>{"shell", "ifconfig"}, "pasted hdc shell prefix duplicated");
        check(HdcClient::commandArguments("hdc list targets") == std::vector<std::string>{"list", "targets"}, "explicit HDC command treated as shell");
        check(HdcClient::commandArguments("file send \"C:/test dir/file.hap\" /data/local/tmp/", false) ==
              std::vector<std::string>{"file", "send", "C:/test dir/file.hap", "/data/local/tmp/"}, "host command quoting lost");
        check(HdcClient::commandArguments("  ").empty() && HdcClient::commandArguments("hdc shell").empty(), "empty input starts interactive shell");
        MainWindow window(nullptr, false, QCoreApplication::applicationFilePath().toStdString(), "/missing/adb");
        auto* input = window.findChild<QLineEdit*>("HdcCommandInput");
        auto* mode = window.findChild<QComboBox*>("HdcCommandMode");
        auto* presets = window.findChild<QComboBox*>("HdcPresets");
        auto* terminal = window.findChild<QTextEdit*>("HdcTerminal");
        check(input && mode && presets && terminal && mode->currentData().toBool(), "shell command UI not default");
        presets->setCurrentIndex(presets->findText("target mount"));
        check(!mode->currentData().toBool(), "target mount preset runs through shell");
        presets->setCurrentIndex(presets->findText("ifconfig"));
        check(mode->currentData().toBool() && input->text() == "ifconfig", "shell preset does not reset default mode");
        check(QMetaObject::invokeMethod(&window, "executeCustomHdc", Qt::DirectConnection), "command execution unavailable");
        QElapsedTimer timer; timer.start();
        while (!terminal->toPlainText().contains("ARGS:") && timer.elapsed() < 4000) { app.processEvents(); QThread::msleep(2); }
        check(terminal->toPlainText().contains("ARGS:[\"shell\",\"ifconfig\"]"), "actual HDC arguments differ from UI default");

        ScreenView screen;
        screen.setPalette(IconManager::getAppPalette());
        screen.resize(300, 200);
        check(screen.grab().toImage().pixelColor(0, 0) == screen.palette().color(QPalette::Window), "empty mirror background remains black");
        QImage video(100, 100, QImage::Format_RGB32); video.fill(QColor("#be3246"));
        screen.setImage(video);
        auto rendered = screen.grab().toImage();
        const auto dpr = rendered.devicePixelRatio();
        check(rendered.pixelColor(0, 0) == screen.palette().color(QPalette::Window), "video margin remains black");
        check(rendered.pixelColor(qRound(150 * dpr), qRound(100 * dpr)) == QColor("#be3246"), "video pixels changed with the canvas theme");
        int displayUpdates = 0;
        QObject::connect(&screen, &ScreenView::presentationChanged, &screen, [&](QSize, int, qreal) { ++displayUpdates; });
        QEvent monitorChange(QEvent::ScreenChangeInternal);
        QApplication::sendEvent(&screen, &monitorChange);
        check(displayUpdates == 1 && screen.image() == video, "monitor changes do not refresh the presentation or alter captured pixels");
        std::cout << "HDC default shell and mirror canvas tests passed\n";
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    return 0;
}
