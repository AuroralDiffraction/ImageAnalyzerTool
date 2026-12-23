#include "ui/SessionTab.h"

#include "core/Processing.h"
#include "io/ImageFileReader.h"
#include "io/MatFileReader.h"
#include "io/MatFileWriter.h"
#include "ui/HsiWorkspace.h"

#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QMessageBox>
#include <QSettings>
#include <QSplitter>
#include <QTimer>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>
#include <vector>

namespace iat {

namespace {

QString formatNoise(double v) { return QString::number(v, 'g', 7); }

// "1 frame", "8 frames"
QString countOf(int n, const QString& one, const QString& many)
{
    return QStringLiteral("%1 %2").arg(n).arg(n == 1 ? one : many);
}

// "6×8" for one frame, "6×8×4" for a stack.
QString sizeOf(const ImageStack& s)
{
    const QString base = QStringLiteral("%1×%2").arg(s.rows()).arg(s.cols());
    return s.frameCount() > 1 ? base + QStringLiteral("×%1").arg(s.frameCount()) : base;
}

// File names as stored in exported .mat files: full paths, one per line.
QString fileList(const QStringList& paths)
{
    QStringList native;
    for (const QString& p : paths)
        native << QDir::toNativeSeparators(p);
    return native.join(QLatin1Char('\n'));
}

struct Stats {
    Image2D mean;
    double noise = std::numeric_limits<double>::quiet_NaN();
    NoiseModel noiseModel;
};

// The maps behind a calibrated image, to repeat the calculation.
bool addCorrections(MatFileWriter& w, const calibration::Maps& maps, const QString& flatFile)
{
    bool ok = true;
    if (!maps.gain.isNull())
        ok = w.addImage(QStringLiteral("flat_gain"), maps.gain) && w.addString(QStringLiteral("flat_file"), flatFile);
    if (maps.defectCount > 0) {
        // Column-major, as MATLAB stores it.
        const int rows = maps.height, cols = maps.width;
        QByteArray map(maps.defects.size(), 0);
        for (int r = 0; r < rows; ++r)
            for (int c = 0; c < cols; ++c)
                map[qsizetype(c) * rows + r] = char(maps.defects.at(qsizetype(r) * cols + c));
        ok = ok && w.addStack(QStringLiteral("defect_map"), ImageStack(rows, cols, 1, ElementType::UInt8, map), QStringLiteral("logical"));
    }
    if (maps.saturation > 0.0)
        ok = ok && w.addScalar(QStringLiteral("saturation_level"), maps.saturation);
    return ok;
}

} // namespace

// Result of reading the files for one panel (on a worker thread).
struct SessionTab::ReadResult {
    bool isMat = false;
    QStringList paths;
    MatFileContents mat;   // a .mat file
    ImageSequence images;  // image files
};

template <typename T, typename Work, typename Done>
void SessionTab::runInBackground(Work work, Done done)
{
    addPending(+1);
    auto* watcher = new QFutureWatcher<T>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, done = std::move(done)] {
        const T result = watcher->result();
        watcher->deleteLater();
        done(result);
        addPending(-1);
    });
    watcher->setFuture(QtConcurrent::run(std::move(work)));
}

SessionTab::SessionTab(QWidget* parent)
    : QWidget(parent)
{
    m_lightPanel = new ImagePanel(PanelRole::Light, this);
    m_darkPanel = new ImagePanel(PanelRole::Dark, this);
    m_calPanel = new ImagePanel(PanelRole::Calibrated, this);

    m_splitter = new QSplitter(Qt::Horizontal, this);
    m_splitter->setChildrenCollapsible(false);
    m_splitter->setHandleWidth(8);
    for (ImagePanel* p : {m_lightPanel, m_darkPanel, m_calPanel})
        m_splitter->addWidget(p);
    for (int i = 0; i < 3; ++i)
        m_splitter->setStretchFactor(i, 1);

    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(6, 6, 6, 6);
    layout->addWidget(m_splitter);
    applyLayoutMode();

    // The calibrated noise is recalculated when the dark image changes. While
    // the dark frame is being stepped through, wait until it settles.
    m_calNoiseTimer = new QTimer(this);
    m_calNoiseTimer->setSingleShot(true);
    m_calNoiseTimer->setInterval(150);
    connect(m_calNoiseTimer, &QTimer::timeout, this, [this] {
        addPending(-1);
        startCalibratedNoise();
    });

    connect(m_lightPanel, &ImagePanel::filesDropped, this, [this](const QStringList& paths) { loadLight(paths); });
    connect(m_darkPanel, &ImagePanel::filesDropped, this, [this](const QStringList& paths) { loadDark(paths); });
    connect(m_calPanel, &ImagePanel::filesDropped, this, [this](const QStringList& paths) {
        if (!paths.isEmpty())
            loadCalibrated(paths.first());
    });
    connect(m_lightPanel, &ImagePanel::loadRequested, this, &SessionTab::openLightDialog);
    connect(m_darkPanel, &ImagePanel::loadRequested, this, &SessionTab::openDarkDialog);
    connect(m_calPanel, &ImagePanel::loadRequested, this, &SessionTab::openCalibratedDialog);
    for (Target t : {Target::Light, Target::Dark}) {
        // A new frame or mode changes this panel's image and the calibrated
        // image; the noise values describe whole stacks and stay as they are.
        connect(panel(t), &ImagePanel::currentFrameChanged, this, [this, t] {
            refreshPanel(t, false);
            updateCalibrated(false);
        });
        connect(panel(t), &ImagePanel::frameModeChanged, this, [this, t] {
            refreshPanel(t, false);
            updateCalibrated(false);
        });
    }
    connect(m_calPanel, &ImagePanel::currentFrameChanged, this, [this] { refreshPanel(Target::Calibrated, false); });
    connect(m_calPanel, &ImagePanel::autoCalibrationRequested, this, &SessionTab::restoreAutoCalibration);
    connect(m_calPanel, &ImagePanel::calibrationRequested, this, &SessionTab::openCalibrationDialog);
    for (ImagePanel* p : {m_lightPanel, m_darkPanel, m_calPanel}) {
        connect(p, &ImagePanel::exportRequested, this, [this, p](ExportKind kind) { exportFrom(p, kind); });
        connect(p, &ImagePanel::message, this, &SessionTab::statusMessage);
        // A panel's image processing runs in the background, like loading.
        connect(p, &ImagePanel::processingChanged, this, [this](bool busy) { addPending(busy ? 1 : -1); });
    }
    linkViews();

    updateCalibrated(true);
}

SessionTab::Source& SessionTab::source(Target t)
{
    return t == Target::Light ? m_light : t == Target::Dark ? m_dark : m_cal;
}

const SessionTab::Source& SessionTab::source(Target t) const
{
    return t == Target::Light ? m_light : t == Target::Dark ? m_dark : m_cal;
}

ImagePanel* SessionTab::panel(Target t) const
{
    return t == Target::Light ? m_lightPanel : t == Target::Dark ? m_darkPanel : m_calPanel;
}

QString SessionTab::targetName(Target t) const
{
    switch (t) {
    case Target::Light: return !threePanelsShown() ? tr("image") : tr("light frames");
    case Target::Dark: return tr("dark frames");
    case Target::Calibrated: break;
    }
    return tr("calibrated frames");
}

bool SessionTab::isAutoCalibration() const
{
    return m_cal.isNull() && !m_reading[int(Target::Calibrated)];
}

// ---------------------------------------------------------------------------
// Single image / three panels
// ---------------------------------------------------------------------------

void SessionTab::applyLayoutMode()
{
    const bool triple = threePanelsShown();
    const bool hsi = isHyperspectral();
    m_lightPanel->setSingleImage(!triple);
    m_darkPanel->setVisible(triple);
    m_calPanel->setVisible(triple);
    m_splitter->setVisible(!hsi);
    if (hsi)
        hsiWorkspace()->show();
    else if (m_hsi)
        m_hsi->hide();
}

HsiWorkspace* SessionTab::hsiWorkspace()
{
    if (!m_hsi) {
        m_hsi = new HsiWorkspace(this);
        m_hsi->hide();
        layout()->addWidget(m_hsi);
        m_hsi->setImportProvider(m_importProvider);
        connect(m_hsi, &HsiWorkspace::statusMessage, this, &SessionTab::statusMessage);
        connect(m_hsi, &HsiWorkspace::busyChanged, this, [this](bool busy) { addPending(busy ? 1 : -1); });
    }
    return m_hsi;
}

void SessionTab::setImportProvider(ImportProvider provider)
{
    m_importProvider = std::move(provider);
    if (m_hsi)
        m_hsi->setImportProvider(m_importProvider);
}

QList<ImportCandidate> SessionTab::importCandidates(const QString& tabName) const
{
    QList<ImportCandidate> out;
    auto describe = [](const Source& s, const ImagePanel* p) {
        QString what;
        if (s.frames() > 1)
            what = p->frameMode() == FrameMode::Mean ? tr("mean of %1 frames").arg(s.frames())
                                                     : tr("frame %1 of %2").arg(p->currentFrame() + 1).arg(s.frames());
        const QString size = QStringLiteral("%1 × %2").arg(s.shown.height()).arg(s.shown.width());
        const QString file = s.paths.isEmpty() ? QString() : QFileInfo(s.paths.first()).fileName();
        QStringList parts;
        for (const QString& x : {file, what, size})
            if (!x.isEmpty())
                parts << x;
        return parts.join(QStringLiteral(" · "));
    };
    if (!m_light.shown.isNull())
        out << ImportCandidate{tabName, m_layout == LayoutMode::Triple ? tr("Light frames") : tr("Image"),
                               describe(m_light, m_lightPanel), m_light.shown};
    if (!m_dark.shown.isNull())
        out << ImportCandidate{tabName, tr("Dark frames"), describe(m_dark, m_darkPanel), m_dark.shown};
    // The calibrated image: loaded from a file, or light − dark now (also
    // while the panel is hidden and not yet recalculated).
    Image2D cal;
    QString calInfo;
    if (!m_cal.isNull()) {
        cal = m_cal.shown;
        calInfo = describe(m_cal, m_calPanel);
    } else if (!m_light.shown.isNull() && !m_dark.shown.isNull()) {
        cal = calibratedImage();
        calInfo = (m_calSettings.enabled ? tr("light − dark, corrected · %1 × %2") : tr("light − dark · %1 × %2")).arg(cal.height()).arg(cal.width());
    }
    if (!cal.isNull())
        out << ImportCandidate{tabName, tr("Calibrated frames"), calInfo, cal};
    return out;
}

void SessionTab::setLayoutMode(LayoutMode mode)
{
    if (mode == m_layout)
        return;
    if (m_layout == LayoutMode::Triple)
        m_tripleSizes = m_splitter->sizes();
    m_layout = mode;
    applyLayoutMode();

    if (mode == LayoutMode::Triple) {
        // Same widths as when the three panels were last on show (equal the first time).
        if (m_tripleSizes.size() == 3)
            m_splitter->setSizes(m_tripleSizes);
        else
            m_splitter->setSizes({1000, 1000, 1000});
        if (m_calStale) {
            const bool resetContrast = m_calStaleResetContrast;
            m_calStale = false;
            m_calStaleResetContrast = false;
            updateCalibrated(resetContrast);
        }
        // Once the panels have their size, the views that were hidden take
        // over the zoom and pan of the one that stayed on show.
        QTimer::singleShot(0, this, [this] {
            for (ImagePanel* p : {m_lightPanel, m_darkPanel, m_calPanel})
                p->view()->setViewState(m_sharedView);
        });
    }

    emit layoutModeChanged(mode);
    emit statusMessage(mode == LayoutMode::Single   ? tr("Single image")
                       : mode == LayoutMode::Triple ? tr("Three panels: light frames, dark frames and calibrated frames (light − dark)")
                                                    : tr("Hyperspectral: raw 4 × 4 mosaic → 16-band cube"));
}

// ---------------------------------------------------------------------------
// Linked zoom and pan
// ---------------------------------------------------------------------------

void SessionTab::linkViews()
{
    const ImagePanel* panels[3] = {m_lightPanel, m_darkPanel, m_calPanel};
    for (const ImagePanel* source : panels) {
        ImageView* view = source->view();
        // The user zoomed or panned this view: the others follow.
        connect(view, &ImageView::viewStateChanged, this, [this, view, panels] {
            m_sharedView = view->viewState();
            for (const ImagePanel* other : panels)
                if (other->view() != view)
                    other->view()->setViewState(m_sharedView);
        });
        // A view that starts showing a new image adopts the shared zoom/pan.
        connect(view, &ImageView::imageSizeChanged, this, [this, view] { view->setViewState(m_sharedView); });
    }
}

// ---------------------------------------------------------------------------
// Loading
// ---------------------------------------------------------------------------

void SessionTab::loadLight(const QStringList& paths) { startLoad(Target::Light, paths); }
void SessionTab::loadDark(const QStringList& paths) { startLoad(Target::Dark, paths); }
void SessionTab::loadCalibrated(const QString& path) { startLoad(Target::Calibrated, {path}); }

QStringList SessionTab::openDialog(const QString& title, bool multiple)
{
    QSettings settings;
    const QString dir = settings.value(QStringLiteral("lastDirectory"), QDir::homePath()).toString();
    const QString patterns = ImageFileReader::imageFilePatterns();
    const QString filter = tr("MATLAB data and images (*.mat %1);;MATLAB data (*.mat);;Images (%1);;All files (*)")
                               .arg(patterns);
    QStringList paths;
    if (multiple)
        paths = QFileDialog::getOpenFileNames(this, title, dir, filter);
    else
        paths << QFileDialog::getOpenFileName(this, title, dir, filter);
    paths.removeAll(QString());
    if (!paths.isEmpty())
        settings.setValue(QStringLiteral("lastDirectory"), QFileInfo(paths.first()).absolutePath());
    return paths;
}

void SessionTab::openLightDialog()
{
    const QStringList paths = openDialog(!threePanelsShown() ? tr("Open an image: one .mat file, or one or more images")
                                                         : tr("Open light frames: one .mat file, or one or more images"),
                                         true);
    if (!paths.isEmpty())
        loadLight(paths);
}

void SessionTab::openDarkDialog()
{
    const QStringList paths = openDialog(tr("Open dark frames: one .mat file, or one or more images"), true);
    if (!paths.isEmpty())
        loadDark(paths);
}

void SessionTab::openCalibratedDialog()
{
    const QStringList paths = openDialog(tr("Open a calibrated image (turns automatic calibration off)"), false);
    if (!paths.isEmpty())
        loadCalibrated(paths.first());
}

void SessionTab::addPending(int delta)
{
    const bool wasBusy = isBusy();
    m_pending += delta;
    if (wasBusy != isBusy())
        emit busyChanged(isBusy());
}

void SessionTab::startLoad(Target target, const QStringList& input)
{
    const FileSelection selection = selectFiles(input, target != Target::Calibrated);
    if (!selection.ok()) {
        QMessageBox::warning(this, tr("Cannot load these files"), selection.error);
        return;
    }
    const QStringList paths = selection.files;
    const bool isMat = selection.isMat;

    const quint64 gen = ++m_generation[int(target)];
    m_reading[int(target)] = true;
    const QString what = paths.size() == 1 ? QFileInfo(paths.first()).fileName() : tr("%1 images").arg(paths.size());
    panel(target)->showBusy(tr("Reading %1 …").arg(what));
    QString status = tr("Reading %1 …").arg(paths.size() == 1 ? QDir::toNativeSeparators(paths.first()) : what);
    if (selection.ignored > 0)
        status += tr(" (%1 of another type ignored)").arg(countOf(selection.ignored, tr("file"), tr("files")));
    emit statusMessage(status);

    runInBackground<ReadResult>(
        [paths, isMat] { return readFiles(paths, isMat); },
        [this, target, gen](const ReadResult& r) {
            if (gen != m_generation[int(target)])
                return;  // a newer load has started, or it was cancelled
            m_reading[int(target)] = false;
            onFileRead(target, r);
        });
}

SessionTab::ReadResult SessionTab::readFiles(const QStringList& paths, bool isMat)
{
    ReadResult r;
    r.isMat = isMat;
    r.paths = paths;
    if (isMat)
        r.mat = MatFileReader::read(paths.first());
    else
        r.images = ImageFileReader::readSequence(paths);
    return r;
}

std::optional<MatVariable> SessionTab::chooseVariable(const QString& what, const QString& path,
                                                      const MatFileContents& contents)
{
    const QList<MatVariable> stacks = contents.imageStacks();
    if (stacks.size() == 1)
        return stacks.first();

    if (stacks.isEmpty()) {
        QStringList found;
        for (const MatVariable& v : contents.variables)
            found << QStringLiteral("  %1  (%2 %3)%4")
                         .arg(v.name, v.sizeString(), v.matlabClass,
                              v.note.isEmpty() ? QString() : QStringLiteral(": ") + v.note);
        QMessageBox::warning(this, tr("No image data"),
                             tr("%1 does not contain a numeric X × Y or X × Y × Z array.\n\nVariables in the file:\n%2")
                                 .arg(QFileInfo(path).fileName(),
                                      found.isEmpty() ? tr("  (none)") : found.join('\n')));
        return std::nullopt;
    }

    QStringList items;
    for (const MatVariable& v : stacks)
        items << QStringLiteral("%1   (%2 %3)").arg(v.name, v.sizeString(), v.matlabClass);
    bool ok = false;
    const QString item = QInputDialog::getItem(
        this, tr("Choose a variable"),
        tr("%1 contains several arrays.\nWhich one holds the %2?").arg(QFileInfo(path).fileName(), what),
        items, 0, false, &ok);
    if (!ok)
        return std::nullopt;
    return stacks.at(int(items.indexOf(item)));
}

void SessionTab::onFileRead(Target target, const ReadResult& r)
{
    if (std::optional<Source> s = sourceFrom(r, targetName(target)))
        setSource(target, std::move(*s));
    else
        loadFailed(target);
}

std::optional<SessionTab::Source> SessionTab::sourceFrom(const ReadResult& r, const QString& what)
{
    Source s;
    s.paths = r.paths;
    if (r.isMat) {
        const QString& path = r.paths.first();
        if (!r.mat.ok()) {
            QMessageBox::warning(this, tr("Could not open file"),
                                 QStringLiteral("%1\n\n%2").arg(QDir::toNativeSeparators(path), r.mat.error));
            emit statusMessage(tr("Could not open %1").arg(QFileInfo(path).fileName()));
            return std::nullopt;
        }
        const std::optional<MatVariable> chosen = chooseVariable(what, path, r.mat);
        if (!chosen)
            return std::nullopt;
        s.stack = chosen->data;
        s.matlabClass = chosen->matlabClass;
        s.info = QStringLiteral("%1 · %2 · %3 %4")
                     .arg(QFileInfo(path).fileName(), chosen->name, chosen->sizeString(), chosen->matlabClass);
    } else {
        const ImageSequence& seq = r.images;
        if (!seq.ok()) {
            QMessageBox::warning(this, tr("Could not open images"), seq.error);
            emit statusMessage(tr("Could not open the images: %1").arg(seq.error));
            return std::nullopt;
        }
        s.stack = seq.data;
        s.paths = seq.paths;  // in frame order
        s.matlabClass = seq.matlabClass;
        s.notes = seq.notes;
        const int n = int(seq.paths.size());
        const QString names = n == 1 ? QFileInfo(seq.paths.first()).fileName()
                                     : tr("%1 … %2 · %3 %4 files")
                                           .arg(QFileInfo(seq.paths.first()).fileName(),
                                                QFileInfo(seq.paths.last()).fileName())
                                           .arg(n)
                                           .arg(seq.format == QLatin1String("image") ? tr("image") : seq.format);
        s.info = QStringLiteral("%1 · %2 %3").arg(names, sizeOf(seq.data), seq.matlabClass);
    }
    return s;
}

void SessionTab::loadFailed(Target target)
{
    if (target == Target::Calibrated && m_cal.isNull())
        updateCalibrated(true);  // back to the automatic result
    else
        refreshPanel(target, false);  // show what the panel had before
}

void SessionTab::setSource(Target target, Source s)
{
    s.id = ++m_nextSourceId;
    source(target) = std::move(s);
    const Source& src = source(target);
    ImagePanel* p = panel(target);
    p->setFrameCount(src.frames());  // selects the first frame
    if (target == Target::Calibrated) {
        p->setAutoCalibrationOff(true);
        p->setCalibrationActive(false);  // an image from a file is shown as it is
    }
    refreshPanel(target, true);
    startStats(target);
    if (target != Target::Calibrated)
        prepareCorrections();
    if (target != Target::Calibrated)
        updateCalibrated(true);

    QString msg = target == Target::Calibrated
                      ? tr("Loaded a calibrated image: %1 · automatic calibration is off").arg(src.info)
                      : tr("Loaded %1: %2").arg(targetName(target), src.info);
    if (!src.notes.isEmpty())
        msg += QStringLiteral(" (%1)").arg(src.notes.join(QStringLiteral("; ")));
    emit statusMessage(msg);
}

void SessionTab::startStats(Target target)
{
    const Source& s = source(target);
    if (s.isNull())
        return;
    const quint64 id = s.id;
    const ImageStack stack = s.stack;

    runInBackground<Stats>(
        [stack] {
            Stats r;
            r.mean = processing::meanOverFrames(stack);
            r.noise = processing::calculateImageNoise(stack);
            r.noiseModel = measureNoise(stack);
            return r;
        },
        [this, target, id](const Stats& r) {
            Source& src = source(target);
            if (src.id != id)
                return;  // another file was loaded meanwhile
            src.mean = r.mean;
            src.noise = r.noise;
            src.noiseModel = r.noiseModel;
            src.statsReady = true;
            if (m_reading[int(target)])
                return;  // the panel is showing a newer read; keep the values for later
            if (src.shown.isNull()) {
                // The panel was waiting for the mean.
                refreshPanel(target, true);
                if (target != Target::Calibrated)
                    updateCalibrated(true);
            } else {
                panel(target)->setNoise(src.noise, src.frames());
                // An image that is already processed used an estimate of the noise.
                panel(target)->setProcessingContext(processingContext(target), true);
                if (target != Target::Calibrated && isAutoCalibration() && m_calPanel->hasImage())
                    m_calPanel->setProcessingContext(processingContext(Target::Calibrated), true);
            }
            if (src.frames() >= 2)  // one frame has no temporal noise (the panel shows n/a)
                emit statusMessage(
                    tr("Calculated noise of %1 [DN]: %2").arg(targetName(target), formatNoise(src.noise)));
        });
}

QString SessionTab::panelInfo(Target target) const
{
    const Source& s = source(target);
    QString info = s.info;
    if (target != Target::Calibrated && panel(target)->frameMode() == FrameMode::Mean)
        info += tr(" · mean of %1").arg(countOf(s.frames(), tr("frame"), tr("frames")));
    return info;
}

void SessionTab::refreshPanel(Target target, bool resetContrast)
{
    if (m_reading[int(target)])
        return;  // the panel shows the reading progress
    Source& s = source(target);
    ImagePanel* p = panel(target);
    if (target == Target::Calibrated && s.isNull())
        return;  // automatic calibration: updateCalibrated() fills the panel
    if (s.isNull()) {
        s.shown = Image2D();
        p->showPlaceholder(QString());
        p->setSourceInfo(tr("No file loaded"));
        return;
    }

    QStringList tip;
    for (const QString& path : s.paths)
        tip << QDir::toNativeSeparators(path);
    if (!s.notes.isEmpty())
        tip << QString() << s.notes;
    p->setSourceInfo(panelInfo(target), tip.join(QLatin1Char('\n')));

    const bool mean = p->frameMode() == FrameMode::Mean;
    if (mean && !s.statsReady) {
        s.shown = Image2D();
        p->showBusy(tr("Calculating the mean of %1 …").arg(countOf(s.frames(), tr("frame"), tr("frames"))));
        return;
    }
    s.shown = mean ? s.mean : s.stack.frame(p->currentFrame());
    p->setProcessingContext(processingContext(target));
    p->setImage(s.shown, resetContrast);
    if (s.statsReady)
        p->setNoise(s.noise, s.frames());
    else
        p->setNoisePending();
}

// ---------------------------------------------------------------------------
// Calibrated panel
// ---------------------------------------------------------------------------

void SessionTab::restoreAutoCalibration()
{
    ++m_generation[int(Target::Calibrated)];  // drops a read that is still running
    m_reading[int(Target::Calibrated)] = false;
    m_cal = Source();
    m_calPanel->setAutoCalibrationOff(false);
    m_calPanel->setCalibrationActive(m_calSettings.enabled);
    m_calPanel->setFrameCount(0);
    updateCalibrated(true);
    emit statusMessage(tr("Automatic calibration is on: light image − dark image"));
}

CalibrationDialog* SessionTab::calibrationDialog()
{
    if (!m_calDialog) {
        m_calDialog = new CalibrationDialog(this);
        m_calDialog->setSettings(m_calSettings);
        connect(m_calDialog, &CalibrationDialog::settingsChanged, this, &SessionTab::setCalibrationSettings);
        connect(m_calDialog, &CalibrationDialog::clearRequested, this, &SessionTab::clearExtra);
        connect(m_calDialog, &CalibrationDialog::loadRequested, this, [this](CalibrationDialog::Extra what) {
            const bool map = what == CalibrationDialog::Extra::DefectMap;
            const QStringList paths =
                openDialog(map ? tr("Open a defect map") : what == CalibrationDialog::Extra::Flat
                                     ? tr("Open flat frames: one .mat file, or one or more images")
                                     : tr("Open dark frames for the flat: one .mat file, or one or more images"),
                           !map);
            if (!paths.isEmpty())
                loadExtra(what, paths);
        });
        updateCalibrationDialog();
    }
    return m_calDialog;
}

void SessionTab::openCalibrationDialog()
{
    CalibrationDialog* d = calibrationDialog();
    d->show();
    d->raise();
    d->activateWindow();
}

void SessionTab::setCalibrationSettings(const calibration::Settings& settings)
{
    if (settings == m_calSettings)
        return;
    const bool wasOn = m_calSettings.enabled;
    m_calSettings = settings;
    if (m_calDialog)
        m_calDialog->setSettings(settings);
    m_calPanel->setCalibrationActive(settings.enabled && m_cal.isNull());
    if (!wasOn && !settings.enabled)
        return;  // nothing on display changes
    prepareCorrections();
    updateCalibrated(false);
}

void SessionTab::loadExtra(CalibrationDialog::Extra what, const QStringList& input)
{
    const bool map = what == CalibrationDialog::Extra::DefectMap;
    const FileSelection selection = selectFiles(input, !map);
    if (!selection.ok()) {
        QMessageBox::warning(this, tr("Cannot load these files"), selection.error);
        return;
    }
    const QStringList paths = selection.files;
    const bool isMat = selection.isMat;
    const int i = int(what);
    const quint64 gen = ++m_extraGeneration[i];
    if (m_calDialog)
        m_calDialog->setLoaded(what, tr("Reading …"));
    runInBackground<ReadResult>([paths, isMat] { return readFiles(paths, isMat); },
                                [this, what, i, gen, map](const ReadResult& r) {
                                    if (gen != m_extraGeneration[i])
                                        return;
                                    const QString name = map ? tr("defect map")
                                                         : what == CalibrationDialog::Extra::Flat
                                                             ? tr("flat frames")
                                                             : tr("dark frames for the flat");
                                    std::optional<Source> s = sourceFrom(r, name);
                                    if (s) {
                                        m_extra[i] = std::move(*s);
                                        m_extra[i].id = ++m_nextSourceId;
                                        emit statusMessage(tr("Loaded %1: %2").arg(name, m_extra[i].info));
                                    }
                                    updateCalibrationDialog();
                                    if (s && m_calSettings.enabled) {
                                        prepareCorrections();
                                        updateCalibrated(false);
                                    }
                                });
}

void SessionTab::clearExtra(CalibrationDialog::Extra what)
{
    ++m_extraGeneration[int(what)];  // drops a read that is still running
    m_extra[int(what)] = Source();
    updateCalibrationDialog();
    if (m_calSettings.enabled) {
        prepareCorrections();
        updateCalibrated(false);
    }
}

void SessionTab::prepareCorrections()
{
    const quint64 gen = ++m_prepareGeneration;  // drops a result that is still on its way
    m_prepared = calibration::Prepared();
    m_preparedReady = false;
    if (m_calSettings.enabled && !m_light.isNull() && !m_dark.isNull()) {
        calibration::Input in;
        in.settings = m_calSettings;
        in.light = m_light.stack;
        in.dark = m_dark.stack;
        in.flat = m_extra[int(CalibrationDialog::Extra::Flat)].stack;
        in.flatDark = m_extra[int(CalibrationDialog::Extra::FlatDark)].stack;
        in.defectMap = m_extra[int(CalibrationDialog::Extra::DefectMap)].isNull()
                           ? Image2D()
                           : m_extra[int(CalibrationDialog::Extra::DefectMap)].stack.frame(0);
        runInBackground<calibration::Prepared>([in] { return calibration::prepare(in); },
                                               [this, gen](const calibration::Prepared& p) {
                                                   if (gen != m_prepareGeneration)
                                                       return;
                                                   m_prepared = p;
                                                   m_preparedReady = true;
                                                   updateCalibrationDialog();
                                                   updateCalibrated(false);
                                               });
    }
    updateCalibrationDialog();
}

void SessionTab::updateCalibrationDialog()
{
    if (!m_calDialog)
        return;
    for (int i = 0; i < 3; ++i) {
        QStringList files;
        for (const QString& path : m_extra[i].paths)
            files << QDir::toNativeSeparators(path);
        m_calDialog->setLoaded(CalibrationDialog::Extra(i), m_extra[i].info, files.join(QLatin1Char('\n')));
    }
    if (!m_calSettings.enabled) {
        m_calDialog->setStatus(tr("Not in use: the calibrated image is light − dark."), false);
        return;
    }
    if (m_light.isNull() || m_dark.isNull()) {
        m_calDialog->setStatus(tr("Load light and dark frames first."), false);
        return;
    }
    if (!m_preparedReady) {
        m_calDialog->setStatus(tr("Calculating …"), false);
        return;
    }
    const calibration::Maps& maps = m_prepared.maps;
    QStringList parts;
    parts << (!m_calSettings.flatField   ? tr("Flat field: off")
              : !maps.gain.isNull()      ? tr("Flat field: applied")
                                         : tr("Flat field: not applied, no usable flat frames"));
    if (m_calSettings.repairDefects)
        parts << tr("Defective pixels repaired: %1").arg(maps.defectCount);
    if (m_calSettings.markSaturated)
        parts << (maps.saturation > 0.0 ? tr("Saturated from %1 DN").arg(QString::number(maps.saturation, 'g', 7))
                                        : tr("Saturation: the frames do not reach the end of a sensor's range"));
    m_calDialog->setStatus((m_prepared.problems + parts).join(QLatin1Char('\n')), !m_prepared.problems.isEmpty());
}

Image2D SessionTab::darkToSubtract() const
{
    return m_calSettings.enabled && m_preparedReady && m_darkPanel->frameMode() == FrameMode::Mean ? m_prepared.dark
                                                                                                    : m_dark.shown;
}

Image2D SessionTab::calibratedImage() const
{
    if (m_light.shown.isNull() || m_dark.shown.isNull())
        return {};
    if (!m_calSettings.enabled)
        return processing::subtract(m_light.shown, m_dark.shown);
    if (!m_preparedReady)
        return {};
    return calibration::calibrate(m_light.shown, darkToSubtract(), m_prepared.maps,
                                  m_lightPanel->frameMode() == FrameMode::Mean ? m_prepared.brightest : Image2D());
}

calibration::CalibratedStack SessionTab::calibratedStack() const
{
    calibration::CalibratedStack s;
    s.stack = m_light.stack;
    s.dark = darkToSubtract();
    if (m_calSettings.enabled)
        s.maps = m_prepared.maps;
    return s;
}

calibration::CalibratedStack SessionTab::framesBehind(Target target) const
{
    if (target == Target::Calibrated && m_cal.isNull())
        return calibratedStack();
    calibration::CalibratedStack s;
    s.stack = source(target).stack;
    return s;
}

isp::Context SessionTab::processingContext(Target target, int frame) const
{
    isp::Context c;
    const bool calculated = target == Target::Calibrated && m_cal.isNull();
    const Source& s = calculated ? m_light : source(target);
    const ImagePanel* p = calculated ? m_lightPanel : panel(target);
    const bool mean = frame < 0 && p->frameMode() == FrameMode::Mean;
    c.noise = s.noiseModel;
    if (mean)
        c.noise = c.noise.reduced(1.0 / std::max(1, s.frames()));
    if (calculated) {
        const Image2D dark = darkToSubtract();
        const double level = processing::calculateImageStats(dark).mean;
        if (std::isfinite(level))
            c.noise = c.noise.shifted(-level);
    }
    if (!mean) {
        const int at = frame >= 0 ? frame : p->currentFrame();
        c.neighbour = [frames = framesBehind(target), at](int offset) { return frames.frame(at + offset); };
    }
    return c;
}

QString SessionTab::calibrationDescription() const
{
    const QString light = m_lightPanel->frameMode() == FrameMode::Mean
                              ? tr("Mean of %1").arg(countOf(m_light.frames(), tr("light frame"), tr("light frames")))
                              : tr("Light frame %1 of %2").arg(m_lightPanel->currentFrame() + 1).arg(m_light.frames());
    const QString dark = m_darkPanel->frameMode() == FrameMode::Mean
                             ? tr("mean of %1").arg(countOf(m_dark.frames(), tr("dark frame"), tr("dark frames")))
                             : tr("dark frame %1 of %2").arg(m_darkPanel->currentFrame() + 1).arg(m_dark.frames());
    QString text = QStringLiteral("%1 − %2").arg(light, dark);
    if (m_calSettings.enabled && m_preparedReady) {
        if (!m_prepared.maps.gain.isNull())
            text += tr(" · flat field");
        if (m_prepared.maps.defectCount > 0)
            text += tr(" · %1 pixels repaired").arg(m_prepared.maps.defectCount);
        if (m_prepared.maps.saturation > 0.0)
            text += tr(" · saturated pixels marked");
        if (!m_prepared.problems.isEmpty())
            text += QStringLiteral(" · ⚠ ") + m_prepared.problems.first();
    }
    return text;
}

QString SessionTab::calibrationFormula(bool wholeStack) const
{
    // MATLAB notation, ASCII only, for the exported .mat files.
    const bool corrected = m_calSettings.enabled && m_preparedReady;
    const QString master = !corrected || m_calSettings.master == calibration::MasterMethod::Mean ? QStringLiteral("mean(dark, 3)")
                           : m_calSettings.master == calibration::MasterMethod::Median ? QStringLiteral("median(dark, 3)")
                                                                                       : QStringLiteral("mean_without_outliers(dark, 3)");
    const QString dark = m_darkPanel->frameMode() == FrameMode::Mean
                             ? master
                             : QStringLiteral("dark(:, :, %1)").arg(m_darkPanel->currentFrame() + 1);
    QString light;
    if (wholeStack)
        light = QStringLiteral("light");
    else if (m_lightPanel->frameMode() == FrameMode::Mean)
        light = QStringLiteral("mean(light, 3)");
    else
        light = QStringLiteral("light(:, :, %1)").arg(m_lightPanel->currentFrame() + 1);
    const QString difference = QStringLiteral("%1 - %2").arg(light, dark);
    if (!corrected)
        return difference;
    QString text = m_prepared.maps.gain.isNull() ? difference : QStringLiteral("(%1) .* flat_gain").arg(difference);
    if (m_prepared.maps.defectCount > 0)
        text += QStringLiteral("; pixels in defect_map replaced by the mean of their neighbours");
    if (m_prepared.maps.saturation > 0.0)
        text += QStringLiteral("; NaN where light or dark >= saturation_level");
    return text;
}

void SessionTab::updateCalibrated(bool resetContrast)
{
    if (!isAutoCalibration())
        return;  // the panel shows an image loaded from a file
    if (!threePanelsShown()) {
        // The panel is hidden: setLayoutMode() calculates it when it is shown again.
        m_calStale = true;
        m_calStaleResetContrast = m_calStaleResetContrast || resetContrast;
        return;
    }

    const Image2D& lightImage = m_light.shown;
    const Image2D& darkImage = m_dark.shown;
    const bool haveLight = !lightImage.isNull();
    const bool haveDark = !darkImage.isNull();

    if (!haveLight || !haveDark) {
        const bool lightLoaded = !m_light.isNull() && !m_reading[int(Target::Light)];
        const bool darkLoaded = !m_dark.isNull() && !m_reading[int(Target::Dark)];
        QString msg;
        if (!lightLoaded && !darkLoaded)
            msg = QString();  // default text
        else if (!lightLoaded)
            msg = tr("Dark frames ready.\n\nNow load light frames to compute\nlight image − dark image.");
        else if (!darkLoaded)
            msg = tr("Light frames ready.\n\nNow load dark frames to compute\nlight image − dark image.");
        else if (!haveLight && !haveDark)
            msg = tr("Waiting for the mean light and dark images …");
        else
            msg = haveLight ? tr("Waiting for the mean dark image …") : tr("Waiting for the mean light image …");
        m_calPanel->showPlaceholder(msg);
        m_calPanel->setSourceInfo(tr("Light image − dark image"));
        return;
    }

    if (!lightImage.sameSize(darkImage)) {
        m_calPanel->showPlaceholder(
            tr("The sizes do not match:\n\nlight image  %1 × %2\ndark image   %3 × %4\n\n"
               "Load files with the same X × Y size.")
                .arg(lightImage.height()).arg(lightImage.width())
                .arg(darkImage.height()).arg(darkImage.width()));
        m_calPanel->setSourceInfo(tr("Light image − dark image"));
        return;
    }

    if (m_calSettings.enabled && !m_preparedReady) {
        m_calPanel->showBusy(tr("Preparing the calibration …"));
        return;
    }
    const Image2D calibrated = calibratedImage();
    m_calPanel->setSourceInfo(calibrationDescription());
    m_calPanel->setProcessingContext(processingContext(Target::Calibrated));
    m_calPanel->setImage(calibrated, resetContrast || !m_calPanel->hasImage());

    if (m_calNoiseValid && currentNoiseKey() == m_calNoiseKey) {
        m_calPanel->setNoise(m_calNoise, m_light.frames());
    } else {
        m_calPanel->setNoisePending();
        scheduleCalibratedNoise();
    }
}

SessionTab::NoiseKey SessionTab::currentNoiseKey() const
{
    NoiseKey key;
    key.light = m_light.id;
    key.dark = m_dark.id;
    key.darkFrame = m_darkPanel->frameMode() == FrameMode::Mean ? -1 : m_darkPanel->currentFrame();
    key.corrections = m_calSettings.enabled ? m_prepareGeneration : 0;
    return key;
}

void SessionTab::scheduleCalibratedNoise()
{
    if (!m_calNoiseTimer->isActive())
        addPending(+1);  // counts as work in progress (isBusy) until it has run
    m_calNoiseTimer->start();
}

void SessionTab::startCalibratedNoise()
{
    if (!isAutoCalibration() || m_light.isNull())
        return;
    const bool corrected = m_calSettings.enabled;
    if (corrected && !m_preparedReady)
        return;  // updateCalibrated() asks again when they are ready
    const Image2D dark = darkToSubtract();
    const calibration::Maps maps = m_prepared.maps;
    const ImageStack stack = m_light.stack;
    if (dark.isNull() || dark.width() != stack.cols() || dark.height() != stack.rows())
        return;
    const NoiseKey key = currentNoiseKey();
    const int frames = stack.frameCount();
    if (m_calNoiseValid && key == m_calNoiseKey) {
        if (m_calPanel->hasImage())
            m_calPanel->setNoise(m_calNoise, frames);
        return;
    }

    runInBackground<double>(
        [stack, dark, maps, corrected] {
            return corrected ? calibration::calibratedNoise(stack, maps) : processing::calculateImageNoise(stack, dark);
        },
        [this, key, frames](double noise) {
            if (!(key == currentNoiseKey()))
                return;  // the light stack or the dark image has changed since
            m_calNoise = noise;
            m_calNoiseKey = key;
            m_calNoiseValid = true;
            if (isAutoCalibration() && m_calPanel->hasImage())
                m_calPanel->setNoise(noise, frames);
        });
}

// ---------------------------------------------------------------------------
// Export
// ---------------------------------------------------------------------------

QString SessionTab::defaultExportName(ImagePanel* panel, ExportKind kind) const
{
    auto frameTag = [](const ImagePanel* p) {
        return QStringLiteral("frame%1").arg(p->currentFrame() + 1, 3, 10, QLatin1Char('0'));
    };
    const bool stack = kind == ExportKind::StackMat || kind == ExportKind::ProcessedStackMat;
    const QString ext = kind == ExportKind::ImagePng ? QStringLiteral(".png") : QStringLiteral(".mat");

    QString name;
    switch (panel->role()) {
    case PanelRole::Light:
        if (panel->isSingleImage()) {
            name = baseNameFor(m_light.paths)
                   + (stack ? QStringLiteral("_all")
                      : m_lightPanel->frameMode() == FrameMode::Mean ? QStringLiteral("_mean")
                                                                     : QStringLiteral("_") + frameTag(m_lightPanel));
            break;
        }
        name = baseNameFor(m_light.paths)
               + (stack ? QStringLiteral("_light_all")
                  : m_lightPanel->frameMode() == FrameMode::Mean ? QStringLiteral("_light_mean")
                                                                 : QStringLiteral("_light_") + frameTag(m_lightPanel));
        break;
    case PanelRole::Dark:
        name = baseNameFor(m_dark.paths)
               + (stack ? QStringLiteral("_dark_all")
                  : m_darkPanel->frameMode() == FrameMode::Mean ? QStringLiteral("_dark_mean")
                                                                : QStringLiteral("_dark_") + frameTag(m_darkPanel));
        break;
    case PanelRole::Calibrated:
        if (!m_cal.isNull())
            name = baseNameFor(m_cal.paths)
                   + (stack ? QStringLiteral("_calibrated_all")
                      : m_cal.frames() > 1 ? QStringLiteral("_calibrated_") + frameTag(m_calPanel)
                                           : QStringLiteral("_calibrated"));
        else
            name = baseNameFor(m_light.paths)
                   + (stack ? QStringLiteral("_calibrated_all")
                      : m_lightPanel->frameMode() == FrameMode::Mean ? QStringLiteral("_calibrated_mean")
                                                                     : QStringLiteral("_calibrated_") + frameTag(m_lightPanel));
        break;
    }
    if (kind == ExportKind::ProcessedStackMat)
        name += QStringLiteral("_processed");
    return name + ext;
}

bool SessionTab::hasContent() const
{
    return !m_light.isNull() || !m_dark.isNull() || !m_cal.isNull() || !m_extra[0].isNull() || !m_extra[1].isNull()
           || !m_extra[2].isNull() || (m_hsi && m_hsi->hasSource())
           || std::any_of(std::begin(m_reading), std::end(m_reading), [](bool reading) { return reading; });
}

void SessionTab::exportCurrent(ExportKind kind)
{
    if (isHyperspectral()) {
        if (kind == ExportKind::FrameMat)
            m_hsi->exportCubeDialog();
        else if (kind == ExportKind::ImagePng)
            m_hsi->exportViewDialog();
        else
            m_hsi->exportSpectraDialog();
        return;
    }
    ImagePanel* p = isSingleImage() ? m_lightPanel : m_calPanel;
    if (p->hasImage())
        exportFrom(p, kind);
    else
        emit statusMessage(isSingleImage() ? tr("There is no image to save yet.")
                                           : tr("There is no calibrated image to save yet: load light and dark frames first."));
}

void SessionTab::exportFrom(ImagePanel* panel, ExportKind kind)
{
    if (!panel->hasImage())
        return;

    QSettings settings;
    const QStringList& sourcePaths = panel->role() == PanelRole::Dark ? m_dark.paths
                                     : panel->role() == PanelRole::Calibrated && !m_cal.isNull() ? m_cal.paths
                                                                                                 : m_light.paths;
    const QString sourceDir = sourcePaths.isEmpty() ? QDir::homePath() : QFileInfo(sourcePaths.first()).absolutePath();
    const QString dir = settings.value(QStringLiteral("lastExportDirectory"), sourceDir).toString();
    const QString suggested = QDir(dir).filePath(defaultExportName(panel, kind));

    QString title;
    QString filter;
    const bool single = panel->isSingleImage();
    if (kind == ExportKind::ImagePng) {
        title = single ? tr("Save image as PNG") : tr("Save %1 image as PNG").arg(panel->title().toLower());
        filter = tr("PNG image (*.png)");
    } else {
        if (kind == ExportKind::StackMat)
            title = single ? tr("Save all frames as .mat") : tr("Save all %1 as .mat").arg(panel->title().toLower());
        else if (kind == ExportKind::ProcessedStackMat)
            title = tr("Process all frames and save them as .mat");
        else
            title = single ? tr("Save image data as .mat") : tr("Save %1 data as .mat").arg(panel->title().toLower());
        filter = tr("MATLAB data (*.mat)");
    }
    QString path = QFileDialog::getSaveFileName(this, title, suggested, filter);
    if (path.isEmpty())
        return;
    const QString wantedExt = kind == ExportKind::ImagePng ? QStringLiteral(".png") : QStringLiteral(".mat");
    if (!path.endsWith(wantedExt, Qt::CaseInsensitive))
        path += wantedExt;
    settings.setValue(QStringLiteral("lastExportDirectory"), QFileInfo(path).absolutePath());
    exportTo(panel, kind, path);
}

// All frames behind the panel, each put through its image processing.
void SessionTab::exportProcessedStack(ImagePanel* panel, const QString& path, const std::function<void(const QString&)>& finish)
{
    const isp::Pipeline pipeline = panel->pipeline();
    if (!pipeline.isActive()) {
        finish(tr("Image processing is off for this panel: turn on a stage under Processing… first."));
        return;
    }
    const Target target = panel == m_lightPanel ? Target::Light : panel == m_darkPanel ? Target::Dark : Target::Calibrated;
    const bool calculated = target == Target::Calibrated && m_cal.isNull();
    const calibration::CalibratedStack frames = framesBehind(target);
    const isp::Context first = processingContext(target, 0);
    const QString name = panel->isSingleImage()        ? QStringLiteral("frames_processed")
                         : target == Target::Light     ? QStringLiteral("light_processed")
                         : target == Target::Dark      ? QStringLiteral("dark_processed")
                                                       : QStringLiteral("calibrated_processed");
    const QString files = fileList(calculated ? m_light.paths : source(target).paths);
    const QString darkFile = fileList(m_dark.paths);
    const QString flatFile = fileList(m_extra[int(CalibrationDialog::Extra::Flat)].paths);
    const QString formula = calculated ? calibrationFormula(true) : QString();
    const bool corrected = calculated && m_calSettings.enabled;

    emit statusMessage(tr("Processing %1 frames and saving %2 …").arg(frames.stack.frameCount()).arg(QDir::toNativeSeparators(path)));
    runInBackground<QString>(
        [=]() -> QString {
            const QString failed = tr("Image processing failed (not enough memory?).");
            try {
                MatFileWriter w;
                bool processed = true;
                bool ok = w.addDoubleStack(name, frames.stack.rows(), frames.stack.cols(), frames.stack.frameCount(),
                                           [&](int z, double* out) {
                                               if (!processed)
                                                   return;
                                               isp::Context c = first;
                                               c.neighbour = [&frames, z](int offset) { return frames.frame(z + offset); };
                                               const Image2D image = isp::run(frames.frame(z), pipeline, c).image;
                                               processed = !image.isNull();
                                               if (processed) {
                                                   const std::vector<double> f = processing::toColumnMajor(image);
                                                   std::copy(f.begin(), f.end(), out);
                                               }
                                           });
                if (!processed)
                    return failed;
                ok = ok && w.addString(QStringLiteral("processing"), pipeline.summary(false))
                     && w.addString(QStringLiteral("processing_settings"), QString::fromUtf8(pipeline.toJson()))
                     && w.addString(calculated ? QStringLiteral("light_file") : QStringLiteral("source_file"), files);
                if (calculated)
                    ok = ok && w.addString(QStringLiteral("dark_file"), darkFile)
                         && w.addString(QStringLiteral("calibration"), formula);
                if (corrected)
                    ok = ok && addCorrections(w, frames.maps, flatFile);
                return ok && w.save(path) ? QString() : w.errorString();
            } catch (const std::exception&) {
                return failed;
            }
        },
        finish);
}

void SessionTab::exportTo(ImagePanel* panel, ExportKind kind, const QString& path)
{
    const QString nativePath = QDir::toNativeSeparators(path);
    auto finish = [this, nativePath, path](const QString& error) {
        if (error.isEmpty()) {
            emit statusMessage(tr("Saved %1").arg(nativePath));
        } else {
            QMessageBox::warning(this, tr("Could not save"), error);
            emit statusMessage(tr("Could not save %1").arg(nativePath));
        }
        emit exportFinished(path, error);
    };

    if (!panel->hasImage()) {
        finish(tr("There is no image to save."));
        return;
    }

    if (kind == ExportKind::ImagePng) {
        const QImage img = panel->displayedImage();
        finish(img.save(path, "PNG") ? QString() : tr("Could not write %1.").arg(nativePath));
        return;
    }

    if (kind == ExportKind::ProcessedStackMat) {
        exportProcessedStack(panel, path, finish);
        return;
    }

    // Everything the worker needs, captured by value (implicitly shared, so cheap).
    const PanelRole role = panel->role();
    const bool singleImage = panel->isSingleImage();
    const Image2D image = panel->image();
    // With image processing on, the image on display is the processed one;
    // the file then says which stages were applied.
    const QString processingApplied = panel->processingSummary();
    const processing::MeanStd ms = panel->meanStd();
    const double noise = panel->noise();
    const bool lightMean = m_lightPanel->frameMode() == FrameMode::Mean;
    const bool darkMean = m_darkPanel->frameMode() == FrameMode::Mean;
    const int lightIndex = m_lightPanel->currentFrame() + 1;
    const int darkIndex = m_darkPanel->currentFrame() + 1;
    const int calIndex = m_calPanel->currentFrame() + 1;
    const bool manualCal = !m_cal.isNull();
    const ImageStack light = m_light.stack;
    const ImageStack dark = m_dark.stack;
    const ImageStack cal = m_cal.stack;
    auto classOr = [](const QString& c) { return c.isEmpty() ? QStringLiteral("double") : c; };
    const QString lightClass = classOr(m_light.matlabClass);
    const QString darkClass = classOr(m_dark.matlabClass);
    const QString calClass = classOr(m_cal.matlabClass);
    const calibration::CalibratedStack calibrated = calibratedStack();
    const bool corrected = m_calSettings.enabled && !manualCal;
    const QString flatFile = fileList(m_extra[int(CalibrationDialog::Extra::Flat)].paths);
    const int lightFrames = m_light.frames();
    const int darkFrames = m_dark.frames();
    const int calFrames = m_cal.frames();
    const QString lightFile = fileList(m_light.paths);
    const QString darkFile = fileList(m_dark.paths);
    const QString calFile = fileList(m_cal.paths);
    const QString frameFormula = calibrationFormula(false);
    const QString stackFormula = calibrationFormula(true);

    emit statusMessage(tr("Saving %1 …").arg(nativePath));
    runInBackground<QString>(
        [=]() -> QString {
            MatFileWriter w;
            bool ok = true;
            auto addStats = [&] {
                return w.addScalar(QStringLiteral("img_mean"), ms.mean) && w.addScalar(QStringLiteral("img_std"), ms.std);
            };
            switch (role) {
            case PanelRole::Light:
                if (singleImage) {
                    // Single image mode: the same values under neutral names.
                    if (kind == ExportKind::StackMat)
                        ok = w.addStack(QStringLiteral("frames"), light, lightClass);
                    else if (lightMean)
                        ok = w.addImage(QStringLiteral("mean_frame"), image)
                             && w.addScalar(QStringLiteral("frame_count"), lightFrames) && addStats();
                    else
                        ok = w.addImage(QStringLiteral("frame"), image)
                             && w.addScalar(QStringLiteral("frame_index"), lightIndex) && addStats();
                    ok = ok && w.addScalar(QStringLiteral("img_noise"), noise)
                            && w.addString(QStringLiteral("source_file"), lightFile);
                    break;
                }
                if (kind == ExportKind::StackMat)
                    ok = w.addStack(QStringLiteral("light"), light, lightClass);
                else if (lightMean)
                    ok = w.addImage(QStringLiteral("light_mean"), image)
                         && w.addScalar(QStringLiteral("light_frame_count"), lightFrames) && addStats();
                else
                    ok = w.addImage(QStringLiteral("light_frame"), image)
                         && w.addScalar(QStringLiteral("frame_index"), lightIndex) && addStats();
                ok = ok && w.addScalar(QStringLiteral("img_noise"), noise)
                        && w.addString(QStringLiteral("source_file"), lightFile);
                break;
            case PanelRole::Dark:
                if (kind == ExportKind::StackMat)
                    ok = w.addStack(QStringLiteral("dark"), dark, darkClass);
                else if (darkMean)
                    ok = w.addImage(QStringLiteral("dark_mean"), image) && addStats();
                else
                    ok = w.addImage(QStringLiteral("dark_frame"), image)
                         && w.addScalar(QStringLiteral("frame_index"), darkIndex) && addStats();
                ok = ok && w.addScalar(QStringLiteral("img_noise"), noise)
                        && w.addScalar(QStringLiteral("dark_frame_count"), darkFrames)
                        && w.addString(QStringLiteral("source_file"), darkFile);
                break;
            case PanelRole::Calibrated:
                if (manualCal) {
                    // A calibrated image loaded from a file.
                    if (kind == ExportKind::StackMat)
                        ok = w.addStack(QStringLiteral("calibrated"), cal, calClass);
                    else
                        ok = w.addImage(QStringLiteral("calibrated_frame"), image)
                             && (calFrames < 2 || w.addScalar(QStringLiteral("frame_index"), calIndex)) && addStats();
                    ok = ok && w.addScalar(QStringLiteral("img_noise"), noise)
                            && w.addString(QStringLiteral("source_file"), calFile);
                    break;
                }
                if (kind == ExportKind::StackMat) {
                    // light(:, :, k) - dark image, for every k.
                    const std::vector<double> offset = processing::toColumnMajor(calibrated.dark);
                    ok = w.addDoubleStack(QStringLiteral("calibrated"), light.rows(), light.cols(), light.frameCount(),
                                          [&](int z, double* out) {
                                              if (corrected) {
                                                  const std::vector<double> f = processing::toColumnMajor(calibrated.frame(z));
                                                  std::copy(f.begin(), f.end(), out);
                                              } else {
                                                  processing::frameMinusOffset(light, z, offset.data(), out);
                                              }
                                          })
                         && w.addString(QStringLiteral("calibration"), stackFormula);
                } else {
                    ok = w.addImage(QStringLiteral("calibrated_frame"), image)
                         && w.addString(QStringLiteral("calibration"), frameFormula)
                         && (lightMean ? w.addScalar(QStringLiteral("light_frame_count"), lightFrames)
                                       : w.addScalar(QStringLiteral("frame_index"), lightIndex))
                         && addStats();
                }
                ok = ok && (darkMean || w.addScalar(QStringLiteral("dark_frame_index"), darkIndex))
                        && w.addScalar(QStringLiteral("img_noise"), noise)
                        && w.addScalar(QStringLiteral("dark_frame_count"), darkFrames)
                        && w.addString(QStringLiteral("light_file"), lightFile)
                        && w.addString(QStringLiteral("dark_file"), darkFile);
                if (corrected)
                    ok = ok && addCorrections(w, calibrated.maps, flatFile);
                break;
            }
            if (ok && kind == ExportKind::FrameMat && !processingApplied.isEmpty())
                ok = w.addString(QStringLiteral("processing"), processingApplied);
            if (!ok || !w.save(path))
                return w.errorString();
            return QString();
        },
        finish);
}

} // namespace iat
