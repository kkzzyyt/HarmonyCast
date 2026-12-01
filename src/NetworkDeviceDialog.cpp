#include "harmonycast/NetworkDeviceDialog.h"
#include "harmonycast/IconManager.h"
#include "harmonycast/DeviceInspection.h"

#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QMessageBox>
#include <QStandardPaths>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QDateTime>
#include <QSaveFile>
#include <QScrollBar>
#include <QHostAddress>
#include <QHash>
#include <QIntValidator>
#include <QSignalBlocker>
#include <QApplication>
#include <QClipboard>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QInputDialog>
#include <QJsonParseError>
#include <QPlainTextEdit>
#include <QSet>
#include <algorithm>
#include <stdexcept>

namespace harmonycast {

QString NetworkDeviceDialog::savedDevicesFilePath() {
    QString p = QDir::homePath() + "/Library/Application Support/HarmonyCast/saved_devices.json";
    if (!QStandardPaths::isTestModeEnabled() && QFile::exists(p)) {
        return p;
    }
    QString dir = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/HarmonyCast";
    QDir().mkpath(dir);
    return dir + "/saved_devices.json";
}

std::vector<SavedNetworkDevice> NetworkDeviceDialog::loadSavedDevices(QString* error) {
    if (error) error->clear();
    std::vector<SavedNetworkDevice> result;
    QFile file(savedDevicesFilePath());
    if (!file.open(QIODevice::ReadOnly)) {
        if (error && file.exists()) *error = "无法读取保存记录：" + file.errorString();
        return result;
    }

    QByteArray data = file.readAll();
    if (file.error() != QFile::NoError) {
        if (error) *error = "无法读取保存记录：" + file.errorString();
        return result;
    }

    QJsonParseError parseError;
    QJsonDocument doc = QJsonDocument::fromJson(data, &parseError);
    if (!doc.isArray()) {
        if (error) *error = "保存记录格式损坏，请先备份并检查 " + file.fileName();
        return result;
    }

    QJsonArray arr = doc.array();
    for (const auto& val : arr) {
        if (!val.isObject()) continue;
        QJsonObject obj = val.toObject();
        std::string ip = obj["ip"].toString().trimmed().toStdString();
        if (ip.empty()) continue;

        SavedNetworkDevice dev;
        const auto platform = obj.value("platform").toString();
        if (!platform.isEmpty() && platform != "android" && platform != "openharmony") continue;
        dev.platform = platform == "android" ? DevicePlatform::Android : DevicePlatform::OpenHarmony;
        dev.ip = ip;
        dev.name = obj["name"].toString().trimmed().toStdString();
        dev.port = obj.contains("port") ? obj["port"].toInt(defaultDevicePort(dev.platform)) : defaultDevicePort(dev.platform);
        if (dev.port <= 0 || dev.port > 65535) dev.port = defaultDevicePort(dev.platform);
        dev.updated_at = obj.value("updated_at").toVariant().toLongLong();
        result.push_back(dev);
    }
    return result;
}

namespace {

bool writeSavedDevices(const std::vector<SavedNetworkDevice>& devices, QString* error) {
    QJsonArray array;
    for (const auto& device : devices) {
        array.append(QJsonObject{{"ip", QString::fromStdString(device.ip)},
                                 {"name", QString::fromStdString(device.name)},
                                 {"port", device.port}, {"updated_at", static_cast<qint64>(device.updated_at)},
                                 {"platform", device.platform == DevicePlatform::Android ? "android" : "openharmony"}});
    }
    QSaveFile file(NetworkDeviceDialog::savedDevicesFilePath());
    const auto bytes = QJsonDocument(array).toJson(QJsonDocument::Indented);
    if (file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit()) return true;
    if (error) *error = "无法保存设备列表：" + file.errorString();
    return false;
}

std::pair<std::string, int> splitEndpoint(const std::string& raw, int defaultPort) {
    QString host = QString::fromStdString(raw).trimmed();
    int port = defaultPort > 0 && defaultPort <= 65535 ? defaultPort : 8710;
    const int colon = host.lastIndexOf(':');
    if (colon > 0) {
        bool ok = false;
        const int parsed = host.mid(colon + 1).toInt(&ok);
        if (!ok || parsed <= 0 || parsed > 65535 || host.left(colon).contains(':')) return {};
        port = parsed;
        host = host.left(colon).trimmed();
    }
    return {host.toStdString(), port};
}

} // namespace

bool NetworkDeviceDialog::saveDevice(const std::string& raw_ip, const std::string& name, int default_port, DevicePlatform platform, QString* error) {
    if (isAndroidDevice(raw_ip)) platform = DevicePlatform::Android;
    const auto [ip, port] = splitEndpoint(deviceSerial(raw_ip), default_port > 0 ? default_port : defaultDevicePort(platform));
    SavedNetworkDevice saved;
    saved.platform = platform;
    saved.ip = ip;
    saved.port = port;
    saved.name = name;
    return saveDevices({saved}, error);
}

bool NetworkDeviceDialog::saveDevices(const std::vector<SavedNetworkDevice>& additions, QString* error) {
    if (error) error->clear();
    QString readError;
    auto devices = loadSavedDevices(&readError);
    if (!readError.isEmpty()) { if (error) *error = readError; return false; }
    std::vector<SavedNetworkDevice> incoming;
    QSet<QString> endpoints;
    QHash<QString, std::string> names;
    for (const auto& saved : devices) {
        const auto endpoint = QString::fromStdString(deviceId(saved.platform, saved.ip + ':' + std::to_string(saved.port)));
        if (!names.contains(endpoint)) names.insert(endpoint, saved.name);
    }
    for (auto saved : additions) {
        const QString host = QString::fromStdString(saved.ip).trimmed();
        const auto parsed = InspectionReport::parseTargets(
            host + ':' + QString::number(saved.port), saved.platform);
        if (!parsed.errors.isEmpty() || parsed.targets.size() != 1 ||
            parsed.targets.front().ip != host || parsed.targets.front().port != saved.port) {
            if (error) *error = "请输入有效的 IPv4 地址和 1–65535 端口";
            return false;
        }
        saved.ip = parsed.targets.front().ip.toStdString();
        const QString endpoint = QString::fromStdString(deviceId(saved.platform, parsed.targets.front().endpoint().toStdString()));
        if (endpoints.contains(endpoint)) continue;
        endpoints.insert(endpoint);
        saved.name = QString::fromStdString(saved.name).trimmed().toStdString();
        if (saved.name.empty()) saved.name = names.value(endpoint);
        saved.updated_at = QDateTime::currentSecsSinceEpoch();
        incoming.push_back(std::move(saved));
    }
    devices.erase(std::remove_if(devices.begin(), devices.end(), [&](const auto& saved) {
        return endpoints.contains(QString::fromStdString(deviceId(saved.platform, saved.ip + ':' + std::to_string(saved.port))));
    }), devices.end());
    incoming.insert(incoming.end(), devices.begin(), devices.end());
    return writeSavedDevices(incoming, error);
}

bool NetworkDeviceDialog::deleteSavedDevice(const std::string& raw_ip, QString* error) {
    if (error) error->clear();
    const auto platform = isAndroidDevice(raw_ip) ? DevicePlatform::Android : DevicePlatform::OpenHarmony;
    const auto serial = deviceSerial(raw_ip);
    const auto [ip, port] = splitEndpoint(serial, defaultDevicePort(platform));
    if (ip.empty()) { if (error) *error = "无效的设备地址"; return false; }
    const bool exactEndpoint = serial.find(':') != std::string::npos;
    QString readError;
    auto devices = loadSavedDevices(&readError);
    if (!readError.isEmpty()) { if (error) *error = readError; return false; }
    devices.erase(std::remove_if(devices.begin(), devices.end(), [&](const SavedNetworkDevice& saved) {
        return saved.platform == platform && saved.ip == ip && (!exactEndpoint || saved.port == port);
    }), devices.end());
    return writeSavedDevices(devices, error);
}

bool NetworkDeviceDialog::deleteSavedDevices(const std::vector<std::string>& endpoints, QString* error) {
    if (error) error->clear();
    QString readError;
    auto devices = loadSavedDevices(&readError);
    if (!readError.isEmpty()) { if (error) *error = readError; return false; }
    QSet<QString> selected;
    for (const auto& endpoint : endpoints) selected.insert(QString::fromStdString(endpoint));
    devices.erase(std::remove_if(devices.begin(), devices.end(), [&](const auto& device) {
        return selected.contains(QString::fromStdString(deviceId(device.platform, device.ip + ':' + std::to_string(device.port))));
    }), devices.end());
    return writeSavedDevices(devices, error);
}

bool NetworkDeviceDialog::renameSavedDevice(const std::string& endpoint, const std::string& name, QString* error) {
    if (error) error->clear();
    QString readError;
    auto devices = loadSavedDevices(&readError);
    if (!readError.isEmpty()) { if (error) *error = readError; return false; }
    for (auto& device : devices) {
        if (deviceId(device.platform, device.ip + ':' + std::to_string(device.port)) != endpoint) continue;
        device.name = QString::fromStdString(name).trimmed().toStdString();
        device.updated_at = QDateTime::currentSecsSinceEpoch();
        return writeSavedDevices(devices, error);
    }
    return saveDevice(endpoint, name, 0, DevicePlatform::OpenHarmony, error);
}

NetworkDeviceDialog::NetworkDeviceDialog(
    QWidget* parent,
    std::shared_ptr<DeviceClient> hdc,
    const std::vector<std::string>& connected_targets,
    const std::string& current_target,
    std::shared_ptr<AdbClient> adb
)
    : QDialog(parent)
    , m_hdc(std::move(hdc))
    , m_adb(std::move(adb))
    , m_current_target(current_target)
{
    for (const auto& target : connected_targets) {
        const auto parsed = isAndroidDevice(target) ? AdbClient::parseDeviceList(deviceSerial(target) + " device") :
            HdcClient::parseDeviceList(target + " TCP Connected");
        if (!parsed.empty()) m_live_devices.push_back(parsed.front());
    }
    setWindowTitle("设备中心");
    setMinimumSize(600, 520);
    resize(800, 624);
    initUi();
    refreshData();
}

void NetworkDeviceDialog::initUi() {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(16, 16, 16, 16);
    layout->setSpacing(12);

    auto* hdr_layout = new QVBoxLayout();
    hdr_layout->setSpacing(8);

    auto* hdr_top = new QHBoxLayout();
    hdr_top->addWidget(IconManager::label("设备中心", "CardTitle"));
    hdr_top->addStretch();
    auto* refresh = IconManager::button("刷新", "", "refresh");
    refresh->setFixedHeight(32);
    connect(refresh, &QPushButton::clicked, this, [this] { refreshData(); emit refreshRequested(); });
    hdr_top->addWidget(refresh);
    hdr_layout->addLayout(hdr_top);

    m_target_status_label = IconManager::label("默认端口 8710 · 双击切换设备", "Muted", true);
    hdr_layout->addWidget(m_target_status_label);
    layout->addLayout(hdr_layout);

    m_search = new QLineEdit(this);
    m_search->setObjectName("DeviceHubSearch");
    m_search->setPlaceholderText("搜索 IP、端口、名称或状态");
    m_search->setClearButtonEnabled(true);
    m_search->setFixedHeight(32);
    m_search->addAction(IconManager::getIcon("search"), QLineEdit::LeadingPosition);
    connect(m_search, &QLineEdit::textChanged, this, &NetworkDeviceDialog::filterDevices);
    connect(m_search, &QLineEdit::returnPressed, this, [this] {
        const int current = m_table->currentRow();
        if (current >= 0 && !m_table->isRowHidden(current) && m_table->selectionModel()->isRowSelected(current, {})) {
            onTableDoubleClicked(current, 0);
            return;
        }
        for (int row = 0; row < m_table->rowCount(); ++row) {
            if (!m_table->isRowHidden(row) && row < static_cast<int>(m_displayed_devices.size())) {
                onTableDoubleClicked(row, 0);
                return;
            }
        }
    });
    layout->addWidget(m_search);

    auto* listActions = new QHBoxLayout;
    listActions->setSpacing(8);
    auto* add = IconManager::button("批量添加");
    add->setObjectName("DeviceHubAddMany");
    connect(add, &QPushButton::clicked, this, &NetworkDeviceDialog::addMany);
    listActions->addWidget(add);
    m_copy_button = IconManager::button("复制地址", "DeviceHubCopy", "copy");
    m_copy_button->setToolTip("复制选中设备的地址，网络设备包含端口");
    connect(m_copy_button, &QPushButton::clicked, this, [this] {
        QStringList addresses;
        for (int row : selectedRows()) addresses << QString::fromStdString(m_displayed_devices[row].device.serial);
        if (!addresses.isEmpty()) QApplication::clipboard()->setText(addresses.join('\n'));
    });
    listActions->addWidget(m_copy_button);
    m_rename_button = IconManager::button("编辑备注", "DeviceHubRename");
    connect(m_rename_button, &QPushButton::clicked, this, &NetworkDeviceDialog::renameSelected);
    listActions->addWidget(m_rename_button);
    m_delete_button = IconManager::button("删除选中", "DeviceHubDeleteSelected");
    m_delete_button->setToolTip("仅删除选中的保存记录，保留在线连接");
    connect(m_delete_button, &QPushButton::clicked, this, [this] {
        std::vector<std::string> endpoints;
        for (int row : selectedRows()) {
            if (m_displayed_devices[row].saved) endpoints.push_back(m_displayed_devices[row].device.id());
        }
        deleteTargets(endpoints);
    });
    listActions->addWidget(m_delete_button);
    for (int i = 0; i < listActions->count(); ++i) listActions->itemAt(i)->widget()->setFixedHeight(32);
    listActions->addStretch();
    m_selection_label = IconManager::label("", "Muted");
    listActions->addWidget(m_selection_label);
    layout->addLayout(listActions);

    m_table = new QTableWidget(this);
    m_table->setObjectName("DeviceHubTable");
    IconManager::setupScrollArea(m_table);
    m_table->setColumnCount(4);
    m_table->setHorizontalHeaderLabels({"设备 / IP", "端口", "状态", "操作"});
    auto* header = m_table->horizontalHeader();
    header->setSectionResizeMode(0, QHeaderView::Stretch);
    header->setSectionResizeMode(1, QHeaderView::Interactive);
    header->setSectionResizeMode(2, QHeaderView::Interactive);
    header->setSectionResizeMode(3, QHeaderView::Interactive);
    header->setDefaultAlignment(Qt::AlignCenter);
    m_table->setColumnWidth(1, 85);
    m_table->setColumnWidth(2, 105);
    m_table->setColumnWidth(3, 140);
    m_table->verticalHeader()->setVisible(false);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setShowGrid(false);
    m_table->setAlternatingRowColors(true);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_table->setToolTip("按住 Ctrl / ⌘ 多选，Shift 连选；双击连接或切换设备");
    connect(m_table, &QTableWidget::itemSelectionChanged, this, &NetworkDeviceDialog::updateSelectionActions);
    connect(m_table, &QTableWidget::cellDoubleClicked, this, &NetworkDeviceDialog::onTableDoubleClicked);
    layout->addWidget(m_table, 1);

    auto* card = new QFrame(this);
    card->setObjectName("InfoCard");
    auto* card_layout = new QVBoxLayout(card);
    card_layout->setContentsMargins(12, 12, 12, 12);
    card_layout->setSpacing(8);
    card_layout->addWidget(IconManager::label("添加或连接设备", "Section"));

    auto* input_row = new QHBoxLayout();
    input_row->setSpacing(8);

    m_platform = new QComboBox(this);
    m_platform->setObjectName("DeviceHubPlatform");
    m_platform->addItem("鸿蒙", int(DevicePlatform::OpenHarmony));
    m_platform->addItem("Android", int(DevicePlatform::Android));
    m_platform->setFixedSize(104, 32);
    IconManager::setupComboBoxPopup(m_platform, 120);
    input_row->addWidget(m_platform);

    m_ip_input = new QLineEdit();
    m_ip_input->setObjectName("DeviceHubAddress");
    m_ip_input->setPlaceholderText("设备 IP 地址，例如 10.10.220.41");
    m_ip_input->setFixedHeight(32);
    connect(m_ip_input, &QLineEdit::returnPressed, this, &NetworkDeviceDialog::onConnectAndSave);
    input_row->addWidget(m_ip_input, 1);

    input_row->addWidget(IconManager::label(":", "Muted"));

    m_port_input = new QLineEdit("8710");
    m_port_input->setObjectName("DeviceHubPort");
    m_port_input->setValidator(new QIntValidator(1, 65535, m_port_input));
    m_port_input->setPlaceholderText("8710");
    m_port_input->setFixedWidth(68);
    m_port_input->setFixedHeight(32);
    m_port_input->setAlignment(Qt::AlignCenter);
    m_port_input->setToolTip("连接端口 (默认 8710，支持自定义修改)");
    connect(m_port_input, &QLineEdit::returnPressed, this, &NetworkDeviceDialog::onConnectAndSave);
    input_row->addWidget(m_port_input);
    connect(m_platform, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] {
        const int port = defaultDevicePort(DevicePlatform(m_platform->currentData().toInt()));
        if (m_port_input->text() == "8710" || m_port_input->text() == "5555" || m_port_input->text().isEmpty())
            m_port_input->setText(QString::number(port));
        m_port_input->setPlaceholderText(QString::number(port));
        m_port_input->setToolTip(QString("连接端口，默认 %1").arg(port));
        filterDevices(m_search->text());
    });
    if (isAndroidDevice(m_current_target)) m_platform->setCurrentIndex(1);
    card_layout->addLayout(input_row);

    auto* saveRow = new QHBoxLayout;
    saveRow->setSpacing(8);
    m_name_input = new QLineEdit;
    m_name_input->setObjectName("DeviceHubName");
    m_name_input->setMaxLength(160);
    m_name_input->setPlaceholderText("备注（可选），例如 三楼护士站");
    m_name_input->setFixedHeight(32);
    connect(m_name_input, &QLineEdit::returnPressed, this, &NetworkDeviceDialog::onConnectAndSave);
    saveRow->addWidget(m_name_input, 1);

    m_btn_disconnect_input = IconManager::button("断开", "Danger", "disconnect");
    m_btn_disconnect_input->setToolTip("断开目标设备的网络调试连接");
    connect(m_btn_disconnect_input, &QPushButton::clicked, this, &NetworkDeviceDialog::onDisconnectInput);
    m_btn_disconnect_input->setFixedHeight(32);
    saveRow->addWidget(m_btn_disconnect_input);

    auto* save = IconManager::button("仅保存", "DeviceHubSave");
    save->setFixedHeight(32);
    save->setToolTip("保存 IP 和备注，稍后再连接");
    connect(save, &QPushButton::clicked, this, &NetworkDeviceDialog::onSaveOnly);
    saveRow->addWidget(save);

    m_btn_connect = IconManager::button("连接", "Primary", "connect");
    m_btn_connect->setToolTip("连接该设备并自动存入列表");
    connect(m_btn_connect, &QPushButton::clicked, this, &NetworkDeviceDialog::onConnectAndSave);
    m_btn_connect->setFixedHeight(32);
    saveRow->addWidget(m_btn_connect);

    card_layout->addLayout(saveRow);

    m_error_label = IconManager::label("", "Muted");
    m_error_label->setObjectName("DeviceHubFeedback");
    m_error_label->setWordWrap(true);
    m_error_label->setStyleSheet("color: #be4251; font-size: 12px;");
    card_layout->addWidget(m_error_label);

    layout->addWidget(card);
    for (auto* button : findChildren<QPushButton*>()) button->setAutoDefault(false);
}

std::pair<std::string, int> NetworkDeviceDialog::parseInputEndpoint() {
    const QString raw = m_ip_input->text().trimmed();
    if (raw.isEmpty()) throw std::runtime_error("请输入设备 IP 地址");
    QString host = raw;
    QString portText = m_port_input->text().trimmed();
    const int colon = raw.lastIndexOf(':');
    if (colon >= 0) {
        host = raw.left(colon).trimmed();
        portText = raw.mid(colon + 1).trimmed();
    }
    QHostAddress address;
    if (!address.setAddress(host) || address.protocol() != QAbstractSocket::IPv4Protocol)
        throw std::runtime_error("请输入有效的 IPv4 地址");
    bool valid = false;
    const int port = portText.toInt(&valid);
    if (!valid || port < 1 || port > 65535) throw std::runtime_error("端口必须为 1–65535");
    return {address.toString().toStdString(), port};
}

void NetworkDeviceDialog::setDevices(const std::vector<Device>& devices, const std::string& current_target) {
    m_live_devices = devices;
    m_current_target = current_target;
    refreshData();
}

void NetworkDeviceDialog::refreshData() {
    auto entries = DeviceCatalog::merge(m_live_devices, loadSavedDevices());
    if (entries == m_displayed_devices) { filterDevices(m_search->text()); return; }
    QSet<QString> selected;
    for (int row : selectedRows()) selected.insert(m_table->item(row, 0)->data(Qt::UserRole).toString());
    QString current;
    if (const auto* item = m_table->item(m_table->currentRow(), 0)) current = item->data(Qt::UserRole).toString();
    if (m_table->rowCount() == 0 && selected.isEmpty() && !m_current_target.empty()) {
        current = QString::fromStdString(m_current_target);
        selected.insert(current);
    }
    const int oldScroll = m_table->verticalScrollBar()->value();
    m_displayed_devices = std::move(entries);
    const QSignalBlocker blocker(m_table);
    m_table->setUpdatesEnabled(false);
    m_table->clearSpans();
    m_table->clearContents();
    m_table->setRowCount(static_cast<int>(m_displayed_devices.size()));
    for (int row = 0; row < static_cast<int>(m_displayed_devices.size()); ++row) {
        const auto& entry = m_displayed_devices[row];
        const auto& device = entry.device;
        const auto endpoint = device.id();
        const QString serial = QString::fromStdString(device.serial);
        const bool connected = device.state == DeviceState::Connected;
        QString display = device.is_network ? QString::fromStdString(device.ip) : "USB: " + serial;
        if (!entry.name.isEmpty() && entry.name != display && entry.name != serial) display += "\n" + entry.name;
        if (device.platform == DevicePlatform::Android) display = "Android · " + display;
        auto* address = new QTableWidgetItem(display);
        address->setData(Qt::UserRole, QString::fromStdString(endpoint));
        address->setData(Qt::UserRole + 1, entry.searchText());
        address->setToolTip(entry.label());
        m_table->setItem(row, 0, address);
        auto* port = new QTableWidgetItem(device.is_network ? QString::number(device.port) : QString{});
        port->setTextAlignment(Qt::AlignCenter);
        m_table->setItem(row, 1, port);
        auto* state = new QTableWidgetItem(entry.stateText());
        state->setTextAlignment(Qt::AlignCenter);
        state->setForeground(QColor(device.state == DeviceState::Unauthorized ? "#a25a60" : connected ? "#4b6585" : "#617087"));
        m_table->setItem(row, 2, state);
        auto* actions = new QWidget();
        auto* actionLayout = new QHBoxLayout(actions);
        actionLayout->setContentsMargins(4, 0, 4, 0);
        actionLayout->setSpacing(8);
        actionLayout->setAlignment(Qt::AlignCenter);
        if (connected) {
            auto* select = IconManager::iconButton("mirror", "切换至 " + serial, "IconBtnPrimary", 32, 28);
            connect(select, &QPushButton::clicked, this, [this, endpoint] { selectTarget(endpoint); });
            actionLayout->addWidget(select);
        } else if (device.is_network) {
            auto* connectButton = IconManager::iconButton("connect", "连接 " + serial, "IconBtnPrimary", 32, 28);
            connect(connectButton, &QPushButton::clicked, this, [this, endpoint] { connectTarget(endpoint); });
            actionLayout->addWidget(connectButton);
        }
        if (device.is_network && (connected || device.state == DeviceState::Offline || device.state == DeviceState::Unauthorized)) {
            auto* disconnectButton = IconManager::iconButton("disconnect", "断开 " + serial, "IconBtnDanger", 32, 28);
            connect(disconnectButton, &QPushButton::clicked, this, [this, endpoint] { disconnectTarget(endpoint); });
            actionLayout->addWidget(disconnectButton);
        }
        if (entry.saved) {
            auto* remove = IconManager::iconButton("delete", "删除保存记录 " + serial, "IconBtnMuted", 32, 28);
            connect(remove, &QPushButton::clicked, this, [this, endpoint] { deleteTarget(endpoint); });
            actionLayout->addWidget(remove);
        }
        m_table->setCellWidget(row, 3, actions);
        for (auto* button : actions->findChildren<QPushButton*>()) button->setAutoDefault(false);
        m_table->setRowHeight(row, 48);
        if (selected.contains(QString::fromStdString(endpoint)))
            m_table->selectionModel()->select(m_table->model()->index(row, 0), QItemSelectionModel::Select | QItemSelectionModel::Rows);
        if (QString::fromStdString(endpoint) == current)
            m_table->selectionModel()->setCurrentIndex(m_table->model()->index(row, 0), QItemSelectionModel::NoUpdate);
    }
    filterDevices(m_search->text());
    m_table->verticalScrollBar()->setValue(oldScroll);
    m_table->setUpdatesEnabled(true);
}

void NetworkDeviceDialog::filterDevices(const QString& query) {
    const QSignalBlocker blocker(m_table);
    int matched = 0, connected = 0;
    for (int row = 0; row < static_cast<int>(m_displayed_devices.size()); ++row) {
        const auto& entry = m_displayed_devices[row];
        const bool visible = DeviceCatalog::matchesSearchText(entry.searchText(), query);
        m_table->setRowHidden(row, !visible);
        if (!visible) m_table->selectionModel()->select(m_table->model()->index(row, 0),
            QItemSelectionModel::Deselect | QItemSelectionModel::Rows);
        if (visible) ++matched;
        if (entry.device.state == DeviceState::Connected) ++connected;
    }
    m_target_status_label->setText(QString("匹配 %1 / %2 台 · 已连接 %3 台 · 默认端口 %4")
        .arg(matched).arg(m_displayed_devices.size()).arg(connected)
        .arg(m_platform ? defaultDevicePort(DevicePlatform(m_platform->currentData().toInt())) : 8710));
    m_target_status_label->setToolTip(m_displayed_devices.empty() ? "暂无设备，请在下方输入 IP 连接" :
        matched == 0 ? "没有匹配的设备" : "按 IP、端口、名称和状态匹配；双击或搜索后按回车切换");
    updateSelectionActions();
}

void NetworkDeviceDialog::selectTarget(const std::string& endpoint) {
    accept();
    if (m_on_select) {
        m_on_select(endpoint);
    } else if (m_on_connect) {
        m_on_connect(endpoint);
    }
}

void NetworkDeviceDialog::connectTarget(const std::string& endpoint) {
    accept();
    if (m_on_connect) {
        m_on_connect(endpoint);
    }
}

void NetworkDeviceDialog::onTableDoubleClicked(int row, int column) {
    Q_UNUSED(column);
    if (row < 0 || row >= static_cast<int>(m_displayed_devices.size())) {
        return;
    }
    const auto& device = m_displayed_devices[row].device;
    if (device.state == DeviceState::Connected) selectTarget(device.id());
    else if (device.is_network) connectTarget(device.id());
}

void NetworkDeviceDialog::onConnectAndSave() {
    if (!saveInput()) return;
    const auto [ip, port] = parseInputEndpoint();
    connectTarget(deviceId(DevicePlatform(m_platform->currentData().toInt()), ip + ':' + std::to_string(port)));
}

void NetworkDeviceDialog::onSaveOnly() {
    if (saveInput()) showFeedback("已保存，可从列表中选择后连接");
}

bool NetworkDeviceDialog::saveInput() {
    try {
        auto [clean_ip, port] = parseInputEndpoint();
        const auto platform = DevicePlatform(m_platform->currentData().toInt());
        QString error;
        if (!saveDevice(clean_ip, m_name_input->text().toStdString(), port, platform, &error)) {
            showFeedback(error, true);
            return false;
        }
        refreshData();
        emit devicesChanged();
        showFeedback({});
        return true;
    } catch (const std::exception& e) {
        showFeedback(QString::fromUtf8(e.what()), true);
        return false;
    }
}

void NetworkDeviceDialog::onDisconnectInput() {
    try {
        auto [clean_ip, port] = parseInputEndpoint();
        std::string ep = deviceId(DevicePlatform(m_platform->currentData().toInt()), clean_ip + ":" + std::to_string(port));
        disconnectTarget(ep);
    } catch (const std::exception& e) {
        m_error_label->setStyleSheet("color: #be4251; font-size: 12px;");
        m_error_label->setText(QString::fromUtf8(e.what()));
    }
}

void NetworkDeviceDialog::deleteTarget(const std::string& endpoint) {
    deleteTargets({endpoint});
}

void NetworkDeviceDialog::deleteTargets(const std::vector<std::string>& endpoints) {
    if (endpoints.empty()) return;
    const QString subject = endpoints.size() == 1 ? QString::fromStdString(endpoints.front()) :
        QString("选中的 %1 条").arg(endpoints.size());
    const auto reply = QMessageBox::question(this, "删除保存记录",
        QString("删除 %1 的保存记录？\n仍在线的设备会继续显示，断开后不再保留。").arg(subject),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (reply != QMessageBox::Yes) return;
    QString error;
    if (!deleteSavedDevices(endpoints, &error)) { showFeedback(error, true); return; }
    showFeedback(QString("已删除 %1 条保存记录").arg(endpoints.size()));
    refreshData();
    emit devicesChanged();
}

std::vector<int> NetworkDeviceDialog::selectedRows() const {
    std::vector<int> rows;
    for (const auto& index : m_table->selectionModel()->selectedRows()) {
        if (!m_table->isRowHidden(index.row()) && index.row() < static_cast<int>(m_displayed_devices.size()))
            rows.push_back(index.row());
    }
    std::sort(rows.begin(), rows.end());
    return rows;
}

void NetworkDeviceDialog::updateSelectionActions() {
    const auto rows = selectedRows();
    m_copy_button->setEnabled(!rows.empty());
    m_rename_button->setEnabled(rows.size() == 1 && m_displayed_devices[rows.front()].device.is_network);
    m_delete_button->setEnabled(std::any_of(rows.begin(), rows.end(), [this](int row) { return m_displayed_devices[row].saved; }));
    m_selection_label->setText(QString("已选 %1 台").arg(rows.size()));
}

void NetworkDeviceDialog::showFeedback(const QString& message, bool error) {
    m_error_label->setStyleSheet(QString("color: %1; font-size: 12px;").arg(error ? "#be4251" : "#4b6585"));
    m_error_label->setTextFormat(Qt::PlainText);
    m_error_label->setText(message);
}

void NetworkDeviceDialog::renameSelected() {
    const auto rows = selectedRows();
    if (rows.size() != 1 || !m_displayed_devices[rows.front()].device.is_network) return;
    const auto entry = m_displayed_devices[rows.front()];
    QInputDialog dialog(this);
    dialog.setObjectName("DeviceHubRenameDialog");
    dialog.setWindowTitle("编辑备注");
    dialog.setLabelText(QString::fromStdString(entry.device.serial));
    QString name;
    for (const auto& saved : loadSavedDevices()) {
        if (deviceId(saved.platform, saved.ip + ':' + std::to_string(saved.port)) == entry.device.id()) {
            name = QString::fromStdString(saved.name);
            break;
        }
    }
    dialog.setTextValue(name);
    dialog.setOkButtonText("保存");
    dialog.setCancelButtonText("取消");
    if (dialog.exec() != QDialog::Accepted) return;
    QString error;
    if (!renameSavedDevice(entry.device.id(), dialog.textValue().toStdString(), &error)) { showFeedback(error, true); return; }
    refreshData();
    emit devicesChanged();
    showFeedback("备注已更新");
}

void NetworkDeviceDialog::addMany() {
    const auto platform = DevicePlatform(m_platform->currentData().toInt());
    QDialog dialog(this);
    dialog.setObjectName("DeviceHubBatchDialog");
    dialog.setWindowTitle("批量添加 IP");
    dialog.resize(480, 400);
    auto* layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(16, 16, 16, 16);
    layout->setSpacing(12);
    layout->addWidget(IconManager::label(QString("%1 · 默认端口 %2 · 相同 IP 和端口自动去重")
        .arg(platform == DevicePlatform::Android ? "Android" : "鸿蒙").arg(defaultDevicePort(platform)), "Muted", true));
    auto* input = new QPlainTextEdit(&dialog);
    input->setObjectName("DeviceHubBatchTargets");
    input->setPlaceholderText("192.168.1.10\n192.168.1.11:9000\n# 支持空格、逗号和换行分隔");
    input->setLineWrapMode(QPlainTextEdit::NoWrap);
    layout->addWidget(input, 1);
    auto* feedback = IconManager::label("粘贴 IP 列表，或从 TXT 文件读取", "Muted", true);
    feedback->setTextFormat(Qt::PlainText);
    layout->addWidget(feedback);
    auto* actions = new QHBoxLayout;
    auto* fromFile = IconManager::button("读取 TXT");
    fromFile->setAutoDefault(false);
    actions->addWidget(fromFile);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, &dialog);
    buttons->button(QDialogButtonBox::Save)->setText("保存到列表");
    buttons->button(QDialogButtonBox::Save)->setEnabled(false);
    buttons->button(QDialogButtonBox::Cancel)->setText("取消");
    actions->addWidget(buttons, 1);
    layout->addLayout(actions);
    auto parse = [input, platform] {
        InspectionImport result;
        if (input->toPlainText().toUtf8().size() > InspectionReport::MaxImportBytes) result.errors << "IP 列表不能超过 1 MiB";
        else result = InspectionReport::parseTargets(input->toPlainText(), platform);
        return result;
    };
    connect(input, &QPlainTextEdit::textChanged, &dialog, [=] {
        const auto parsed = parse();
        buttons->button(QDialogButtonBox::Save)->setEnabled(!parsed.targets.empty() && parsed.errors.isEmpty());
        feedback->setText(QString("有效 %1 台 · 重复 %2 · 无效 %3").arg(parsed.targets.size()).arg(parsed.duplicates).arg(parsed.errors.size()) +
            (parsed.errors.isEmpty() ? QString{} : '\n' + parsed.errors.mid(0, 3).join('\n')));
    });
    connect(fromFile, &QPushButton::clicked, &dialog, [&] {
        const auto path = QFileDialog::getOpenFileName(&dialog, "读取 IP 列表", {}, "IP 列表 (*.txt)");
        if (path.isEmpty()) return;
        QString error;
        const auto text = InspectionReport::readTargetFile(path, &error);
        if (text) input->setPlainText(*text);
        else feedback->setText(error);
    });
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        const auto parsed = parse();
        if (parsed.targets.empty() || !parsed.errors.isEmpty()) return;
        std::vector<SavedNetworkDevice> devices;
        for (const auto& target : parsed.targets) {
            SavedNetworkDevice saved;
            saved.ip = target.ip.toStdString(); saved.port = target.port; saved.platform = platform;
            devices.push_back(std::move(saved));
        }
        QString error;
        if (!saveDevices(devices, &error)) { feedback->setText(error); return; }
        dialog.accept();
        refreshData();
        emit devicesChanged();
        showFeedback(QString("已保存 %1 台设备，合并重复地址 %2 条").arg(devices.size()).arg(parsed.duplicates));
    });
    dialog.exec();
}

void NetworkDeviceDialog::disconnectTarget(const std::string& endpoint) {
    if (m_on_disconnect) m_on_disconnect(endpoint);
    else if (isAndroidDevice(endpoint) && m_adb) m_adb->executeAsync({"disconnect", deviceSerial(endpoint)}, "", [](const CommandResult&) {});
    else if (m_hdc) m_hdc->executeAsync({"tconn", endpoint, "-remove"}, "", [](const CommandResult&) {});
    m_error_label->setStyleSheet("color: #4b6585; font-size: 12px;");
    m_error_label->setText(QString("正在断开 %1").arg(QString::fromStdString(endpoint)));
    // Live state is owned by DeviceManager. Keep both lists on that snapshot
    // until the command completes and discovery reports the actual result.
    emit refreshRequested();
}

} // namespace harmonycast
