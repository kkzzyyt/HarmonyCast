#pragma once

#include <QString>
#include <string>
#include <vector>

namespace harmonycast {

// Unknown commands require confirmation too; a list of dangerous words cannot
// reliably classify arbitrary shell expressions, wrappers or vendor tools.
class DeviceCommandSafety {
public:
    static bool isReadOnly(const std::vector<std::string>& arguments);
    static bool isExactPackage(const QString& package);
    static QString impact(const std::vector<std::string>& arguments);
};

} // namespace harmonycast
