#include "ui/CalibrationDialog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSignalBlocker>
#include <QToolButton>
#include <QVBoxLayout>

namespace iat {

CalibrationDialog::CalibrationDialog(QWidget* parent)
    : QDialog(parent)
{
    setWindowTitle(tr("Calibration: flat field, defects and saturation"));
    setObjectName(QStringLiteral("calibrationDialog"));
    auto* layout = new QVBoxLayout(this);

    m_enabled = new QCheckBox(tr("Use these corrections for the calibrated image"), this);
    m_enabled->setObjectName(QStringLiteral("calibrationEnabled"));
    QFont bold = m_enabled->font();
    bold.setBold(true);
    m_enabled->setFont(bold);
    layout->addWidget(m_enabled);

    auto* intro = new QLabel(tr("Off: light − dark.\n"
                                "On: (light − dark) × mean(flat − flat dark) / (flat − flat dark), with defective pixels "
                                "repaired and saturated pixels marked."),
                             this);
    intro->setWordWrap(true);
    intro->setForegroundRole(QPalette::PlaceholderText);  // follows a change of theme
    layout->addWidget(intro);

    // Extra frames and maps.
    auto* files = new QGroupBox(tr("Additional frames and maps"), this);
    auto* grid = new QGridLayout(files);
    grid->setColumnStretch(1, 1);
    const struct {
        QString label;
        QString tip;
        const char* name;
    } rows[3] = {
        {tr("Flat frames"),
         tr("Frames of an evenly lit surface, taken with the same lens and aperture as the light frames.\n"
            "They show how sensitive each pixel is and how the image darkens towards the corners."),
         "flat"},
        {tr("Dark frames for the flat"),
         tr("Dark frames with the exposure time of the flat frames. Without them the dark frames of the\n"
            "dark panel are used, which is right only if both have the same exposure time."),
         "flatDark"},
        {tr("Defect map"),
         tr("An image in which every pixel that is not 0 marks a defective pixel.\n"
            "It is used in addition to the defects found in the dark and flat frames."),
         "defectMap"},
    };
    for (int i = 0; i < 3; ++i) {
        const Extra what = Extra(i);
        const QString name = QString::fromLatin1(rows[i].name);
        auto* label = new QLabel(rows[i].label, files);
        label->setToolTip(rows[i].tip);
        m_info[i] = new QLabel(files);
        m_info[i]->setObjectName(name + QStringLiteral("Info"));
        m_info[i]->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        m_info[i]->setMinimumWidth(260);
        auto* load = new QToolButton(files);
        load->setObjectName(name + QStringLiteral("Load"));
        load->setText(tr("Load…"));
        load->setToolTip(rows[i].tip);
        connect(load, &QToolButton::clicked, this, [this, what] { emit loadRequested(what); });
        m_clear[i] = new QToolButton(files);
        m_clear[i]->setObjectName(name + QStringLiteral("Clear"));
        m_clear[i]->setText(tr("Clear"));
        connect(m_clear[i], &QToolButton::clicked, this, [this, what] { emit clearRequested(what); });
        grid->addWidget(label, i, 0);
        grid->addWidget(m_info[i], i, 1);
        grid->addWidget(load, i, 2);
        grid->addWidget(m_clear[i], i, 3);
        setLoaded(what, QString());
    }
    layout->addWidget(files);

    // Corrections.
    auto* box = new QGroupBox(tr("Corrections"), this);
    m_corrections = box;
    auto* g = new QGridLayout(box);
    g->setColumnStretch(3, 1);
    m_flatField = new QCheckBox(tr("Flat field"), box);
    m_flatField->setObjectName(QStringLiteral("calibrationFlatField"));
    m_flatField->setToolTip(tr("Evens out differences in sensitivity between pixels and across the image. Needs flat frames."));
    g->addWidget(m_flatField, 0, 0);

    m_defects = new QCheckBox(tr("Repair defective pixels"), box);
    m_defects->setObjectName(QStringLiteral("calibrationDefects"));
    m_defects->setToolTip(tr("Replaces pixels that stand out in the dark or flat frames, and those in the defect map,\n"
                             "by the mean of the good pixels around them."));
    g->addWidget(m_defects, 1, 0);
    g->addWidget(new QLabel(tr("Threshold"), box), 1, 1, Qt::AlignRight);
    m_threshold = new QDoubleSpinBox(box);
    m_threshold->setObjectName(QStringLiteral("calibrationThreshold"));
    m_threshold->setKeyboardTracking(false);
    m_threshold->setDecimals(1);
    m_threshold->setRange(3.0, 100.0);
    m_threshold->setSuffix(tr(" × spread"));
    m_threshold->setToolTip(tr("How far a pixel must differ from its neighbours, in units of the usual difference"));
    g->addWidget(m_threshold, 1, 2);

    m_saturated = new QCheckBox(tr("Mark saturated pixels"), box);
    m_saturated->setObjectName(QStringLiteral("calibrationSaturated"));
    m_saturated->setToolTip(tr("Saturated pixels have no valid value: they become NaN and are left out of the statistics."));
    g->addWidget(m_saturated, 2, 0);
    g->addWidget(new QLabel(tr("Level"), box), 2, 1, Qt::AlignRight);
    m_level = new QDoubleSpinBox(box);
    m_level->setObjectName(QStringLiteral("calibrationLevel"));
    m_level->setKeyboardTracking(false);
    m_level->setDecimals(0);
    m_level->setRange(0.0, 1e7);
    m_level->setSpecialValueText(tr("Automatic"));
    m_level->setSuffix(tr(" DN"));
    m_level->setToolTip(tr("Light values from here on count as saturated. Automatic (0): the largest value in the frames,\n"
                           "if it is at the end of an 8, 10, 12, 14 or 16-bit range."));
    g->addWidget(m_level, 2, 2);

    g->addWidget(new QLabel(tr("Combine frames by"), box), 3, 0);
    m_master = new QComboBox(box);
    m_master->setObjectName(QStringLiteral("calibrationMaster"));
    m_master->addItem(tr("Mean"));
    m_master->addItem(tr("Mean without outliers"));
    m_master->addItem(tr("Median"));
    m_master->setToolTip(tr("How the dark and flat frames become one image each. Leaving out outliers keeps cosmic rays\n"
                            "and blinking pixels in single frames out of it (needs at least 4 frames)."));
    g->addWidget(m_master, 3, 1, 1, 2);
    layout->addWidget(box);

    m_status = new QLabel(this);
    m_status->setObjectName(QStringLiteral("calibrationStatus"));
    m_status->setWordWrap(true);
    m_status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_status->setMinimumHeight(3 * m_status->fontMetrics().lineSpacing());
    m_status->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    layout->addWidget(m_status, 1);

    auto* bottom = new QHBoxLayout;
    bottom->addStretch(1);
    auto* close = new QPushButton(tr("Close"), this);
    connect(close, &QPushButton::clicked, this, &QDialog::close);
    bottom->addWidget(close);
    layout->addLayout(bottom);

    setSettings(m_settings);
    for (QCheckBox* c : {m_enabled, m_flatField, m_defects, m_saturated})
        connect(c, &QCheckBox::toggled, this, &CalibrationDialog::readControls);
    for (QDoubleSpinBox* s : {m_threshold, m_level})
        connect(s, qOverload<double>(&QDoubleSpinBox::valueChanged), this, &CalibrationDialog::readControls);
    connect(m_master, qOverload<int>(&QComboBox::currentIndexChanged), this, &CalibrationDialog::readControls);
}

void CalibrationDialog::setSettings(const calibration::Settings& s)
{
    m_settings = s;
    const QSignalBlocker b1(m_enabled), b2(m_flatField), b3(m_defects), b4(m_saturated), b5(m_threshold), b6(m_level),
        b7(m_master);
    m_enabled->setChecked(s.enabled);
    m_flatField->setChecked(s.flatField);
    m_defects->setChecked(s.repairDefects);
    m_saturated->setChecked(s.markSaturated);
    m_threshold->setValue(s.defectThreshold);
    m_level->setValue(s.saturationLevel);
    m_master->setCurrentIndex(int(s.master));
    updateEnabled();
}

void CalibrationDialog::readControls()
{
    calibration::Settings s;
    s.enabled = m_enabled->isChecked();
    s.flatField = m_flatField->isChecked();
    s.repairDefects = m_defects->isChecked();
    s.markSaturated = m_saturated->isChecked();
    s.defectThreshold = m_threshold->value();
    s.saturationLevel = m_level->value();
    s.master = calibration::MasterMethod(m_master->currentIndex());
    if (s == m_settings)
        return;
    m_settings = s;
    updateEnabled();
    emit settingsChanged(s);
}

void CalibrationDialog::updateEnabled()
{
    m_corrections->setEnabled(m_settings.enabled);
    m_threshold->setEnabled(m_settings.repairDefects);
    m_level->setEnabled(m_settings.markSaturated);
}

void CalibrationDialog::setLoaded(Extra what, const QString& info, const QString& tooltip)
{
    const int i = int(what);
    const QString none = what == Extra::Flat ? tr("none")
                         : what == Extra::FlatDark ? tr("none: uses the frames of the dark panel")
                                                   : tr("none: uses the defects found in the frames");
    m_info[i]->setText(info.isEmpty() ? none : info);
    m_info[i]->setToolTip(tooltip);
    m_info[i]->setEnabled(!info.isEmpty());
    m_clear[i]->setEnabled(!info.isEmpty());
}

void CalibrationDialog::setStatus(const QString& text, bool problem)
{
    m_status->setText(problem ? QStringLiteral("⚠ ") + text : text);
}

} // namespace iat
