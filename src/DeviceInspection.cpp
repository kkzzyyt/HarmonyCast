#include "harmonycast/DeviceInspection.h"
#include "harmonycast/DeviceManager.h"
#include "harmonycast/AdbClient.h"
#include <QFileInfo>
#include <QElapsedTimer>
#include <QPointer>
#include <QDir>
#include <QMap>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace harmonycast {
namespace {

QString commandDetail(const CommandResult& result) {
    // Transport errors must stay visible even after a large partial snapshot.
    QString detail = QString::fromStdString(result.err + "\n" + result.out).trimmed();
    if (detail.isEmpty()) detail = QString("HDC 退出码 %1").arg(result.exit_code);
    return detail.left(1024);
}

bool commandFailed(const CommandResult& result) {
    static const QRegularExpression failure(
        R"(\[Fail\]|\[E[0-9a-f]+\]|unauthori[sz]ed|\bfailed\b|\berror\b|permission denied)",
        QRegularExpression::CaseInsensitiveOption);
    return !result.success() || failure.match(QString::fromStdString(result.out + "\n" + result.err)).hasMatch();
}

void appendNote(InspectionResult& result, const QString& note) {
    if (!result.notes.isEmpty()) result.notes += "；";
    result.notes += note;
}

QString cleanValue(const QString& value) {
    const QString first = value.trimmed().section('\n', 0, 0).trimmed();
    static const QRegularExpression invalid(R"(^(\[|error\b|fail\b|invalid\b|unknown\b|not found\b|permission denied\b|access denied\b|operation not permitted\b|cat:)|\b(get parameter.*fail|parameter.*not (found|exist))\b)",
                                             QRegularExpression::CaseInsensitiveOption);
    return invalid.match(first).hasMatch() ? QString{} : first;
}

QString amount(const std::optional<quint64>& value, double divisor) {
    return value ? QString::number(static_cast<double>(*value) / divisor, 'f', 2) : QString{};
}

QString memoryPercent(const InspectionResult& row) {
    if (!row.memoryTotalKiB || !row.memoryAvailableKiB || *row.memoryTotalKiB == 0 ||
        *row.memoryAvailableKiB > *row.memoryTotalKiB) return {};
    return QString::number(100.0 * (1.0 - static_cast<double>(*row.memoryAvailableKiB) / *row.memoryTotalKiB), 'f', 1);
}

QByteArray csvLine(const QStringList& values) {
    QStringList quoted;
    for (QString value : values) {
        value.remove(QChar(0));
        const QString trimmed = value.trimmed();
        // Device strings are untrusted spreadsheet cells, even inside quotes.
        if ((!trimmed.isEmpty() && QString("=+-@").contains(trimmed.front())) ||
            (!value.isEmpty() && QString("\t\r\n").contains(value.front()))) value.prepend('\'');
        value.replace('"', "\"\"");
        quoted << '"' + value + '"';
    }
    return (quoted.join(',') + "\r\n").toUtf8();
}

} // namespace

std::optional<QString> InspectionReport::readTargetFile(const QString& path, QString* error) {
    if (error) error->clear();
    auto fail = [&](const QString& reason) -> std::optional<QString> { if (error) *error = reason; return std::nullopt; };
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return fail(file.errorString());
    const auto bytes = file.read(MaxImportBytes + 1);
    if (file.error() != QFile::NoError) return fail(file.errorString());
    if (bytes.size() > MaxImportBytes) return fail("IP 列表文件不能超过 1 MiB");
    QString text;
    if (bytes.startsWith(QByteArray::fromHex("fffe")) || bytes.startsWith(QByteArray::fromHex("feff"))) {
        if (bytes.size() % 2 != 0) return fail("UTF-16 文件内容不完整");
        const bool littleEndian = static_cast<unsigned char>(bytes[0]) == 0xff;
        for (int i = 2; i < bytes.size(); i += 2) {
            const auto a = static_cast<unsigned char>(bytes[i]);
            const auto b = static_cast<unsigned char>(bytes[i + 1]);
            text += QChar(static_cast<ushort>(littleEndian ? (a | b << 8) : (a << 8 | b)));
        }
    } else {
        text = QString::fromUtf8(bytes);
        if (text.startsWith(QChar(0xfeff))) text.remove(0, 1);
    }
    return text;
}

InspectionImport InspectionReport::parseTargets(const QString& text, DevicePlatform platform) {
    InspectionImport result;
    QSet<QString> seen;
    static const QRegularExpression targetPattern(R"(^((?:\d{1,3}\.){3}\d{1,3})(?::(\d{1,5}))?$)");
    const auto lines = text.split('\n');
    bool limitReported = false;
    for (int i = 0; i < lines.size(); ++i) {
        QString line = lines[i];
        if (i == 0 && line.startsWith(QChar(0xfeff))) line.remove(0, 1);
        line = line.section('#', 0, 0).trimmed();
        if (line.isEmpty()) continue;
        const auto tokens = line.split(QRegularExpression("[\\s,;，；]+"), Qt::SkipEmptyParts);
        for (const auto& token : tokens) {
            const auto match = targetPattern.match(token);
            bool valid = match.hasMatch();
            const QString ip = match.captured(1);
            for (const auto& octet : ip.split('.')) {
                if (octet.isEmpty() || octet.toInt() > 255 || (octet.size() > 1 && octet.startsWith('0'))) valid = false;
            }
            const int port = match.captured(2).isEmpty() ? defaultDevicePort(platform) : match.captured(2).toInt();
            if (port <= 0 || port > 65535) valid = false;
            if (!valid) {
                result.errors << QString("第 %1 行：%2").arg(i + 1).arg(token.left(80));
                continue;
            }
            InspectionTarget target{ip, port, platform};
            if (seen.contains(target.endpoint())) {
                ++result.duplicates;
            } else if (result.targets.size() < MaxTargets) {
                seen.insert(target.endpoint());
                result.targets.push_back(std::move(target));
            } else if (!limitReported) {
                result.errors << QString("单次最多导入 %1 台设备").arg(MaxTargets);
                limitReported = true;
            }
        }
    }
    return result;
}

QString InspectionReport::collectionScript(DevicePlatform platform) {
    // Fixed, read-only script: imported addresses are passed only as HDC arguments.
    QString script = QStringLiteral(
        "echo '<<<HC_INSPECTION:BEGIN>>>'; "
        "echo '<<<HC_INSPECTION:ICU>>>'; "
        "for dir in /sys/class/ICU/version /sys/class/icu/version /sys/class/ICU /sys/class/icu; do "
        "for f in model Model MODEL Version version mcu_version MCU_Version mcuVersion MCUVersion MCU icu_version; do "
        "if [ -r \"$dir/$f\" ]; then echo \"$f: $(cat \"$dir/$f\" 2>/dev/null)\"; fi; done; done; "
        "echo '<<<HC_INSPECTION:SERIAL>>>'; param get ohos.boot.sn 2>/dev/null; "
        "echo '<<<HC_INSPECTION:SOFTWARE>>>'; param get const.product.software.version 2>/dev/null; "
        "echo '<<<HC_INSPECTION:SYSTEM>>>'; param get const.ohos.fullname 2>/dev/null; "
        "echo '<<<HC_INSPECTION:UPTIME>>>'; cat /proc/uptime 2>/dev/null; "
        "echo '<<<HC_INSPECTION:MEMORY>>>'; cat /proc/meminfo 2>/dev/null; "
        "echo '<<<HC_INSPECTION:IP>>>'; ip -o -4 addr show 2>/dev/null; "
        "echo '<<<HC_INSPECTION:IFCONFIG>>>'; ifconfig 2>/dev/null; "
        "echo '<<<HC_INSPECTION:MAC>>>'; "
        "for i in /sys/class/net/*; do [ -r \"$i/address\" ] && "
        "echo \"$(basename \"$i\") $(cat \"$i/address\" 2>/dev/null)\"; done; "
        "echo '<<<HC_INSPECTION:LOAD>>>'; cat /proc/loadavg 2>/dev/null; "
        "echo '<<<HC_INSPECTION:END>>>'");
    if (platform == DevicePlatform::Android) {
        script.replace("param get ohos.boot.sn", "getprop ro.serialno");
        script.replace("param get const.ohos.fullname", "echo Android $(getprop ro.build.version.release)");
        script.replace("param get const.product.software.version", "getprop ro.build.display.id");
        script.replace("echo '<<<HC_INSPECTION:ICU>>>';", "echo '<<<HC_INSPECTION:ICU>>>'; echo model: $(getprop ro.product.model);");
    }
    return script;
}

InspectionResult InspectionReport::parseSnapshot(const InspectionTarget& target, const QString& output) {
    InspectionResult row;
    row.target = target;
    row.inspectedAt = QDateTime::currentDateTime();
    QMap<QString, QString> sections;
    QString current;
    bool began = false, ended = false;
    static const QRegularExpression marker(R"(^<<<HC_INSPECTION:([A-Z]+)>>>$)");
    for (QString line : output.split('\n')) {
        if (line.endsWith('\r')) line.chop(1);
        const auto match = marker.match(line);
        if (match.hasMatch()) {
            current = match.captured(1);
            if (current == "BEGIN") began = true;
            if (current == "END") ended = true;
        } else if (began && !ended) {
            sections[current] += line + '\n';
        }
    }
    if (!began) {
        row.status = InspectionStatus::Failed;
        row.notes = "读取失败：" + (output.trimmed().isEmpty() ? QStringLiteral("设备未返回巡检信息") : output.trimmed().left(1024));
        return row;
    }
    // The script orders version nodes before root nodes. Keep the first usable
    // hardware model and firmware version when several ICU aliases exist.
    for (const auto& line : sections["ICU"].split('\n')) {
        DeviceInfo icu;
        DeviceManager::parseIcuInfo(icu, line.toStdString());
        if (row.model.isEmpty()) row.model = cleanValue(QString::fromStdString(icu.icu_model));
        if (row.mcuVersion.isEmpty()) row.mcuVersion = cleanValue(QString::fromStdString(icu.icu_version));
        if (!row.model.isEmpty() && !row.mcuVersion.isEmpty()) break;
    }
    row.serial = cleanValue(sections["SERIAL"]);
    row.systemVersion = cleanValue(sections["SOFTWARE"]);
    if (row.systemVersion.isEmpty()) row.systemVersion = cleanValue(sections["SYSTEM"]);
    bool ok = false;
    double seconds = sections["UPTIME"].simplified().section(' ', 0, 0).toDouble(&ok);
    if (ok && std::isfinite(seconds) && seconds >= 0 && seconds < static_cast<double>(std::numeric_limits<qint64>::max()))
        row.uptimeSeconds = static_cast<qint64>(seconds);

    auto memory = [&](const QString& key) -> std::optional<quint64> {
        const auto match = QRegularExpression("(?m)^" + key + R"(:\s+(\d+)\s+kB\s*$)").match(sections["MEMORY"]);
        if (!match.hasMatch()) return {};
        const auto value = match.captured(1).toULongLong(&ok);
        return ok ? std::optional<quint64>(value) : std::nullopt;
    };
    row.memoryTotalKiB = memory("MemTotal");
    if (row.memoryTotalKiB && *row.memoryTotalKiB == 0) row.memoryTotalKiB.reset();
    row.memoryAvailableKiB = memory("MemAvailable");
    if (!row.memoryTotalKiB || (row.memoryAvailableKiB && *row.memoryAvailableKiB > *row.memoryTotalKiB))
        row.memoryAvailableKiB.reset();

    const auto loads = sections["LOAD"].simplified().split(' ', Qt::SkipEmptyParts);
    if (loads.size() >= 3) {
        bool valid = true;
        for (int i = 0; i < 3; ++i) {
            const double load = loads[i].toDouble(&ok);
            valid = valid && ok && std::isfinite(load) && load >= 0;
        }
        if (valid) row.cpuLoad = loads.mid(0, 3).join(" / ");
    }

    QMap<QString, InspectionNetwork> networks;
    static const QRegularExpression macPattern(R"(^([^\s]+)\s+((?:[0-9a-f]{2}:){5}[0-9a-f]{2})$)", QRegularExpression::CaseInsensitiveOption);
    for (const auto& line : sections["MAC"].split('\n')) {
        auto match = macPattern.match(line.trimmed());
        if (match.hasMatch()) networks[match.captured(1)].mac = match.captured(2).toLower();
    }
    auto addIp = [&](const QString& name, const QString& ip) {
        if (name == "lo" || ip.startsWith("127.") || ip == "0.0.0.0") return;
        auto& net = networks[name];
        if (!net.ips.contains(ip)) net.ips << ip;
    };
    static const QRegularExpression ipPattern(R"(^\d+:\s+([^\s:@]+)(?:@[^\s:]+)?\s+.*?\binet\s+([\d.]+)(?:/|\s))");
    for (const auto& line : sections["IP"].split('\n')) {
        auto match = ipPattern.match(line);
        if (match.hasMatch()) addIp(match.captured(1), match.captured(2));
    }
    QString iface;
    static const QRegularExpression ifacePattern(R"(^([a-zA-Z0-9_.-]+)(?::\s|\s))");
    static const QRegularExpression inetPattern(R"(\binet\s+(?:addr:)?([\d.]+))");
    static const QRegularExpression etherPattern(R"((?:HWaddr|ether)\s+((?:[0-9a-f]{2}:){5}[0-9a-f]{2}))", QRegularExpression::CaseInsensitiveOption);
    for (const auto& line : sections["IFCONFIG"].split('\n')) {
        auto match = ifacePattern.match(line);
        if (match.hasMatch()) iface = match.captured(1);
        if (iface.isEmpty()) continue;
        match = inetPattern.match(line);
        if (match.hasMatch()) addIp(iface, match.captured(1));
        match = etherPattern.match(line);
        if (match.hasMatch()) networks[iface].mac = match.captured(1).toLower();
    }
    for (auto it = networks.begin(); it != networks.end(); ++it) {
        auto net = it.value();
        net.name = it.key();
        if (net.mac == "00:00:00:00:00:00") net.mac.clear();
        if (net.name != "lo" && (!net.ips.isEmpty() || !net.mac.isEmpty())) row.networks.push_back(std::move(net));
    }

    QStringList missing;
    if (!row.uptimeSeconds) missing << "运行时间";
    if (!row.memoryTotalKiB) missing << "总内存";
    if (!row.memoryAvailableKiB) missing << "可用内存";
    if (macs(row).isEmpty()) missing << "MAC 地址";
    if (row.model.isEmpty()) missing << (target.platform == DevicePlatform::Android ? "设备型号" : "看门狗硬件型号");
    if (target.platform == DevicePlatform::OpenHarmony && row.mcuVersion.isEmpty()) missing << "单片机版本";
    if (row.systemVersion.isEmpty()) missing << "系统版本";
    if (row.cpuLoad.isEmpty()) missing << "CPU 负载";
    row.status = missing.isEmpty() && ended ? InspectionStatus::Succeeded : InspectionStatus::Partial;
    if (!missing.isEmpty()) appendNote(row, "未读取到：" + missing.join("、"));
    if (!ended) appendNote(row, "采集未完整返回");
    if (!row.uptimeSeconds && !row.memoryTotalKiB && row.networks.empty() && row.model.isEmpty()) {
        row.status = InspectionStatus::Failed;
        appendNote(row, "设备未返回有效信息");
    }
    return row;
}

QString InspectionReport::statusText(InspectionStatus status) {
    switch (status) {
    case InspectionStatus::Pending: return "待巡检";
    case InspectionStatus::Connecting: return "连接中";
    case InspectionStatus::Collecting: return "采集中";
    case InspectionStatus::Succeeded: return "完成";
    case InspectionStatus::Partial: return "部分完成";
    case InspectionStatus::Failed: return "失败";
    case InspectionStatus::Cancelled: return "已停止";
    case InspectionStatus::Cleaning: return "清理中";
    case InspectionStatus::Installing: return "安装中";
    case InspectionStatus::Uninstalling: return "卸载中";
    case InspectionStatus::Skipped: return "无匹配应用";
    }
    return {};
}

QString InspectionReport::uptime(const InspectionResult& row) {
    if (!row.uptimeSeconds) return {};
    const qint64 seconds = *row.uptimeSeconds;
    return QString("%1 天 %2 小时 %3 分 %4 秒").arg(seconds / 86400).arg(seconds / 3600 % 24)
        .arg(seconds / 60 % 60).arg(seconds % 60);
}

QString InspectionReport::ips(const InspectionResult& row) {
    QStringList values;
    for (const auto& net : row.networks) if (!net.ips.isEmpty()) values << net.name + ": " + net.ips.join(", ");
    return values.join("; ");
}

QString InspectionReport::macs(const InspectionResult& row) {
    QStringList values;
    for (const auto& net : row.networks) if (!net.mac.isEmpty()) values << net.name + ": " + net.mac;
    return values.join("; ");
}

QStringList InspectionReport::cleanupPackages() {
    return {"com.yarward.etnbedsideoh", "com.yarward.etnroomoh", "com.yarward.etndoorcontrol_a33"};
}

QString InspectionReport::taskName(InspectionTask task) {
    switch (task) {
    case InspectionTask::Inspect: return "巡检";
    case InspectionTask::ClearApplicationData: return "清理";
    case InspectionTask::UninstallApplications: return "卸载";
    case InspectionTask::InstallApplications: return "安装";
    }
    return {};
}

QStringList InspectionReport::installationFiles(const QStringList& paths, DevicePlatform platform, QString* error) {
    if (error) error->clear();
    auto fail = [&](const QString& message) { if (error) *error = message; return QStringList{}; };
    if (paths.isEmpty()) return fail("请选择安装包");
    if (paths.size() > 32) return fail("单次最多选择 32 个安装包");
    QStringList files;
    for (const auto& path : paths) {
        const QFileInfo file(path);
        const auto suffix = file.suffix().toLower();
        if ((platform == DevicePlatform::Android && suffix != "apk") ||
            (platform == DevicePlatform::OpenHarmony && suffix != "hap" && suffix != "app"))
            return fail("安装包格式与设备平台不匹配：" + file.fileName());
        if (!file.isFile() || !file.isReadable() || file.size() <= 0)
            return fail("安装包不存在、为空或无法读取：" + path);
        const auto canonical = QDir::toNativeSeparators(file.canonicalFilePath());
        if (canonical.isEmpty()) return fail("无法读取安装包路径：" + path);
        if (!files.contains(canonical)) files << canonical;
    }
    return files;
}

QString InspectionReport::applicationCleanupText(const ApplicationCleanupResult& result, InspectionTask task) {
    switch (result.status) {
    case ApplicationCleanupStatus::Pending: return "未执行";
    case ApplicationCleanupStatus::Running: return taskName(task) + "中";
    case ApplicationCleanupStatus::Succeeded: return "已" + taskName(task);
    case ApplicationCleanupStatus::NotInstalled: return "未安装（跳过）";
    case ApplicationCleanupStatus::Failed: return "失败：" + result.detail;
    case ApplicationCleanupStatus::Cancelled: return "已停止：" + result.detail;
    }
    return {};
}

QStringList InspectionReport::headers(InspectionTask task) {
    if (task == InspectionTask::InstallApplications)
        return {"目标 IP", "设备端口", "安装结果", "执行时间", "安装包结果", "安装包路径", "备注"};
    if (task == InspectionTask::ClearApplicationData || task == InspectionTask::UninstallApplications) {
        QStringList columns{"目标 IP", "HDC 端口", taskName(task) + "结果", "执行时间"};
        columns << cleanupPackages();
        columns << "备注";
        return columns;
    }
    return {"目标 IP", "巡检结果", "运行时间", "科室", "床位", "房间", "运行秒数", "设备型号", "系统镜像版本",
            "MAC 地址", "CPU 负载（1/5/15 分钟）", "总内存（MiB）", "已用内存（MiB）", "可用内存（MiB）",
            "内存使用率（%）", "巡检时间", "单片机版本", "序列号"};
}

QStringList InspectionReport::cells(const InspectionResult& row) {
    if (row.task == InspectionTask::InstallApplications) {
        QStringList applications, paths;
        for (const auto& app : row.applications) {
            applications << app.package + "：" + applicationCleanupText(app, row.task);
            paths << app.sourcePath;
        }
        return {row.target.ip, QString::number(row.target.port), statusText(row.status),
            row.inspectedAt.toString("yyyy-MM-dd HH:mm:ss"), applications.join('\n'), paths.join('\n'), row.notes};
    }
    if (row.task == InspectionTask::ClearApplicationData || row.task == InspectionTask::UninstallApplications) {
        QStringList columns{row.target.ip, QString::number(row.target.port), statusText(row.status),
            row.inspectedAt.toString("yyyy-MM-dd HH:mm:ss")};
        for (const auto& package : cleanupPackages()) {
            const auto found = std::find_if(row.applications.begin(), row.applications.end(),
                [&package](const ApplicationCleanupResult& app) { return app.package == package; });
            columns << (found == row.applications.end() ? QString{} : applicationCleanupText(*found, row.task));
        }
        columns << row.notes;
        return columns;
    }
    std::optional<quint64> used;
    if (row.memoryTotalKiB && row.memoryAvailableKiB && *row.memoryAvailableKiB <= *row.memoryTotalKiB)
        used = *row.memoryTotalKiB - *row.memoryAvailableKiB;
    const auto result = statusText(row.status) + (row.notes.isEmpty() ? QString{} : "：" + row.notes);
    return {row.target.ip, result, uptime(row), row.target.department, row.target.bed, row.target.room,
            row.uptimeSeconds ? QString::number(*row.uptimeSeconds) : QString{}, row.model, row.systemVersion, macs(row), row.cpuLoad,
            amount(row.memoryTotalKiB, 1024), amount(used, 1024), amount(row.memoryAvailableKiB, 1024), memoryPercent(row),
            row.inspectedAt.toString("yyyy-MM-dd HH:mm:ss"), row.mcuVersion, row.serial};
}

bool InspectionReport::writeCsv(const QString& path, const std::vector<InspectionResult>& results, QString* error) {
    if (error) error->clear();
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        if (error) *error = file.errorString();
        return false;
    }
    auto write = [&](const QByteArray& bytes) { return file.write(bytes) == bytes.size(); };
    const auto task = results.empty() ? InspectionTask::Inspect : results.front().task;
    bool ok = write(QByteArray::fromHex("efbbbf")) && write(csvLine(headers(task)));
    for (const auto& row : results) if (ok) ok = write(csvLine(cells(row)));
    if (!ok || !file.commit()) {
        if (error) *error = file.errorString();
        return false;
    }
    return true;
}

InspectionRunner::InspectionRunner(std::shared_ptr<DeviceClient> hdc, QObject* parent, int commandTimeoutMs,
                                   int installationTimeoutMs, int maxConcurrency, int retryDelayMs)
    : QObject(parent), m_hdc(std::move(hdc)), m_command_timeout_ms(std::max(100, commandTimeoutMs)),
      m_installation_timeout_ms(std::max(100, installationTimeoutMs)),
      m_max_concurrency(std::clamp(maxConcurrency, 1, 8)), m_retry_delay_ms(std::max(0, retryDelayMs)),
      m_retry_timer(new QTimer(this)) {
    m_retry_timer->setSingleShot(true);
    connect(m_retry_timer, &QTimer::timeout, this, [this] {
        if (currentBatch(m_retry_generation) && !m_stopping) connectCurrent();
    });
}

InspectionRunner::~InspectionRunner() {
    for (auto& worker : m_workers) {
        worker.runner->disconnect(this);
        delete worker.runner;
    }
    if (m_process) {
        m_process->disconnect(this);
        m_process->kill();
        m_process->waitForFinished(1000);
    }
    if (m_running && m_connection_attempted && m_index < static_cast<int>(m_results.size())) {
        const auto endpoint = m_results[m_index].target.endpoint().toStdString();
        if (m_hdc->platform() == DevicePlatform::Android) AdbClient::runProcess(m_hdc_path, {"disconnect", endpoint}, "", 2000);
        else HdcClient::runProcess(m_hdc_path, {"tconn", endpoint, "-remove"}, "", 2000);
    }
}

bool InspectionRunner::start(const std::vector<InspectionTarget>& targets) {
    return startBatch(targets, InspectionTask::Inspect, {});
}

bool InspectionRunner::startApplicationCleanup(const std::vector<InspectionTarget>& targets, const QStringList& packages) {
    return startSelectedApplications(targets, InspectionTask::ClearApplicationData, packages);
}

bool InspectionRunner::startApplicationUninstall(const std::vector<InspectionTarget>& targets, const QStringList& packages) {
    return startSelectedApplications(targets, InspectionTask::UninstallApplications, packages);
}

bool InspectionRunner::startApplicationInstall(const std::vector<InspectionTarget>& targets, const QStringList& files) {
    if (!m_hdc) return false;
    const auto validated = InspectionReport::installationFiles(files, m_hdc->platform());
    return !validated.isEmpty() && startBatch(targets, InspectionTask::InstallApplications, validated);
}

bool InspectionRunner::startSelectedApplications(const std::vector<InspectionTarget>& targets, InspectionTask task, const QStringList& packages) {
    if (!m_hdc || m_hdc->platform() != DevicePlatform::OpenHarmony || packages.isEmpty()) return false;
    const auto allowed = InspectionReport::cleanupPackages();
    QStringList selected;
    for (const auto& package : packages) {
        if (!allowed.contains(package)) return false;
        if (!selected.contains(package)) selected << package;
    }
    return startBatch(targets, task, selected);
}

bool InspectionRunner::startBatch(const std::vector<InspectionTarget>& targets, InspectionTask task, const QStringList& packages) {
    if (m_running || !m_hdc || targets.empty() || targets.size() > InspectionReport::MaxTargets) return false;
    QSet<QString> uniqueTargets;
    for (const auto& target : targets) {
        if (task != InspectionTask::Inspect && uniqueTargets.contains(target.endpoint())) return false;
        uniqueTargets.insert(target.endpoint());
        if (target.platform != m_hdc->platform()) return false;
        const auto parsed = InspectionReport::parseTargets(target.endpoint(), target.platform);
        if (!parsed.errors.isEmpty() || parsed.targets.size() != 1 || parsed.targets.front().endpoint() != target.endpoint()) return false;
    }
    std::shared_ptr<QTemporaryDir> install_directory;
    if (task == InspectionTask::InstallApplications && m_hdc->platform() == DevicePlatform::OpenHarmony) {
        auto directory = std::make_shared<QTemporaryDir>(QDir::tempPath() + "/hc_install_XXXXXX");
        if (!directory->isValid()) return false;
        install_directory = std::move(directory);
    }
    m_results.clear();
    m_prepared_installations.clear();
    m_install_directory = std::move(install_directory);
    m_task = task;
    for (const auto& target : targets) {
        InspectionResult row;
        row.target = target;
        row.task = task;
        for (const auto& package : packages) {
            ApplicationCleanupResult app;
            app.package = task == InspectionTask::InstallApplications ? QFileInfo(package).fileName() : package;
            if (task == InspectionTask::InstallApplications) app.sourcePath = package;
            row.applications.push_back(std::move(app));
        }
        m_results.push_back(std::move(row));
    }
    m_hdc_path = m_hdc->path();
    const QFileInfo executable(QString::fromStdString(m_hdc_path));
    if (executable.exists()) m_hdc_path = executable.absoluteFilePath().toStdString();
    m_index = 0;
    m_stopping = false;
    m_connection_attempted = false;
    m_disconnecting = false;
    m_connect_attempt = 0;
    m_retry_after_disconnect = false;
    m_retry_timer->stop();
    m_parallel = task == InspectionTask::Inspect && m_max_concurrency > 1 && targets.size() > 1;
    m_completed = 0;
    m_assigned.assign(targets.size(), false);
    m_target_groups.assign(targets.size(), {});
    QMap<QString, int> representatives;
    for (int index = 0; index < static_cast<int>(targets.size()); ++index) {
        const auto endpoint = targets[index].endpoint();
        if (!representatives.contains(endpoint)) representatives.insert(endpoint, index);
        m_target_groups[representatives.value(endpoint)].push_back(index);
    }
    const auto generation = ++m_batch_generation;
    m_running = true;
    QPointer<InspectionRunner> guard(this);
    emit runningChanged(true);
    if (!guard || !currentBatch(generation)) return true;
    emit progressChanged(0, static_cast<int>(m_results.size()));
    if (!guard || !currentBatch(generation)) return true;
    if (m_parallel) queueAction([this] { startParallelInspection(); });
    else queueAction([this] { nextTarget(); });
    return true;
}

void InspectionRunner::queueAction(std::function<void()> action) {
    const auto generation = m_batch_generation;
    QTimer::singleShot(0, this, [this, generation, action = std::move(action)] {
        if (currentBatch(generation)) action();
    });
}

void InspectionRunner::stop() {
    if (!m_running || m_stopping) return;
    const auto generation = m_batch_generation;
    QPointer<InspectionRunner> guard(this);
    m_stopping = true;
    if (m_parallel) {
        std::vector<QPointer<InspectionRunner>> workers;
        for (const auto& worker : m_workers) if (worker.index >= 0) workers.emplace_back(worker.runner);
        emit activityChanged("正在停止，断开所有当前巡检设备后结束");
        if (!guard || !currentBatch(generation)) return;
        // stop() can synchronously emit finished and clear the parent's slots.
        // Iterate owned QPointers, never references into the mutable slot vector.
        for (const auto& worker : workers) {
            if (worker) worker->stop();
            if (!guard || !currentBatch(generation)) return;
        }
        if (std::none_of(m_workers.begin(), m_workers.end(), [](const WorkerSlot& slot) { return slot.index >= 0; }))
            finishParallelInspection();
        return;
    }
    if (m_retry_timer->isActive()) {
        m_retry_timer->stop();
        const auto members = m_target_groups[m_index];
        for (const int member : members) {
            auto& row = m_results[member];
            row.status = InspectionStatus::Cancelled; row.notes = "用户停止，未继续重连"; row.activity.clear();
        }
        m_completed += static_cast<int>(members.size());
        ++m_index;
        for (const int member : members) {
            emit targetChanged(member);
            if (!guard || !currentBatch(generation)) return;
        }
        emit progressChanged(m_completed, static_cast<int>(m_results.size()));
        if (!guard || !currentBatch(generation)) return;
        finishBatch();
        return;
    }
    if (m_index < static_cast<int>(m_results.size()) && !m_disconnecting) {
        m_results[m_index].activity = "停止中";
        emit targetChanged(m_index);
        if (!guard || !currentBatch(generation)) return;
    }
    emit activityChanged("正在停止，断开当前设备后结束");
    if (!guard || !currentBatch(generation)) return;
    if (m_process && !m_disconnecting) m_process->kill();
}

void InspectionRunner::startParallelInspection() {
    if (!m_running || !m_parallel || !m_workers.empty()) return;
    if (m_stopping) { finishParallelInspection(); return; }
    const auto generation = m_batch_generation;
    const int count = std::min(m_max_concurrency, static_cast<int>(m_results.size()));
    m_workers.reserve(count);
    for (int slot = 0; slot < count; ++slot) {
        auto* worker = new InspectionRunner(m_hdc, this, m_command_timeout_ms, m_installation_timeout_ms, 1, m_retry_delay_ms);
        m_workers.push_back({worker, -1});
        connect(worker, &InspectionRunner::targetChanged, this, [this, slot, generation](int) {
            if (!currentBatch(generation) || !m_parallel || slot >= static_cast<int>(m_workers.size())) return;
            const auto index = m_workers[slot].index;
            QPointer<InspectionRunner> worker = m_workers[slot].runner;
            if (index < 0 || !worker || worker->results().empty()) return;
            const auto snapshot = worker->results().front();
            const auto members = m_target_groups[index];
            // Commit all aliases before emitting any public callback. A direct
            // targetChanged slot is allowed to stop or restart the whole batch.
            for (const int member : members) {
                const auto target = m_results[member].target;
                m_results[member] = snapshot;
                m_results[member].target = target;
            }
            QPointer<InspectionRunner> guard(this);
            for (const int member : members) {
                emit targetChanged(member);
                if (!guard || !currentBatch(generation)) return;
            }
        });
        connect(worker, &InspectionRunner::activityChanged, this, [this, generation](const QString& activity) {
            if (currentBatch(generation)) emit activityChanged(activity);
        });
        connect(worker, &InspectionRunner::finished, this, [this, slot, generation](bool) {
            if (!currentBatch(generation) || !m_parallel || slot >= static_cast<int>(m_workers.size())) return;
            const auto index = m_workers[slot].index;
            QPointer<InspectionRunner> worker = m_workers[slot].runner;
            if (index < 0 || !worker || worker->results().empty()) return;
            const auto snapshot = worker->results().front();
            const auto members = m_target_groups[index];
            m_workers[slot].index = -1;
            for (const int member : members) {
                const auto target = m_results[member].target;
                m_results[member] = snapshot;
                m_results[member].target = target;
            }
            m_completed += static_cast<int>(members.size());
            QPointer<InspectionRunner> guard(this);
            for (const int member : members) {
                emit targetChanged(member);
                if (!guard || !currentBatch(generation)) return;
            }
            emit progressChanged(m_completed, static_cast<int>(m_results.size()));
            if (!guard || !currentBatch(generation)) return;
            queueAction([this] { dispatchParallel(); });
        });
    }
    dispatchParallel();
}

void InspectionRunner::dispatchParallel() {
    if (!m_running || !m_parallel) return;
    const auto generation = m_batch_generation;
    QPointer<InspectionRunner> guard(this);
    if (!m_stopping) {
        const int workerCount = static_cast<int>(m_workers.size());
        for (int slot = 0; slot < workerCount; ++slot) {
            if (m_workers[slot].index >= 0) continue;
            for (int index = 0; index < static_cast<int>(m_results.size()); ++index) {
                if (m_assigned[index]) continue;
                const auto members = m_target_groups[index];
                const auto target = m_results[index].target;
                for (const int member : members) m_assigned[member] = true;
                m_workers[slot].index = index;
                QPointer<InspectionRunner> worker = m_workers[slot].runner;
                const bool started = worker && worker->start({target});
                if (!guard || !currentBatch(generation)) return;
                if (!started) {
                    m_workers[slot].index = -1;
                    for (const int member : members) {
                        m_results[member].status = InspectionStatus::Failed;
                        m_results[member].notes = "无法启动巡检任务";
                    }
                    m_completed += static_cast<int>(members.size());
                    for (const int member : members) {
                        emit targetChanged(member);
                        if (!guard || !currentBatch(generation)) return;
                    }
                    emit progressChanged(m_completed, static_cast<int>(m_results.size()));
                    if (!guard || !currentBatch(generation)) return;
                }
                break;
            }
        }
    }
    const bool idle = std::none_of(m_workers.begin(), m_workers.end(), [](const WorkerSlot& slot) { return slot.index >= 0; });
    if (idle && (m_stopping || m_completed == static_cast<int>(m_results.size()))) finishParallelInspection();
}

void InspectionRunner::finishParallelInspection() {
    if (!m_running || !m_parallel) return;
    const auto generation = m_batch_generation;
    const bool stopped = m_stopping;
    std::vector<int> cancelled;
    for (int index = 0; index < static_cast<int>(m_results.size()); ++index) {
        if (m_assigned[index]) continue;
        auto& row = m_results[index];
        row.status = InspectionStatus::Cancelled; row.notes = "用户停止，未执行"; row.activity.clear();
        cancelled.push_back(index);
    }
    const auto workers = std::move(m_workers);
    m_workers.clear();
    m_parallel = false;
    QPointer<InspectionRunner> guard(this);
    for (const auto& slot : workers) {
        slot.runner->disconnect(this);
        slot.runner->deleteLater();
    }
    for (const int index : cancelled) {
        emit targetChanged(index);
        if (!guard || !currentBatch(generation)) return;
    }
    m_running = false;
    emit runningChanged(false);
    if (!guard || m_batch_generation != generation) return;
    emit finished(stopped);
}

void InspectionRunner::nextTarget() {
    if (m_stopping || m_index >= static_cast<int>(m_results.size())) {
        finishBatch();
        return;
    }
    while (m_index < static_cast<int>(m_results.size()) && m_assigned[m_index]) ++m_index;
    if (m_index >= static_cast<int>(m_results.size())) { finishBatch(); return; }
    m_connect_attempt = 0;
    for (const int member : m_target_groups[m_index]) m_assigned[member] = true;
    m_results[m_index].inspectedAt = QDateTime::currentDateTime();
    connectCurrent();
}

void InspectionRunner::connectCurrent() {
    const auto generation = m_batch_generation;
    QPointer<InspectionRunner> guard(this);
    if (!m_running || m_stopping) { if (m_running) finishBatch(); return; }
    auto& row = m_results[m_index];
    ++m_connect_attempt;
    row.status = InspectionStatus::Connecting;
    row.activity = m_connect_attempt == 1 ? QStringLiteral("连接中") : QString("重连中（%1/3）").arg(m_connect_attempt);
    emit targetChanged(m_index);
    if (!guard || !currentBatch(generation)) return;
    emit activityChanged(QString("正在连接 %1（第 %2 次）").arg(row.target.endpoint()).arg(m_connect_attempt));
    if (!guard || !currentBatch(generation)) return;
    if (m_stopping) { finishBatch(); return; }
    m_connection_attempted = true;
    runCommand({m_hdc->platform() == DevicePlatform::Android ? "connect" : "tconn", row.target.endpoint().toStdString()}, "",
        std::min(8000, m_command_timeout_ms), [this, generation, guard](CommandResult result) {
        if (m_stopping || commandFailed(result)) { connectionFailed(result, "连接失败"); return; }
        if (m_task == InspectionTask::Inspect) verifyConnection();
        else if (m_task == InspectionTask::InstallApplications) { m_application_index = 0; executeNextApplication(); }
        else queryApplications();
    });
}

void InspectionRunner::verifyConnection() {
    const auto generation = m_batch_generation;
    QPointer<InspectionRunner> guard(this);
    auto& row = m_results[m_index];
    row.activity = "验证连接";
    emit targetChanged(m_index);
    if (!guard || !currentBatch(generation)) return;
    emit activityChanged("正在验证设备连接 " + row.target.endpoint());
    if (!guard || !currentBatch(generation)) return;
    if (m_stopping) { connectionFailed({}, "连接探测已停止"); return; }
    runCommand({"shell", "echo", "__HC_INSPECTION_READY__"}, row.target.endpoint(), std::min(6000, m_command_timeout_ms),
        [this, generation, guard](CommandResult result) {
        const auto lines = QString::fromStdString(result.out).replace('\r', "").split('\n');
        if (m_stopping || commandFailed(result) || !lines.contains("__HC_INSPECTION_READY__")) {
            connectionFailed(result, "连接探测失败，未收到设备回执");
        } else {
            m_results[m_index].notes.clear();
            collectCurrent();
        }
    });
}

void InspectionRunner::connectionFailed(const CommandResult& result, const QString& stage) {
    auto& row = m_results[m_index];
    m_retry_after_disconnect = !m_stopping && m_task == InspectionTask::Inspect && m_connect_attempt < 3;
    row.status = m_stopping ? InspectionStatus::Cancelled :
        m_retry_after_disconnect ? InspectionStatus::Connecting : InspectionStatus::Failed;
    row.notes = m_stopping ? QStringLiteral("用户停止") : stage + "：" + commandDetail(result);
    if (!m_retry_after_disconnect && !m_stopping && m_task == InspectionTask::Inspect)
        appendNote(row, "已尝试 3 次连接");
    disconnectCurrent();
}

void InspectionRunner::collectCurrent() {
    const auto generation = m_batch_generation;
    QPointer<InspectionRunner> guard(this);
    auto& row = m_results[m_index];
    row.status = InspectionStatus::Collecting;
    row.activity = "采集中";
    emit targetChanged(m_index);
    if (!guard || !currentBatch(generation)) return;
    emit activityChanged("正在读取 " + row.target.endpoint());
    if (!guard || !currentBatch(generation)) return;
    if (m_stopping) {
        row.status = InspectionStatus::Cancelled; row.notes = "用户停止，未执行采集";
        disconnectCurrent();
        return;
    }
    runCommand({"shell", InspectionReport::collectionScript(row.target.platform).toStdString()}, row.target.endpoint(), m_command_timeout_ms,
               [this, generation, guard](CommandResult result) {
        auto& row = m_results[m_index];
        if (m_stopping) {
            row.status = InspectionStatus::Cancelled;
            row.notes = "用户停止";
        } else {
            const auto inspectedAt = row.inspectedAt;
            row = InspectionReport::parseSnapshot(row.target, QString::fromStdString(result.out));
            row.inspectedAt = inspectedAt;
            const CommandResult transport{result.exit_code, {}, result.err};
            if (commandFailed(transport)) {
                // Keep any readable values, but expose transport errors and truncation.
                if (row.status != InspectionStatus::Failed) row.status = InspectionStatus::Partial;
                appendNote(row, "读取失败：" + commandDetail(result));
            }
        }
        disconnectCurrent();
    });
}

void InspectionRunner::queryApplications() {
    const auto generation = m_batch_generation;
    QPointer<InspectionRunner> guard(this);
    auto& row = m_results[m_index];
    row.status = m_task == InspectionTask::UninstallApplications ? InspectionStatus::Uninstalling : InspectionStatus::Cleaning;
    row.activity = "查询应用";
    emit targetChanged(m_index);
    if (!guard || !currentBatch(generation)) return;
    emit activityChanged("正在查询已安装应用 " + row.target.endpoint());
    if (!guard || !currentBatch(generation)) return;
    if (m_stopping) { finishApplications(); return; }
    runCommand({"shell", "bm", "dump", "-a"}, row.target.endpoint(), m_command_timeout_ms, [this, generation, guard](CommandResult result) {
        auto& row = m_results[m_index];
        const CommandResult transport{result.exit_code, {}, result.err};
        static const QRegularExpression failedLine(
            R"((?im)^\s*(?:\[(?:Fail|E[0-9a-f]+)\]|error\b|failed\b|permission denied\b|[^\n]*\bbm\b[^\n]*(?:not found|inaccessible)))");
        if (m_stopping || commandFailed(transport) || failedLine.match(QString::fromStdString(result.out)).hasMatch()) {
            row.status = m_stopping ? InspectionStatus::Cancelled : InspectionStatus::Failed;
            row.notes = m_stopping ? "用户停止，未执行应用操作" : "查询应用失败：" + commandDetail(result);
            disconnectCurrent();
            return;
        }
        const auto installed = QString::fromStdString(result.out);
        for (auto& app : row.applications) {
            const QRegularExpression exactPackage("(?<![A-Za-z0-9_.])" + QRegularExpression::escape(app.package) + "(?![A-Za-z0-9_.])");
            if (!exactPackage.match(installed).hasMatch()) app.status = ApplicationCleanupStatus::NotInstalled;
        }
        m_application_index = 0;
        executeNextApplication();
    });
}

void InspectionRunner::executeNextApplication() {
    const auto generation = m_batch_generation;
    QPointer<InspectionRunner> guard(this);
    auto& row = m_results[m_index];
    if (m_stopping) { finishApplications(); return; }
    while (m_application_index < row.applications.size() &&
           row.applications[m_application_index].status != ApplicationCleanupStatus::Pending) ++m_application_index;
    if (m_application_index == row.applications.size()) { finishApplications(); return; }
    auto& app = row.applications[m_application_index];
    app.status = ApplicationCleanupStatus::Running;
    row.status = m_task == InspectionTask::InstallApplications ? InspectionStatus::Installing :
        m_task == InspectionTask::UninstallApplications ? InspectionStatus::Uninstalling : InspectionStatus::Cleaning;
    const auto action = InspectionReport::taskName(m_task);
    row.activity = action + "中";
    emit targetChanged(m_index);
    if (!guard || !currentBatch(generation)) return;
    emit activityChanged(QString("正在%1 %2 · %3").arg(action, row.target.endpoint(), app.package));
    if (!guard || !currentBatch(generation)) return;
    if (m_stopping) {
        app.status = ApplicationCleanupStatus::Cancelled; app.detail = "用户停止，未执行";
        finishApplications(); return;
    }
    if (m_task == InspectionTask::InstallApplications && row.target.platform == DevicePlatform::OpenHarmony &&
        !m_prepared_installations.contains(app.sourcePath)) {
        row.activity = "准备安装包";
        emit targetChanged(m_index);
        if (!guard || !currentBatch(generation)) return;
        prepareInstallation(app.sourcePath, [this, generation, guard](QString filename, QString error) {
            if (!guard || !currentBatch(generation)) return;
            auto& app = m_results[m_index].applications[m_application_index];
            if (m_stopping) {
                app.status = ApplicationCleanupStatus::Cancelled;
                app.detail = "用户停止，未开始安装";
                finishApplications(); return;
            }
            if (filename.isEmpty()) {
                app.status = ApplicationCleanupStatus::Failed; app.detail = error;
                emit targetChanged(m_index);
                if (!guard || !currentBatch(generation)) return;
                ++m_application_index;
            } else {
                m_prepared_installations.insert(app.sourcePath, filename);
                app.status = ApplicationCleanupStatus::Pending;
            }
            queueAction([this] { executeNextApplication(); });
        });
        return;
    }
    std::vector<std::string> command;
    if (m_task == InspectionTask::InstallApplications) {
        QString error;
        if (InspectionReport::installationFiles({app.sourcePath}, row.target.platform, &error).isEmpty()) {
            app.status = ApplicationCleanupStatus::Failed; app.detail = error;
            emit targetChanged(m_index);
            if (!guard || !currentBatch(generation)) return;
            ++m_application_index;
            queueAction([this] { executeNextApplication(); });
            return;
        }
        command = row.target.platform == DevicePlatform::Android ?
            std::vector<std::string>{"install", "-r", app.sourcePath.toStdString()} :
            std::vector<std::string>{"install", m_prepared_installations.value(app.sourcePath).toStdString()};
    } else if (m_task == InspectionTask::UninstallApplications) command = {"uninstall", app.package.toStdString()};
    else command = {"shell", "bm", "clean", "-d", "-n", app.package.toStdString()};
    runCommand(command, row.target.endpoint(),
        m_task == InspectionTask::InstallApplications ? m_installation_timeout_ms : m_command_timeout_ms, [this, generation, guard](CommandResult result) {
            auto& app = m_results[m_index].applications[m_application_index];
            auto checked = result;
            if (m_task == InspectionTask::InstallApplications) {
                auto output = QString::fromStdString(result.out);
                output.replace(app.sourcePath, "<package>");
                output.replace(QFileInfo(app.sourcePath).fileName(), "<package>");
                checked.out = output.toStdString();
            }
            const QString pattern = m_task == InspectionTask::InstallApplications ?
                (m_hdc->platform() == DevicePlatform::Android ? QStringLiteral(R"((?m)^\s*Success\s*$)") : QStringLiteral(R"((?m)(?:^|msg:)\s*install\s+bundle\s+successfully\.?\s*$)")) :
                m_task == InspectionTask::UninstallApplications ? QStringLiteral(R"((?m)(?:^|msg:)\s*uninstall\s+bundle\s+successfully\.?\s*$)") :
                QStringLiteral(R"(clean\s+bundle\s+data\s+files\s+successfully)");
            const QRegularExpression success(pattern, QRegularExpression::CaseInsensitiveOption);
            const bool failed = commandFailed(checked);
            if (m_stopping) {
                app.status = ApplicationCleanupStatus::Cancelled;
                app.detail = "已停止等待，设备端结果未确认";
            } else if (failed || !success.match(QString::fromStdString(checked.out)).hasMatch()) {
                app.status = ApplicationCleanupStatus::Failed;
                app.detail = commandDetail(result);
                if (m_task == InspectionTask::InstallApplications) {
                    auto detail = app.detail.toLower();
                    const auto message = detail.indexOf("msg:");
                    if (message >= 0) detail = detail.mid(message + 4);
                    if (detail.contains("device not") || detail.contains("device '") || detail.contains("no connected") || detail.contains("connect key"))
                        app.detail.prepend("设备地址未连接或授权已失效，请检查目标 IP、端口和 HDC 授权：");
                    else if (detail.contains("signature") || detail.contains("sign verification"))
                        app.detail.prepend("安装包签名校验失败：");
                    else if (detail.contains("path not") || detail.contains("path incorrect") || detail.contains("invalid path") ||
                             detail.contains("no such file") || detail.contains("file not found") || detail.contains("找不到"))
                        app.detail.prepend("安装包路径或传输失败，请确认文件未被移走及 HDC 可读取：");
                }
                if (app.detail.contains("超时")) app.detail += "（设备端结果未确认）";
                if (result.success() && !failed) app.detail = "未收到" + InspectionReport::taskName(m_task) + "成功确认：" + app.detail;
            } else {
                app.status = ApplicationCleanupStatus::Succeeded;
                app.detail = QString::fromStdString(result.out).trimmed().left(1024);
            }
            emit targetChanged(m_index);
            if (!guard || !currentBatch(generation)) return;
            ++m_application_index;
            queueAction([this] { executeNextApplication(); });
        });
}

void InspectionRunner::prepareInstallation(const QString& source, std::function<void(QString, QString)> callback) {
    const auto generation = m_batch_generation;
    const auto directory = m_install_directory;
    if (!directory || !directory->isValid()) { callback({}, "无法创建安装包临时目录"); return; }
    const auto filename = QString("package_%1.%2").arg(m_prepared_installations.size() + 1)
        .arg(QFileInfo(source).suffix().toLower());
    auto input = std::make_shared<QFile>(source);
    auto output = std::make_shared<QFile>(directory->filePath(filename));
    if (!input->open(QIODevice::ReadOnly)) { callback({}, "无法读取安装包：" + input->errorString()); return; }
    if (!output->open(QIODevice::WriteOnly | QIODevice::Truncate)) { callback({}, "无法准备安装包：" + output->errorString()); return; }
    // Copy in bounded event-loop slices so large packages remain cancellable.
    auto step = std::make_shared<std::function<void()>>();
    std::weak_ptr<std::function<void()>> weak = step;
    *step = [this, generation, directory, input, output, filename, callback = std::move(callback), weak] {
        if (!currentBatch(generation)) return;
        auto finish = [&](const QString& error) {
            input->close(); output->close();
            if (!error.isEmpty()) { output->remove(); callback({}, error); }
            else callback(filename, {});
        };
        if (m_stopping) { finish("用户停止，未开始安装"); return; }
        QElapsedTimer slice; slice.start();
        int blocks = 0;
        do {
            const auto block = input->read(1024 * 1024);
            if (block.isEmpty()) {
                if (input->error() != QFile::NoError) finish("安装包读取失败：" + input->errorString());
                else if (output->size() <= 0 || output->size() != input->size()) finish("安装包复制不完整，请重新选择文件");
                else if (!output->flush()) finish("安装包写入失败：" + output->errorString());
                else finish({});
                return;
            }
            if (output->write(block) != block.size()) { finish("安装包写入失败：" + output->errorString()); return; }
            ++blocks;
        } while (blocks < 4 && slice.elapsed() < 15);
        if (auto next = weak.lock()) QTimer::singleShot(0, this, [next] { (*next)(); });
    };
    QTimer::singleShot(0, this, [step] { (*step)(); });
}

void InspectionRunner::finishApplications() {
    const auto generation = m_batch_generation;
    QPointer<InspectionRunner> guard(this);
    auto& row = m_results[m_index];
    int succeeded = 0, failed = 0;
    for (auto& app : row.applications) {
        if (app.status == ApplicationCleanupStatus::Succeeded) ++succeeded;
        else if (app.status == ApplicationCleanupStatus::Failed) ++failed;
        else if (m_stopping && app.status == ApplicationCleanupStatus::Pending) {
            app.status = ApplicationCleanupStatus::Cancelled; app.detail = "用户停止，未执行";
        }
    }
    row.status = m_stopping ? InspectionStatus::Cancelled : failed ?
        (succeeded ? InspectionStatus::Partial : InspectionStatus::Failed) :
        succeeded ? InspectionStatus::Succeeded : InspectionStatus::Skipped;
    if (m_stopping) appendNote(row, "用户停止，已完成的操作不会撤销");
    emit targetChanged(m_index);
    if (!guard || !currentBatch(generation)) return;
    disconnectCurrent();
}

void InspectionRunner::disconnectCurrent() {
    const auto generation = m_batch_generation;
    QPointer<InspectionRunner> guard(this);
    m_disconnecting = true;
    m_results[m_index].activity = "断开中";
    emit targetChanged(m_index);
    if (!guard || !currentBatch(generation)) return;
    emit activityChanged("正在断开 " + m_results[m_index].target.endpoint());
    if (!guard || !currentBatch(generation)) return;
    const auto endpoint = m_results[m_index].target.endpoint().toStdString();
    runCommand(m_hdc->platform() == DevicePlatform::Android ? std::vector<std::string>{"disconnect", endpoint} :
               std::vector<std::string>{"tconn", endpoint, "-remove"}, "", std::min(5000, m_command_timeout_ms),
               [this, generation, guard](CommandResult result) {
        auto& row = m_results[m_index];
        if (commandFailed(result)) {
            appendNote(row, "断开失败：" + commandDetail(result));
            if (row.status == InspectionStatus::Succeeded) row.status = InspectionStatus::Partial;
        }
        m_connection_attempted = false;
        m_disconnecting = false;
        if (m_retry_after_disconnect && !m_stopping) {
            m_retry_after_disconnect = false;
            row.status = InspectionStatus::Connecting;
            row.activity = "等待重连";
            m_retry_generation = generation;
            m_retry_timer->start(m_retry_delay_ms);
            emit targetChanged(m_index);
            if (!guard || !currentBatch(generation)) return;
            emit activityChanged("稍后重试连接 " + row.target.endpoint());
            if (!guard || !currentBatch(generation)) return;
            return;
        }
        m_retry_after_disconnect = false;
        if (m_stopping && row.status == InspectionStatus::Connecting) {
            row.status = InspectionStatus::Cancelled; appendNote(row, "用户停止，未继续重连");
        }
        row.activity.clear();
        const auto members = m_target_groups[m_index];
        for (const int member : members) {
            if (member != m_index) {
                const auto target = m_results[member].target;
                m_results[member] = row;
                m_results[member].target = target;
            }
            emit targetChanged(member);
            if (!guard || !currentBatch(generation)) return;
        }
        m_completed += static_cast<int>(members.size());
        ++m_index;
        emit progressChanged(m_completed, static_cast<int>(m_results.size()));
        if (!guard || !currentBatch(generation)) return;
        queueAction([this] { nextTarget(); });
    });
}

void InspectionRunner::finishBatch() {
    if (!m_running) return;
    const auto generation = m_batch_generation;
    const bool stopped = m_stopping;
    QPointer<InspectionRunner> guard(this);
    m_retry_timer->stop();
    m_retry_after_disconnect = false;
    for (int i = m_index; i < static_cast<int>(m_results.size()); ++i) {
        const auto status = m_results[i].status;
        if (status == InspectionStatus::Succeeded || status == InspectionStatus::Partial || status == InspectionStatus::Failed ||
            status == InspectionStatus::Cancelled || status == InspectionStatus::Skipped) continue;
        m_results[i].status = InspectionStatus::Cancelled;
        m_results[i].activity.clear();
        m_results[i].notes = "用户停止，未执行";
        for (auto& app : m_results[i].applications) {
            app.status = ApplicationCleanupStatus::Cancelled; app.detail = "用户停止，未执行";
        }
        emit targetChanged(i);
        if (!guard || !currentBatch(generation)) return;
    }
    m_running = false;
    m_prepared_installations.clear();
    m_install_directory.reset();
    emit runningChanged(false);
    if (!guard || m_batch_generation != generation) return;
    emit finished(stopped);
}

void InspectionRunner::runCommand(const std::vector<std::string>& args, const QString& serial, int timeoutMs,
                                  std::function<void(CommandResult)> callback) {
    auto* process = new QProcess(this);
    m_process = process;
    const auto generation = m_batch_generation;
    m_callback = [this, generation, callback = std::move(callback)](CommandResult result) mutable {
        if (currentBatch(generation)) callback(std::move(result));
    };
    m_output.clear();
    m_errors.clear();
    m_command_error.clear();
    QStringList arguments;
    if (!serial.isEmpty()) arguments << (m_hdc->platform() == DevicePlatform::Android ? "-s" : "-t") << serial;
    for (const auto& arg : args) arguments << QString::fromStdString(arg);
    HdcClient::configureProcess(*process, m_hdc_path);
    if (m_install_directory && args.size() >= 1 && args[0] == "install")
        process->setWorkingDirectory(m_install_directory->path());
    auto* timeout = new QTimer(process);
    timeout->setSingleShot(true);
    connect(timeout, &QTimer::timeout, this, [this, process, timeoutMs] {
        if (m_process != process) return;
        m_command_error = QString("命令超时（%1 秒）").arg(timeoutMs / 1000.0, 0, 'g', 3);
        process->kill();
    });
    connect(process, &QProcess::readyReadStandardOutput, this, [this, process] { readOutput(process); });
    connect(process, &QProcess::readyReadStandardError, this, [this, process] { readOutput(process); });
    connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, process](int code, QProcess::ExitStatus status) {
        completeCommand(process, status == QProcess::NormalExit ? code : -1);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) completeCommand(process, -1, "无法启动设备调试工具：" + process->errorString());
    });
    timeout->start(timeoutMs);
    process->start(QString::fromStdString(m_hdc_path), arguments);
}

void InspectionRunner::readOutput(QProcess* process) {
    if (m_process != process) return;
    constexpr int limit = 2 * 1024 * 1024;
    const auto out = process->readAllStandardOutput();
    const auto err = process->readAllStandardError();
    if (m_output.size() + m_errors.size() + out.size() + err.size() > limit) {
        m_command_error = "设备调试工具返回内容超过 2 MiB";
        process->kill();
        return;
    }
    m_output += out;
    m_errors += err;
}

void InspectionRunner::completeCommand(QProcess* process, int exitCode, const QString& error) {
    if (m_process != process) return;
    readOutput(process);
    if (auto* timeout = process->findChild<QTimer*>()) timeout->stop();
    if (!error.isEmpty()) m_command_error = error;
    CommandResult result{m_command_error.isEmpty() ? exitCode : -1, QString::fromUtf8(m_output).toStdString(),
                         (QString::fromUtf8(m_errors) + "\n" + m_command_error).trimmed().toStdString()};
    m_process = nullptr;
    process->deleteLater();
    auto callback = std::exchange(m_callback, {});
    if (callback) callback(std::move(result));
}

} // namespace harmonycast
