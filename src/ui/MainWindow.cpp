#include "ui/MainWindow.h"

#include "ui/AboutDialog.h"
#include "ui/HsiWorkspace.h"
#include "ui/ModeSwitch.h"
#include "ui/SessionTab.h"
#include "ui/SettingsDialog.h"

#include <QAction>
#include <QApplication>
#include <QCloseEvent>
#include <QDialog>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QKeySequence>
#include <QMenuBar>
#include <QProcess>
#include <QProgressBar>
#include <QScreen>
#include <QSettings>
#include <QStatusBar>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QToolButton>

#include <algorithm>

namespace iat {

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent)
{
    setWindowTitle(tr("Image Analyzer Tool"));
    restoreWindowSize();

    m_tabs = new QTabWidget(this);
    m_tabs->setDocumentMode(true);
    m_tabs->setTabsClosable(true);
    m_tabs->setMovable(true);
    setCentralWidget(m_tabs);

    // Next to the tabs: [single image | three panels] switch for the current tab, and +.
    auto* corner = new QWidget(m_tabs);
    auto* cornerLayout = new QHBoxLayout(corner);
    cornerLayout->setContentsMargins(0, 0, 4, 0);
    cornerLayout->setSpacing(8);
    m_modeSwitch = new ModeSwitch(corner);
    cornerLayout->addWidget(m_modeSwitch, 0, Qt::AlignVCenter);
    connect(m_modeSwitch, &ModeSwitch::modeChanged, this, [this](LayoutMode mode) {
        if (SessionTab* t = currentTab())
            t->setLayoutMode(mode);
    });

    auto* addButton = new QToolButton(corner);
    addButton->setText(QStringLiteral("+"));
    addButton->setAutoRaise(true);
    addButton->setToolTip(tr("New tab (Ctrl+T)"));
    QFont f = addButton->font();
    f.setBold(true);
    f.setPointSizeF(f.pointSizeF() + 3);
    addButton->setFont(f);
    cornerLayout->addWidget(addButton, 0, Qt::AlignVCenter);
    m_tabs->setCornerWidget(corner, Qt::TopRightCorner);
    connect(addButton, &QToolButton::clicked, this, &MainWindow::newTab);
    connect(m_tabs, &QTabWidget::currentChanged, this, [this] { syncModeUi(false); });

    connect(m_tabs, &QTabWidget::tabCloseRequested, this, &MainWindow::closeTab);
    connect(m_tabs->tabBar(), &QTabBar::tabBarDoubleClicked, this, [this](int index) {
        if (index < 0)
            newTab();          // double-click on the empty part of the tab bar
        else
            renameTab(index);
    });

    createMenus();

    // A moving bar in the status bar while a tab reads, calculates, processes
    // or saves. It waits a moment, so quick work doesn't flash it.
    m_busyBar = new QProgressBar(this);
    m_busyBar->setObjectName(QStringLiteral("busyBar"));
    m_busyBar->setRange(0, 0);
    m_busyBar->setTextVisible(false);
    m_busyBar->setFixedSize(120, 10);
    m_busyBar->setToolTip(tr("Working…"));
    m_busyBar->setAccessibleName(tr("Working…"));
    m_busyBar->hide();
    statusBar()->addPermanentWidget(m_busyBar);
    m_busyDelay = new QTimer(this);
    m_busyDelay->setSingleShot(true);
    m_busyDelay->setInterval(300);
    connect(m_busyDelay, &QTimer::timeout, this, [this] { m_busyBar->setVisible(isBusy()); });

    newTab();
    statusBar()->showMessage(tr("Drop a .mat file, or one or more TIFF, PNG or JPG images, onto the panel. "
                                "For light, dark and calibrated frames, use the switch at the top right."));
}

// The size and position the window had when it was last closed; the first
// time, 1600 × 950 or what the screen has room for.
void MainWindow::restoreWindowSize()
{
    if (restoreGeometry(QSettings().value(QStringLiteral("windowGeometry")).toByteArray()))
        return;
    QSize size(1600, 950);
    if (const QScreen* s = screen())
        size = size.boundedTo(s->availableGeometry().size() - QSize(16, 40));  // room for the window frame
    resize(size);
}

void MainWindow::saveWindowSize()
{
    QSettings().setValue(QStringLiteral("windowGeometry"), saveGeometry());
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    saveWindowSize();
    QMainWindow::closeEvent(event);
}

void MainWindow::updateBusyBar()
{
    if (!isBusy()) {
        m_busyDelay->stop();
        m_busyBar->hide();
    } else if (!m_busyBar->isVisible() && !m_busyDelay->isActive()) {
        m_busyDelay->start();
    }
}

void MainWindow::createMenus()
{
    QMenu* file = menuBar()->addMenu(tr("&File"));

    QAction* newTabAction = file->addAction(tr("&New tab"), this, &MainWindow::newTab);
    newTabAction->setShortcut(QKeySequence::AddTab);

    file->addSeparator();
    // "Open image…" in single image mode, where the other two are disabled (syncModeUi).
    m_openLightAction = file->addAction(tr("Open &light frames…"), this, [this] {
        SessionTab* t = currentTab();
        if (t && t->isHyperspectral())
            t->hsiWorkspace()->openFileDialog();
        else if (t)
            t->openLightDialog();
    });
    m_openLightAction->setShortcut(QKeySequence(tr("Ctrl+L")));
    m_openDarkAction = file->addAction(tr("Open &dark frames…"), this, [this] {
        if (SessionTab* t = currentTab()) t->openDarkDialog();
    });
    m_openDarkAction->setShortcut(QKeySequence(tr("Ctrl+D")));
    m_openCalibratedAction = file->addAction(tr("Open &calibrated image…"), this, [this] {
        if (SessionTab* t = currentTab()) t->openCalibratedDialog();
    });

    // What they save depends on the tab's mode (syncModeUi): the single
    // image, the calibrated image, or the hyperspectral cube.
    file->addSeparator();
    auto addExport = [this, file](ExportKind kind) {
        return file->addAction(QString(), this, [this, kind] {
            if (SessionTab* t = currentTab()) t->exportCurrent(kind);
        });
    };
    m_exportDataAction = addExport(ExportKind::FrameMat);
    m_exportDataAction->setObjectName(QStringLiteral("exportData"));
    m_exportDataAction->setShortcut(QKeySequence(tr("Ctrl+S")));
    m_exportPictureAction = addExport(ExportKind::ImagePng);
    m_exportPictureAction->setObjectName(QStringLiteral("exportPicture"));
    m_exportPictureAction->setShortcut(QKeySequence(tr("Ctrl+Shift+S")));
    m_exportAllAction = addExport(ExportKind::StackMat);
    m_exportAllAction->setObjectName(QStringLiteral("exportAll"));

    file->addSeparator();
    QAction* closeTabAction = file->addAction(tr("&Close tab"), this, [this] { closeTab(m_tabs->currentIndex()); });
    closeTabAction->setShortcut(QKeySequence::Close);
    m_reopenAction = file->addAction(tr("Re&open closed tab"), this, &MainWindow::reopenTab);
    m_reopenAction->setObjectName(QStringLiteral("reopenTab"));
    m_reopenAction->setShortcut(QKeySequence(tr("Ctrl+Shift+T")));
    m_reopenAction->setEnabled(false);
    QAction* renameAction = file->addAction(tr("&Rename tab…"), this, [this] { renameTab(m_tabs->currentIndex()); });
    renameAction->setShortcut(QKeySequence(Qt::Key_F2));

    file->addSeparator();
    QAction* settings = file->addAction(tr("&Settings…"), this, &MainWindow::openSettings);
    settings->setShortcut(QKeySequence::Preferences);
    settings->setMenuRole(QAction::PreferencesRole);

    file->addSeparator();
    QAction* quit = file->addAction(tr("E&xit"), qApp, &QApplication::closeAllWindows);
    quit->setShortcut(QKeySequence::Quit);

    QMenu* help = menuBar()->addMenu(tr("&Help"));
    help->addAction(tr("&GitHub: %1").arg(AboutDialog::author()), this, [] { AboutDialog::openHomepage(); });
    help->addSeparator();
    help->addAction(tr("&About Image Analyzer Tool…"), this, [this] {
        AboutDialog dialog(this);
        dialog.exec();
    });
    help->addAction(tr("About &Qt"), qApp, &QApplication::aboutQt);
}

void MainWindow::openSettings()
{
    SettingsDialog dialog(this);
    if (dialog.exec() != QDialog::Accepted || !dialog.restartRequested())
        return;
    // The language is applied at start-up: start the app again and close this one.
    saveWindowSize();  // before the new window reads it
    if (QProcess::startDetached(QCoreApplication::applicationFilePath(), QStringList()))
        QApplication::quit();
    else
        statusBar()->showMessage(tr("Could not restart. Close the app and open it again to change the language."));
}

SessionTab* MainWindow::newTab()
{
    auto* tab = new SessionTab(m_tabs);
    // The hyperspectral workspace can take the images of every tab.
    tab->setImportProvider([this] {
        QList<ImportCandidate> all;
        for (int i = 0; i < m_tabs->count(); ++i)
            if (auto* t = qobject_cast<SessionTab*>(m_tabs->widget(i)))
                all << t->importCandidates(m_tabs->tabText(i));
        return all;
    });
    const int index = m_tabs->addTab(tab, tr("Session %1").arg(++m_tabCounter));
    m_tabs->setCurrentIndex(index);
    connect(tab, &SessionTab::statusMessage, this, [this, tab](const QString& msg) {
        if (tab != m_closedTab)
            statusBar()->showMessage(msg, 8000);
    });
    connect(tab, &SessionTab::busyChanged, this, &MainWindow::updateBusyBar);
    connect(tab, &SessionTab::layoutModeChanged, this, [this, tab] {
        if (tab == currentTab())
            syncModeUi(true);
    });
    syncModeUi(false);
    return tab;
}

void MainWindow::syncModeUi(bool animate)
{
    const SessionTab* tab = currentTab();
    if (!tab)
        return;
    const bool single = tab->isSingleImage();
    const bool hsi = tab->isHyperspectral();
    m_modeSwitch->setMode(tab->layoutMode(), animate);
    m_openLightAction->setText(hsi ? tr("Open raw &mosaic or cube…") : single ? tr("Open &image…") : tr("Open &light frames…"));
    m_openDarkAction->setEnabled(!single && !hsi);
    m_openCalibratedAction->setEnabled(!single && !hsi);
    m_exportDataAction->setText(hsi      ? tr("Sav&e cube…")
                                : single ? tr("Sav&e image on display as .mat…")
                                         : tr("Sav&e calibrated image as .mat…"));
    m_exportPictureAction->setText(hsi      ? tr("Save &view as PNG…")
                                   : single ? tr("Save image as &PNG…")
                                            : tr("Save calibrated image as &PNG…"));
    m_exportAllAction->setText(hsi      ? tr("Save spec&tra as CSV…")
                               : single ? tr("Save &all frames as .mat…")
                                        : tr("Save &all calibrated frames as .mat…"));
}

void MainWindow::closeTab(int index)
{
    QWidget* w = m_tabs->widget(index);
    if (!w)
        return;
    const QString name = m_tabs->tabText(index);
    m_tabs->removeTab(index);
    auto* tab = qobject_cast<SessionTab*>(w);
    if (tab && tab->hasContent()) {
        // Kept, hidden, until another tab with data is closed.
        if (m_closedTab)
            m_closedTab->deleteLater();
        m_closedTab = tab;
        m_closedName = name;
        m_closedIndex = index;
        for (QDialog* dialog : tab->findChildren<QDialog*>())
            dialog->close();  // the panels' image processing windows
        m_reopenAction->setEnabled(true);
        statusBar()->showMessage(tr("Closed “%1”. File → Reopen closed tab (Ctrl+Shift+T) brings it back.").arg(name), 8000);
    } else {
        w->deleteLater();
    }
    if (m_tabs->count() == 0)
        newTab();
    updateBusyBar();
}

void MainWindow::reopenTab()
{
    if (!m_closedTab)
        return;
    SessionTab* tab = m_closedTab;
    m_closedTab = nullptr;
    m_reopenAction->setEnabled(false);
    m_tabs->setCurrentIndex(m_tabs->insertTab(std::min(m_closedIndex, m_tabs->count()), tab, m_closedName));
    syncModeUi(false);
    updateBusyBar();
}

void MainWindow::renameTab(int index)
{
    if (index < 0 || index >= m_tabs->count())
        return;
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("Rename tab"), tr("Tab name:"), QLineEdit::Normal,
                                               m_tabs->tabText(index), &ok);
    if (ok && !name.trimmed().isEmpty())
        m_tabs->setTabText(index, name.trimmed());
}

SessionTab* MainWindow::currentTab() const
{
    return qobject_cast<SessionTab*>(m_tabs->currentWidget());
}

bool MainWindow::isBusy() const
{
    for (int i = 0; i < m_tabs->count(); ++i)
        if (auto* t = qobject_cast<SessionTab*>(m_tabs->widget(i)); t && t->isBusy())
            return true;
    return false;
}

} // namespace iat
