#pragma once

#include <QMainWindow>
#include <QPointer>
#include <QString>

class QAction;
class QProgressBar;
class QTabWidget;
class QTimer;

namespace iat {

class ModeSwitch;
class SessionTab;

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(QWidget* parent = nullptr);

    SessionTab* currentTab() const;
    bool isBusy() const;
    // The single image / three panels switch next to the tabs. It shows and
    // changes the mode of the current tab; every tab has its own mode.
    ModeSwitch* modeSwitch() const { return m_modeSwitch; }

public slots:
    SessionTab* newTab();
    // Closes a tab. The last closed tab that held data is kept until another
    // one is closed, so reopenTab() can bring it back as it was.
    void closeTab(int index);
    void reopenTab();

protected:
    void closeEvent(QCloseEvent* event) override;

private:
    void renameTab(int index);
    void createMenus();
    void openSettings();
    void restoreWindowSize();
    void saveWindowSize();
    // Shows the moving bar in the status bar while any tab is working.
    void updateBusyBar();
    // Brings the switch and the File menu in line with the current tab's mode.
    void syncModeUi(bool animate);

    QTabWidget* m_tabs = nullptr;
    ModeSwitch* m_modeSwitch = nullptr;
    QAction* m_openLightAction = nullptr;
    QAction* m_openDarkAction = nullptr;
    QAction* m_openCalibratedAction = nullptr;
    QAction* m_exportDataAction = nullptr;
    QAction* m_exportPictureAction = nullptr;
    QAction* m_exportAllAction = nullptr;
    QAction* m_reopenAction = nullptr;
    QPointer<SessionTab> m_closedTab;  // for reopenTab()
    QString m_closedName;
    int m_closedIndex = 0;
    QProgressBar* m_busyBar = nullptr;
    QTimer* m_busyDelay = nullptr;
    int m_tabCounter = 0;
};

} // namespace iat
