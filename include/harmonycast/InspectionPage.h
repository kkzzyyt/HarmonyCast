#pragma once

#include "DeviceInspection.h"
#include <QWidget>

class QLabel;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QTableWidget;
class QComboBox;
class QCheckBox;

namespace harmonycast {

class InspectionPage : public QWidget {
    Q_OBJECT
public:
    explicit InspectionPage(std::shared_ptr<DeviceClient> hdc, QWidget* parent = nullptr,
                            std::shared_ptr<DeviceClient> android = nullptr);
    [[nodiscard]] bool isRunning() const { return m_runner->isRunning(); }
    bool importFile(const QString& path, QString* error = nullptr);
    bool appendFile(const QString& path, QString* error = nullptr);
    bool exportCsv(const QString& path, QString* error = nullptr) const;
    bool setInstallationFiles(const QStringList& paths, QString* error = nullptr);

signals:
    void runningChanged(bool running);

private:
    void updateInput();
    bool loadFile(const QString& path, bool append, QString* error);
    QStringList inputEndpoints() const;
    void replaceInput(const QString& text);
    void startInspection();
    void updateRow(int index);
    void updateSummary(bool stopped);
    void updateTaskControls();
    void configureResults(InspectionTask task);
    void refreshResults();
    void renderRow(int index, const InspectionResult& row);
    QStringList selectedCleanupPackages() const;

    InspectionRunner* m_runner;
    std::shared_ptr<DeviceClient> m_harmony_client, m_android_client;
    QComboBox* m_platform;
    QComboBox* m_task;
    QWidget* m_cleanup_options;
    QLabel* m_application_heading;
    QLabel* m_application_hint;
    std::vector<QCheckBox*> m_cleanup_packages;
    QWidget* m_install_options;
    QLabel* m_install_file_label;
    QPushButton* m_select_install_button;
    QStringList m_install_files;
    QStringList m_table_install_files;
    InspectionTask m_results_task{InspectionTask::Inspect};
    InspectionTask m_table_task{InspectionTask::Inspect};
    QLabel* m_port_hint;
    InspectionImport m_import;
    std::vector<InspectionTarget> m_inventory_targets;
    QPlainTextEdit* m_input;
    QLabel* m_file_label;
    QLabel* m_input_summary;
    QLabel* m_input_errors;
    QLabel* m_activity;
    QLabel* m_summary;
    QProgressBar* m_progress;
    QTableWidget* m_table;
    QPushButton* m_import_button;
    QPushButton* m_append_button;
    QPushButton* m_normalize_button;
    QPushButton* m_copy_targets_button;
    QPushButton* m_clear_targets_button;
    QPushButton* m_start_button;
    QPushButton* m_stop_button;
    QPushButton* m_export_button;
};

} // namespace harmonycast
