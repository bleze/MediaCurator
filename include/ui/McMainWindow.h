#pragma once

#include <QHash>
#include <QIcon>
#include <QLabel>
#include <QListView>
#include <QMainWindow>
#include <QProgressBar>
#include <QPushButton>
#include <QSplitter>
#include <QStringList>
#include <QPointer>
#include <QThread>
#include <QTimer>

#include <functional>

#include "engine/CopyToFolderWorker.h"
#include "engine/DownloadClient.h"
#include "engine/HighscoreClient.h"
#include "scanner/ScanWorker.h"

class QMenu;
class QMenuBar;
class QPaintEvent;
class QProgressDialog;
class QSplashScreen;
class QSystemTrayIcon;

#ifdef Q_OS_WIN
struct ITaskbarList3;
#endif

namespace Mc {

class AnalyzeWorker;
class DeepDvScanWorker;
class EditionBackfillWorker;
class DvProfileBackfillWorker;
class JobQueue;
class LibraryLoader;
class McDownloadQueueBand;
class McDownloadQueueDialog;
class McDriveActivityIndicator;
class McFileListModel;
class McFilterPanel;
class McHighscoreBand;
class McHighscoreDialog;
class McJobPanel;
class McTitleBar;
class McWhatIfDialog;
class SimulateWorker;
class ScanWorker;
class UserProfile;
struct FileRecord;
struct StreamRecord;

class McMainWindow : public QMainWindow
{
	Q_OBJECT
public:
	explicit McMainWindow(QWidget* parent = nullptr);
	~McMainWindow() override;

	// main() hands off the splash; window stays hidden until dismissSplash().
	void attachSplash(QSplashScreen* splash, const QIcon& appIcon = {});

	// main() hands this off right after construction. closeEvent() invokes it the
	// moment it commits to actually closing — before the slow teardown below —
	// so the single-instance named pipe stops answering immediately instead of
	// staying alive for this process's entire (possibly multi-second) shutdown.
	// Otherwise a MediaCurator.exe launched by the update installer's finish page
	// while this process is still unwinding sees a "live" instance, silently pings
	// it, and exits — leaving nothing running until the user starts it manually.
	void setSingleInstanceLockReleaser(std::function<void()> releaser) { m_releaseSingleInstanceLock = std::move(releaser); }

	// Set once closeEvent() has actually accepted the close after the "Shut Down
	// After" job-wait path. main() checks this after app.exec() returns and only
	// then runs the OS shutdown command, so it never races our own teardown.
	bool shutdownRequested() const { return m_shutdownOnClose; }

	// Set when the self-update flow has a downloaded installer waiting to be
	// launched. main() checks this after app.exec() returns and the window is
	// destroyed, and only then calls UpdateChecker::launchInstaller() — the same
	// pattern as shutdownRequested() above, for the same reason: launching the
	// installer any earlier races this process's own file locks on
	// MediaCurator.exe/its DLLs.
	QString pendingInstallerPath() const { return m_pendingInstallerPath; }

	// True when closeEvent() gave up waiting on a background thread (e.g. a scan
	// blocked in a file call against a sleeping NAS) and left it running rather
	// than deleting it. main() must then end the process without running normal
	// static destruction underneath that thread.
	bool threadsAbandonedAtClose() const { return m_threadsAbandoned; }

	// Restores the window after minimizeToTray() hid it — also called by
	// main()'s single-instance handler when a second launch arrives while this
	// instance is hidden in the tray. Safe to call even if never minimized to
	// tray (falls back to a plain showNormal()/raise()/activateWindow()).
	void restoreFromTray();

protected:
	void closeEvent(QCloseEvent* event) override;
	void showEvent(QShowEvent* event) override;
	void changeEvent(QEvent* event) override;
	void paintEvent(QPaintEvent* event) override;
	void keyPressEvent(QKeyEvent* event) override;
	bool nativeEvent(const QByteArray& eventType, void* message, qintptr* result) override;

private slots:
	void dismissSplash();
	void completeStartup();
	void onScanFolder();
	void onScanLibrary();
	void onQuickScan();
	void onRemoveFolder();

	void onRefreshView();
	void onAnalyzeLibrary();
	void onQuickAnalyze();
	void onAnalyzeProgress(int current, int total, const QString& filename);
	void onAnalyzeJobProposed(qint64 fileId);
	void onAnalyzeFinished(int analyzed, int created);
	void onCopyCheckedFilesToFolder();
	void onCopyProgress(int current, int total, const QString& filename, int filePercent, int permille);
	void onCopyFinished(int copied, const QStringList& failures, int notCopied);
	void onAbout();
	void onDonate();
	void onSettings();
	void onShowPreview(qint64 fileId);
	void onSimulate();
	void onSimulateFinished(int analyzed, int filesAffected);
	void onCheckForUpdates();
	void onUpdateAvailable(QString version, QString htmlUrl, QString releaseNotes,
	                        QString installerUrl, bool silent);
	void onUpdateUpToDate(bool silent);
	void onUpdateCheckFailed(QString error, bool silent);
	void onUpdateDownloadProgress(qint64 received, qint64 total);
	void onUpdateDownloadFailed(QString error);
	void onUpdateInstallerReady(QString path);
	void onDownloadQueueChanged();
	void onDownloadsCompleted(QStringList names, QString providerId);

private:
	void setupUi();
	void setupActions();
	void setupTitleBar();
	void setupToolBar();
	void setupMenuBar();
	void setupStatusBar();
	void applyDarkBackgrounds();
	void startLibraryLoader();
	void startBackgroundLibraryLoad();
	// Delayed a few seconds past startup so it never competes with the initial
	// library load — see EditionBackfillWorker.
	void startEditionBackfill();
	// Same idea, but for files scanned before Dolby Vision profile detection
	// existed — see DvProfileBackfillWorker.
	void startDvProfileBackfill();
	void ensureOnScreen();
	void setNativeWindowBackground();
	void startScanRoots(const QStringList& roots, bool quickScan, bool silent = false);
	void enqueueScanRoot(const QString& root, bool quickScan);
	void createScanWorkerForGroup(int groupId, const QString& folderPath, bool quickScan);
	void onScanProgressForGroup(int groupId, int current, int total, const QString& currentFile);
	void onScanFinishedForGroup(int groupId, int scanned, int added, int updated, int failed,
	                            int skipped, int removed, ScanChangeList newFiles,
	                            ScanChangeList removedFiles);
	void stopAllScanWorkers(bool waitForThreads);
	void updateScanStatusLabel();
	[[nodiscard]] bool isScanning() const;
	void setScanningState(bool scanning, bool quickScan = false);
	void updateSavedLabel();
	void updateActionStates();         // enable/disable scan-lib and analyze based on roots + file count
	void updateJobPanelVisibility(bool forceShow = false);   // show/hide job panel based on whether any jobs exist
	// Selects + centers the file's library card (or its mega card), clearing library
	// filters only if they hide it. Returns false if the file isn't in the library.
	bool revealFileInLibrary(qint64 fileId);
	void updateRemuxStatusBar();
	void updateHighscoreVisibility();
	void updateDownloadQueueVisibility();
	void submitHighscoreIfDue();
	QString promptForHighscoreName(qint64 mb);
	void onHighscoreLeaderboardReady(QList<HighscoreEntry> entries);
	[[nodiscard]] qint64 currentReclaimedMb() const;
	void launchInDefaultPlayer(const QString& rawPath);
	bool analyzeSingleFile(qint64 fileId);
	void setSubtitleLanguage(const FileRecord& file, const StreamRecord& stream, const QString& langCode);
	void startDeepDolbyVisionScan(qint64 fileId, const QString& filePath, int streamIndex, int videoOrdinal);

	// Shared "remove from library" confirmation for the Remove Edition/Movie/File
	// actions. Widened so a long filename in `body` doesn't wrap across two lines
	// (see the .cpp for the QMessageBox-widening trick). `fileCount`/`folderCount`
	// pick singular/plural button labels; pass folderCount == 0 to omit the
	// Delete-Folder(s) button entirely (e.g. it would target a configured scan root).
	enum class RemoveFileChoice { Cancelled, RemoveFromLibrary, DeleteFiles, DeleteFolders };
	RemoveFileChoice showRemoveFileDialog(const QString& title, const QString& body,
	                                      int fileCount, int folderCount);
	// Appends "Copy N Checked File(s) to Folder…" (or "Add N … to Copy Queue…" while a
	// copy is running) to a context menu when at least one file is checked (see
	// McFileListModel::checkedFileIds) — shared by both the flat-view and mega-card
	// context menus. No-op (adds nothing) when the checked set is empty.
	void addCopyToFolderMenuAction(QMenu& menu);
	// Starts a copy worker on m_copyBacklog and empties it.
	void startCopyWorker();
#ifdef Q_OS_WIN
	void setTaskbarProgress(int value, int total = 100);
	void clearTaskbarProgress();
	void minimizeToTray();
	void updateTrayToolTip();
	// WM_NCCALCSIZE / WM_NCHITTEST handlers backing the custom titlebar — see
	// setupTitleBar(). Both called from nativeEvent() with the raw MSG*
	// (typed void* here so this header doesn't need <windows.h>); return true
	// if handled.
	bool handleNcCalcSize(void* msg, qintptr* result);
	bool handleNcHitTest(void* msg, qintptr* result);
	// DWM's animated maximize/minimize/restore transition assumes a normal
	// non-client frame; with it removed, the transition forces full live
	// repaints of the (heavy) central widget at every intermediate frame
	// instead of animating a cached bitmap like it does for native windows —
	// visibly slow on this app's list view. Disabling it makes those
	// transitions instant instead, which is the standard fix for custom-chrome
	// windows. Called once the HWND exists (dismissSplash()).
	void disableSystemMaximizeAnimation();
#endif

	// Actions (created once, shared between toolbar and menu)
	QAction*     m_actScanFolder    = nullptr;
	QAction*     m_actScanLibrary   = nullptr;
	QAction*     m_actQuickScan     = nullptr;
	QAction*     m_actLibraryFolders  = nullptr;
	QAction*     m_actAnalyze       = nullptr;
	QAction*     m_actQuickAnalyze  = nullptr;
	QAction*     m_actSimulate      = nullptr;
	QAction*     m_actSettings      = nullptr;
	QAction*     m_actRefresh       = nullptr;
	QAction*  m_actToggleQueue   = nullptr;
	QWidget*  m_menuQueueBtn     = nullptr;  // view-menu McQueueToggle for the queue toggle
	QAction*  m_actCheckUpdates  = nullptr;
	QAction*  m_actToggleHighscore = nullptr;
	QWidget*  m_menuHighscoreBtn   = nullptr;  // view-menu McQueueToggle for the highscore toggle
	QAction*  m_actToggleDownloadQueue = nullptr;
	QWidget*  m_menuDownloadQueueBtn   = nullptr;  // view-menu McQueueToggle for the download-queue toggle

	UserProfile*     m_profile      = nullptr;
	McFileListModel* m_listModel    = nullptr;
	QListView*       m_listView     = nullptr;
	McFilterPanel*   m_filterPanel  = nullptr;
	McJobPanel*      m_jobPanel     = nullptr;
	JobQueue*        m_jobQueue    = nullptr;
	QLabel*          m_statusLabel  = nullptr;
	QLabel*          m_savedLabel   = nullptr;
	QLabel*          m_moneyLabel   = nullptr;
	McDriveActivityIndicator* m_driveActivityIndicator = nullptr;
	QProgressBar*    m_progressBar  = nullptr;
	QProgressBar*    m_posterProgressBar   = nullptr;
	QPushButton*     m_btnCancelScan       = nullptr;
	QPushButton*     m_btnCancelAnalyze    = nullptr;
	QPushButton*     m_btnCancelSubtitles  = nullptr;
	QPushButton*     m_btnCancelSceneNfo   = nullptr;
	QPushButton*     m_btnCancelPosterRefresh = nullptr;
	QProgressBar*    m_copyProgressBar     = nullptr;
	QPushButton*     m_btnCancelCopy       = nullptr;
	QProgressDialog* m_updateProgressDlg   = nullptr;
	QSplitter*       m_splitter          = nullptr;
	// Cached manually-constructed menu bar — see setupTitleBar() for why the
	// parameterless menuBar() accessor must not be called anywhere once the
	// menu-widget slot holds our titlebar+menubar container instead of a bare
	// QMenuBar (QMainWindow::menuBar() would silently recreate/replace it).
	QMenuBar*        m_menuBar           = nullptr;
	struct ScanGroupState {
		QThread*    thread       = nullptr;
		ScanWorker* worker       = nullptr;
		QStringList pendingRoots;
		bool        quickScan    = false;
		int         progressCurrent = 0;
		QString     currentFile;
	};

	QHash<int, ScanGroupState> m_scanGroups;
	ScanChangeList   m_newFilesFound;   // accumulated across chained roots within one scan session
	ScanChangeList   m_removedFilesFound; // pruned from the DB across chained roots this session
	int              m_scannedSoFar = 0;   // files scanned in already-finished roots this session
	// Accumulated across chained roots this scan session — only an updated or removed
	// file can invalidate an existing job (see ScanWorker::deletePendingJobsForFile),
	// so the job panel only needs refreshing when either is nonzero. A pure "found new
	// files" scan (the common Quick Scan case) can skip re-rendering hundreds of
	// unrelated job cards entirely.
	int              m_updatedSoFar = 0;
	int              m_removedSoFar = 0;
	QTimer*          m_analyzeRefreshTimer = nullptr;
	// The three workers below are QPointers on purpose: each deletes itself
	// (finished -> deleteLater) on its own thread as that thread winds down,
	// and the queued destroyed -> "= nullptr" hook can't run while closeEvent()
	// is blocking the main thread in wait(). A raw pointer was left dangling
	// there and closeEvent() double-deleted it.
	QThread*         m_loadThread      = nullptr;
	QPointer<LibraryLoader>  m_loader;
	QThread*                 m_editionBackfillThread = nullptr;
	QPointer<EditionBackfillWorker>   m_editionBackfillWorker;
	QThread*                 m_dvBackfillThread = nullptr;
	QPointer<DvProfileBackfillWorker> m_dvBackfillWorker;
	QThread*         m_analyzeThread   = nullptr;
	AnalyzeWorker*   m_analyzeWorker   = nullptr;
	QThread*             m_copyThread      = nullptr;
	CopyToFolderWorker*  m_copyWorker      = nullptr;
	// Files picked while the previous worker was already winding down; a new worker
	// takes them over as soon as its thread has exited.
	QList<CopyToFolderWorker::Item> m_copyBacklog;
	bool                 m_closeOnCopyFinishPending = false;
	// Session-only "Copy to Folder" destination hint — deliberately never read from
	// or written to AppSettings/UserProfile, so it resets on every app restart.
	QString              m_lastCopyDestDir;
	QThread*         m_simulateThread  = nullptr;
	SimulateWorker*  m_simulateWorker  = nullptr;
	QThread*             m_deepDvScanThread = nullptr;
	DeepDvScanWorker*    m_deepDvScanWorker = nullptr;
	QProgressDialog*     m_deepDvScanDialog = nullptr;
	McWhatIfDialog*  m_whatIfDialog    = nullptr;
	int              m_analyzeJobCount     = 0;
	int              m_savedJobPanelHeight = 0;
	bool             m_jobPanelPinned     = false;
	bool             m_shutdownOnClose    = false;   // set by the "Quit && Shut Down" job-wait path
	QString          m_pendingInstallerPath;          // set by onUpdateInstallerReady(); see pendingInstallerPath()
	bool             m_threadsAbandoned   = false;   // see threadsAbandonedAtClose()
	// Shared by every thread closeEvent() stops: deletes it if it stopped within
	// timeoutMs, otherwise detaches it and sets m_threadsAbandoned.
	bool             stopThreadForClose(QThread* thread, int timeoutMs, const char* name);
	bool             m_closeOnJobFinishPending = false; // guards against stacking duplicate jobFinished->close() hooks
	bool             m_closeHandled       = false;   // true once closeEvent() has run its teardown once
	std::function<void()> m_releaseSingleInstanceLock;   // see setSingleInstanceLockReleaser()
	McHighscoreBand*   m_highscoreBand       = nullptr;
	McHighscoreDialog* m_highscoreDialog     = nullptr;
	QTimer*            m_highscoreDebounce   = nullptr;
	bool               m_highscoreBandPinned = false;
	bool               m_highscoreStartupCheckPending = false;   // recover an un-posted score once dreamlo's board is known
	QList<HighscoreEntry> m_lastHighscoreEntries;
	McDownloadQueueBand*   m_downloadQueueBand   = nullptr;
	McDownloadQueueDialog* m_downloadQueueDialog = nullptr;
	bool             m_downloadQueueBandPinned = false;
	bool             m_currentScanSilent   = false;   // suppresses scan-complete modals for auto-triggered scans
	bool             m_pendingAutoAnalyze  = false;   // set by onDownloadsCompleted(), consumed once the silent scan finishes
	bool             m_firstShowDone       = false;
	bool             m_startupCompleteDone = false;
	bool             m_splashDismissed     = false;
	bool             m_backgroundLoadStarted = false;
	bool             m_splitterRestored  = false;
	QSplashScreen*   m_splash            = nullptr;
	QIcon            m_startupIcon;
	QHash<qint64, QString> m_runningJobNames;
	QHash<qint64, int>     m_runningJobProgress;
	int              m_queuedAtStart   = 0;
#ifdef Q_OS_WIN
	ITaskbarList3*   m_taskbar = nullptr;
	void*            m_nativeBgBrush = nullptr;   // HBRUSH — deleted before replace / in dtor
	McTitleBar*      m_titleBar = nullptr;
	QSystemTrayIcon* m_trayIcon = nullptr;   // lazily created by minimizeToTray(), torn down by restoreFromTray()
#endif
};

} // namespace Mc
