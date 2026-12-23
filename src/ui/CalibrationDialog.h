#pragma once

#include "core/Calibration.h"

#include <QDialog>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QToolButton;

namespace iat {

// The "Calibration…" window of the calibrated panel: corrections beyond
// light − dark (core/Calibration.h) and the extra frames and maps they need.
// They are off until "Use these corrections" is ticked.
//
// The window only shows the settings and reports what the user does; the
// session tab holds the frames and does the work.
class CalibrationDialog : public QDialog {
    Q_OBJECT
public:
    // What can be loaded here.
    enum class Extra { Flat = 0, FlatDark = 1, DefectMap = 2 };

    explicit CalibrationDialog(QWidget* parent = nullptr);

    const calibration::Settings& settings() const { return m_settings; }
    // Shows these settings, without emitting settingsChanged.
    void setSettings(const calibration::Settings& settings);
    // What is loaded, e.g. "flat.mat · flat · 6×8×4 uint16"; empty: nothing.
    void setLoaded(Extra what, const QString& info, const QString& tooltip = QString());
    // The result of the settings: what is applied, or what is wrong.
    void setStatus(const QString& text, bool problem);

signals:
    void settingsChanged(const iat::calibration::Settings& settings);
    void loadRequested(iat::CalibrationDialog::Extra what);
    void clearRequested(iat::CalibrationDialog::Extra what);

private:
    void readControls();
    void updateEnabled();

    calibration::Settings m_settings;
    QCheckBox* m_enabled = nullptr;
    QWidget* m_corrections = nullptr;
    QCheckBox* m_flatField = nullptr;
    QCheckBox* m_defects = nullptr;
    QDoubleSpinBox* m_threshold = nullptr;
    QCheckBox* m_saturated = nullptr;
    QDoubleSpinBox* m_level = nullptr;
    QComboBox* m_master = nullptr;
    QLabel* m_info[3] = {nullptr, nullptr, nullptr};
    QToolButton* m_clear[3] = {nullptr, nullptr, nullptr};
    QLabel* m_status = nullptr;
};

} // namespace iat
