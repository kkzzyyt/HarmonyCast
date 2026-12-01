#include "harmonycast/DeviceCommandSafety.h"

#include <QRegularExpression>
#include <QStringList>

namespace harmonycast {

bool DeviceCommandSafety::isExactPackage(const QString& package) {
    static const QRegularExpression pattern(QStringLiteral(R"(\A[A-Za-z_][A-Za-z0-9_]*(?:\.[A-Za-z_][A-Za-z0-9_]*)+\z)"));
    return pattern.match(package).hasMatch();
}

bool DeviceCommandSafety::isReadOnly(const std::vector<std::string>& arguments) {
    QStringList args;
    for (const auto& arg : arguments) args << QString::fromStdString(arg);
    if (args.isEmpty()) return false;
    if (args.front() != "shell") {
        return args == QStringList{"list", "targets"} || args == QStringList{"list", "targets", "-v"} ||
            args == QStringList{"devices"} || args == QStringList{"devices", "-l"} ||
            args == QStringList{"version"} || args == QStringList{"get-state"} ||
            args == QStringList{"get-serialno"} ||
            (args.size() == 4 && args.mid(0, 2) == QStringList{"file", "recv"}) ||
            (args.size() == 3 && args.front() == "pull");
    }
    const QString expression = args.mid(1).join(' ');
    // Permit only simple literal queries. Shell syntax, substitutions, redirects
    // and commands that cannot be confidently classified all need approval.
    static const QRegularExpression literal(QStringLiteral(R"(\A[A-Za-z0-9_./:=,@%+~ \t-]+\z)"));
    if (!literal.match(expression).hasMatch()) return false;
    args = expression.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
    if (args.isEmpty()) return false;
    const QString command = args.front();
    if (QStringList{"ls", "cat", "pwd", "id", "whoami", "uname", "uptime", "df", "du", "free", "ps", "pidof"}.contains(command)) return true;
    if (command == "date") return args.size() == 1 || (args.size() == 2 && args[1].startsWith('+'));
    if (command == "getprop") return args.size() <= 2;
    if (command == "param") return args == QStringList{"param", "dump"} ||
        (args.size() >= 2 && args.size() <= 3 && args[1] == "get");
    if (command == "bm") return args == QStringList{"bm", "dump", "-a"} ||
        (args.size() == 4 && args.mid(0, 3) == QStringList{"bm", "dump", "-n"} && isExactPackage(args[3]));
    if (command == "pm") return args == QStringList{"pm", "list", "packages"};
    if (command == "ifconfig") return args.size() == 1 || (args.size() == 2 &&
        QRegularExpression(QStringLiteral(R"(\A[A-Za-z][A-Za-z0-9_.:-]*\z)")).match(args[1]).hasMatch());
    if (command == "ip") return args == QStringList{"ip", "addr"} || args == QStringList{"ip", "address"} ||
        args == QStringList{"ip", "addr", "show"} || args == QStringList{"ip", "address", "show"} ||
        args == QStringList{"ip", "route"} || args == QStringList{"ip", "route", "show"} ||
        args == QStringList{"ip", "link", "show"};
    return false;
}

QString DeviceCommandSafety::impact(const std::vector<std::string>& arguments) {
    QStringList args;
    for (const auto& arg : arguments) args << QString::fromStdString(arg);
    const QString command = args.join(' ');
    if (QRegularExpression("\\b(reboot|poweroff|shutdown)\\b").match(command).hasMatch()) return "设备将重启或关机，当前业务会中断";
    if (command.contains("pm clear ") || (command.contains("bm clean ") &&
        QRegularExpression("(?:^|\\s)-d(?:\\s|$)").match(command).hasMatch()))
        return "将清除应用数据目录，包括本地配置和登录信息，已完成的清除无法撤销";
    if (command.contains("bm clean ")) return "将清除指定应用的缓存或数据，请核对清理参数和完整包名";
    if (QRegularExpression("\\buninstall\\b").match(command).hasMatch()) return "将卸载应用，应用数据可能一并删除，正在运行的业务会中断";
    if (QRegularExpression("\\binstall\\b").match(command).hasMatch()) return "将安装或覆盖应用，可能影响设备上的现有业务和应用数据";
    if (command.startsWith("file send ") || command.startsWith("push ")) return "将向设备写入文件，目标位置的同名文件可能被覆盖";
    if (command == "target mount" || command == "remount") return "将系统分区挂载为可写，后续操作可以修改系统文件";
    if (command.contains("force-stop")) return "将强制停止应用，正在运行的业务会中断";
    if (command.contains("watchdog", Qt::CaseInsensitive)) return "将改变硬件看门狗状态或计时，可能影响设备的故障复位保护";
    if (command.startsWith("tcpip ") || command == "root" || command == "unroot") return "将修改设备调试连接或权限，可能改变设备的访问范围并中断当前连接";
    return "此命令可能修改设备文件、配置或运行状态，请核对完整命令及目标设备";
}

} // namespace harmonycast
