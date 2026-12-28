#include "ui/McMainWindow.h"
#include <nlohmann/json.hpp>
#include "core/AppSettings.h"
#include "ui/ImdbSearchDialog.h"
#include "ui/McFilterPanel.h"
#include "donate/McDonateDialog.h"
#include "ui/McDownloadQueueBand.h"
#include "ui/McDownloadQueueDialog.h"
#include "ui/McHighscoreBand.h"
#include "ui/McHighscoreDialog.h"
#include "ui/McManageFoldersDialog.h"
#include "ui/SvgIcon.h"
#include "ui/FileReveal.h"
#include "core/DriveActivityMonitor.h"
#include "ui/McCardDelegate.h"
#include "ui/McDriveActivityIndicator.h"
#include "ui/McFileCardDelegate.h"
#include "ui/McFileListModel.h"
#include "ui/McJobListModel.h"
#include "ui/McLanguageFlags.h"
#include "ui/McTrackContextMenu.h"
#include "ui/McJobPanel.h"
#include "ui/McLegendDialog.h"
#include "ui/McOnboardingDialog.h"
#include "ui/McPreviewDialog.h"
#include "ui/McJobReviewDialog.h"
#include "ui/McScanCompleteDialog.h"
#include "ui/McSettingsDialog.h"
#include "ui/McTitleBar.h"
#include "engine/ActionEngine.h"
#include "engine/AnalyzeWorker.h"
#include "engine/DeepDvScanWorker.h"
#include "engine/TrackFlagService.h"
#include "engine/DownloadClientRegistry.h"
#include "engine/HighscoreClient.h"
#include "engine/SimulateWorker.h"
#include "ui/McWhatIfDialog.h"
#include "engine/JobQueue.h"
#include "engine/OpenSubtitlesClient.h"
#include "ui/McSubtitleDownloadDialog.h"
#include "engine/SrrdbClient.h"
#include "ui/McSceneNfoDownloadDialog.h"
#include "ui/McSceneNfoDialog.h"
#include "ui/McCalibrationDialog.h"
#include "engine/PosterManager.h"
#include "engine/SubtitleManager.h"
#include "engine/RuleEngine.h"
#include "engine/TrackDecision.h"
#include "scanner/NfoParser.h"
#include "scanner/OriginalLanguageDetector.h"
#include "scanner/ScanWorker.h"
#include "scanner/EditionBackfillWorker.h"
#include "scanner/DvProfileBackfillWorker.h"
#include "core/DatabaseManager.h"
#include "core/DownloadIntegrationSettings.h"
#include "core/ExternalTools.h"
#include "core/LibraryLoader.h"
#include "core/StorageGroupSettings.h"
#include "core/StoragePriceService.h"
#include "core/UpdateChecker.h"
#include "core/UserProfile.h"

#ifdef Q_OS_WIN
#include <shobjidl.h>
#include <windows.h>
#include <dwmapi.h>
#endif

#include <QAbstractItemView>
#include <QComboBox>
#include <QDateTime>
#include <QLocale>
#include <QShowEvent>
#include <QPaintEvent>
#include <QSplashScreen>
#include <QStandardPaths>
#include <QTextStream>
#include <QTimer>
#include <functional>
#include <QAction>
#include <QApplication>
#include <QEventLoop>
#include <QClipboard>
#include <QIcon>
#include <QLineEdit>
#include <QCursor>
#include <QCloseEvent>
#include <QKeyEvent>
#include <QDesktopServices>
#include <QDir>
#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QTextBrowser>
#include <QTextDocument>
#include <QListView>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QProgressDialog>
#include <QProgressBar>
#include <QGuiApplication>
#include <QWindow>
#include <QScreen>
#include <QSettings>
#include <QSplitter>
#include <QDialog>
#include <QDialogButtonBox>
#include <QPushButton>
#include <QStatusBar>
#include <QColor>
#include <QDebug>
#include <QPainter>
#include <QPalette>
#include <QToolBar>
#include <QToolButton>
#include <QUrl>
#include <QWidgetAction>
#include <QVBoxLayout>
#include <QRandomGenerator>
#include <QStandardPaths>
#include <QSvgRenderer>
#include <QSystemTrayIcon>
#include <algorithm>
#include <utility>
#include <QtConcurrent>

namespace {

// Temporary instrumentation for the "auto-update finish-page Run checkbox
// doesn't restart the app" regression (2026-07-23) — see the matching helper
// in main.cpp. Gated on MC_DEBUG_LOG so it's silent in shipped installs.
// Remove once the root cause is confirmed.
void logRestartDebug(const QString& line)
{
	if (!qEnvironmentVariableIsSet("MC_DEBUG_LOG")) return;
	static const QString logPath = QStandardPaths::writableLocation(QStandardPaths::TempLocation)
	                                + QStringLiteral("/MediaCurator-restart_debug.log");
	QFile f(logPath);
	if (f.open(QIODevice::Append | QIODevice::Text)) {
		QTextStream ts(&f);
		ts << QDateTime::currentDateTime().toString(Qt::ISODate) << "  " << line << "\n";
	}
}

// Best title to pre-fill the TMDB search dialog for a given file.
// If the file sits alone in its folder the folder name is almost always cleaner
// than the encoded filename.  When multiple movies share a folder, prefer the
// title embedded in the container tags; fall back to parsing the filename.
static QString smartSuggestedTitle(const Mc::FileRecord& file)
{
	// From the DB, not a folder listing — pre-filling a search box isn't worth spinning up the NAS.
	const QDir folder = QFileInfo(file.path).dir();
	const int videoCount = Mc::DatabaseManager::instance().fileCountInFolder(folder.path());
	if (videoCount == 1)
		return folder.dirName();
	if (!file.containerTitle.isEmpty()) {
		const QString stemmed = QFileInfo(file.path).completeBaseName();
		if (file.containerTitle.compare(stemmed, Qt::CaseInsensitive) != 0)
			return file.containerTitle;
	}
	return Mc::NfoParser::titleFromFilename(file.filename);
}

// Short card-style label for the status bar while a job is running.
static QString jobStatusLabel(const Mc::JobDisplayRecord& rec)
{
	if (!rec.displayTitle.isEmpty()) {
		return rec.displayYear > 0
		    ? QStringLiteral("%1 (%2)").arg(rec.displayTitle).arg(rec.displayYear)
		    : rec.displayTitle;
	}
	const QString stemmed = QFileInfo(rec.filePath).completeBaseName();
	if (!rec.containerTitle.isEmpty()
	    && rec.containerTitle.compare(stemmed, Qt::CaseInsensitive) != 0)
		return rec.containerTitle;
	const QString folder = QFileInfo(rec.filePath).dir().dirName();
	return folder.isEmpty() ? rec.filename : folder;
}

// Streams that will actually remain on disk once already-decided removals are applied —
// a pending job's kept-tracks list if one exists, otherwise a library-level forced
// removal that hasn't been turned into a job yet. Subtitle coverage checks must run
// against this set, not the raw file contents, otherwise a track the user has toggled
// off (e.g. an unwanted PGS CC) still counts as covering that language and blocks
// downloading a replacement.
static QList<Mc::StreamRecord> streamsRemainingForFile(qint64 fileId,
                                                        const QList<Mc::StreamRecord>& allStreams,
                                                        Mc::McFileListModel* listModel)
{
	if (const auto job = Mc::DatabaseManager::instance().activeJobForFile(fileId))
		return Mc::McJobListModel::computeKeptStreams(allStreams, job->commandArgsJson);

	const QSet<int> forcedRemovals = listModel->forcedRemovalsFor(fileId);
	if (forcedRemovals.isEmpty())
		return allStreams;

	QList<Mc::StreamRecord> kept;
	for (const auto& s : allStreams)
		if (!forcedRemovals.contains(s.streamIndex))
			kept << s;
	return kept;
}


// Menu toggle widget that draws its own hover (full row) and checked indicator (inset pill).
// Not Q_OBJECT — uses std::function callback instead of signals.
class McQueueToggle final : public QWidget
{
public:
	std::function<void(bool)> onToggled;

	McQueueToggle(const QIcon& icon, const QString& text,
	              QColor hoverColor, QColor checkedColor, QColor checkedHoverColor,
	              QWidget* parent = nullptr)
	    : QWidget(parent)
	    , m_icon(icon), m_text(text)
	    , m_hoverColor(hoverColor)
	    , m_checkedColor(checkedColor)
	    , m_checkedHoverColor(checkedHoverColor)
	{
		setAutoFillBackground(true);
		setAttribute(Qt::WA_Hover);
		setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
	}

	void setChecked(bool on) { if (m_checked != on) { m_checked = on; update(); } }
	bool isChecked() const { return m_checked; }

protected:
	void paintEvent(QPaintEvent*) override
	{
		QPainter p(this);
		p.setRenderHint(QPainter::Antialiasing);
		const QRect r = rect();
		const bool enabled = isEnabled();

		// Full-row hover fill — always drawn first so the pill sits on top of it
		if (m_hovered && enabled)
			p.fillRect(r, m_hoverColor);

		// Checked pill: inset 1px top/bottom, 2px left/right — brighter when hovered
		if (m_checked) {
			p.setPen(Qt::NoPen);
			p.setBrush(m_hovered && enabled ? m_checkedHoverColor : m_checkedColor);
			if (!enabled) p.setOpacity(0.4);
			p.drawRoundedRect(QRectF(r).adjusted(2.0, 1.0, -2.0, -1.0), 3.0, 3.0);
			p.setOpacity(1.0);
		}

		// Icon (16×16, left-aligned with 8px left padding)
		constexpr int kIconW   = 16;
		constexpr int kLeftPad = 8;
		constexpr int kGap     = 5;
		const QRect iconRect(kLeftPad, (r.height() - kIconW) / 2, kIconW, kIconW);
		if (!enabled) p.setOpacity(0.4);
		m_icon.paint(&p, iconRect);

		// Text
		p.setPen(palette().color(enabled ? QPalette::Active : QPalette::Disabled, QPalette::Text));
		p.setFont(font());
		const QRect textRect = r.adjusted(kLeftPad + kIconW + kGap, 0, -kLeftPad, 0);
		p.drawText(textRect, Qt::AlignLeft | Qt::AlignVCenter, m_text);
		if (!enabled) p.setOpacity(1.0);
	}

	void enterEvent(QEnterEvent*) override { m_hovered = true;  update(); }
	void leaveEvent(QEvent*)      override { m_hovered = false; update(); }

	void changeEvent(QEvent* e) override
	{
		QWidget::changeEvent(e);
		if (e->type() == QEvent::EnabledChange) update();
	}

	void mousePressEvent(QMouseEvent* e) override
	{
		if (!isEnabled()) return;
		if (e->button() == Qt::LeftButton) {
			m_checked = !m_checked;
			update();
			if (onToggled) onToggled(m_checked);
		}
	}

	QSize sizeHint() const override
	{
		const int w = 8 + 16 + 5 + fontMetrics().horizontalAdvance(m_text) + 8;
		return { w, fontMetrics().height() + 8 };
	}

private:
	QIcon    m_icon;
	QString  m_text;
	QColor   m_hoverColor;
	QColor   m_checkedColor;
	QColor   m_checkedHoverColor;
	bool     m_hovered = false;
	bool     m_checked = false;
};

// Deletes sidecar files that share the video's base filename (subtitles,
// .nfo, thumbnails, etc.) — e.g. "Movie.srt"/"Movie.en.srt"/"Movie.nfo"
// alongside "Movie.mkv" — so removing a file from disk doesn't leave orphaned
// sidecars behind. Best-effort: failures are silently ignored, same as the
// QFile::remove() call for the main file this runs alongside.
static void removeSidecarFiles(const QString& videoPath)
{
	const QFileInfo info(videoPath);
	const QDir dir = info.dir();
	const QString base = info.completeBaseName();
	if (base.isEmpty()) return;
	// Matched via a literal prefix rather than a QDir glob filter — release
	// names routinely contain '[', ']', or '?' (e.g. "Movie (2020) [1080p].mkv"),
	// which the glob matcher treats as wildcard metacharacters, so a pattern
	// built from the raw name silently matched nothing and left sidecars behind.
	const QString prefix = base + QChar(u'.');
	const QStringList entries = dir.entryList(QDir::Files);
	for (const QString& entry : entries) {
		if (entry.compare(info.fileName(), Qt::CaseInsensitive) == 0) continue;
		if (!entry.startsWith(prefix, Qt::CaseInsensitive)) continue;
		QFile::remove(dir.filePath(entry));
	}
}

// The library/DB row for a deleted file is already gone by the time this runs
// (DatabaseManager::deleteFile committed first) — the actual disk removal is
// best-effort and was always fire-and-forget (failures silently ignored), so
// there is nothing for the caller to wait on. Running it on the UI thread,
// though, meant a spun-down NAS share's wake-up delay (or a stalled SMB
// reconnect) froze the entire window for as long as the share took to
// respond — observed hangs of several minutes. QtConcurrent::run moves the
// QFile::remove()/directory scan off the UI thread so the app stays
// responsive while the share wakes up.
static void deleteFileAndSidecarsAsync(const QString& videoPath)
{
	(void)QtConcurrent::run([videoPath] {
		Mc::DriveActivityMonitor::touchPath(videoPath, QStringLiteral("Deleting file from disk"));
		// Stat before removing — after QFile::remove() the size is gone, and a
		// stat can itself be slow to fail on a stale/unmounted share, so it
		// happens here on the worker thread rather than blocking the caller.
		const qint64 sizeBytes = QFileInfo(videoPath).size();
		QFile::remove(videoPath);
		removeSidecarFiles(videoPath);
		// A sleeping NAS can take a while to wake — re-touch so the fade starts when it went idle.
		Mc::DriveActivityMonitor::touchPath(videoPath, QStringLiteral("Deleting file from disk"));

		if (sizeBytes > 0) {
			QMetaObject::invokeMethod(qApp, [sizeBytes] {
				Mc::StoragePriceService::instance().recordManualDeletion(sizeBytes);
			}, Qt::QueuedConnection);
		}
	});
}

// True if `folder` is itself one of the user's configured scan roots. "Delete
// this movie's folder" must never be able to mean "delete my whole library" —
// normalizedRoot() matches the same case-folding/separator rules the scan-root
// list itself is stored with.
static bool isConfiguredScanRoot(const QString& folder)
{
	const QString norm = Mc::StorageGroupSettings::normalizedRoot(folder);
	const QStringList roots = Mc::AppSettings::instance().value("scan/roots").toStringList();
	for (const QString& r : roots) {
		if (Mc::StorageGroupSettings::normalizedRoot(r) == norm) return true;
	}
	return false;
}

// Deletes each folder in `folderPaths` recursively — sidecars, posters, and any
// other editions/extras inside go with it — then records `totalBytes` as
// reclaimed. Same off-UI-thread reasoning as deleteFileAndSidecarsAsync() above.
static void deleteFoldersAsync(const QStringList& folderPaths, qint64 totalBytes)
{
	(void)QtConcurrent::run([folderPaths, totalBytes] {
		for (const QString& folder : folderPaths) {
			Mc::DriveActivityMonitor::touchPath(folder, QStringLiteral("Deleting folder from disk"));
			QDir(folder).removeRecursively();
			Mc::DriveActivityMonitor::touchPath(folder, QStringLiteral("Deleting folder from disk"));
		}

		if (totalBytes > 0) {
			QMetaObject::invokeMethod(qApp, [totalBytes] {
				Mc::StoragePriceService::instance().recordManualDeletion(totalBytes);
			}, Qt::QueuedConnection);
		}
	});
}

// Repaint the full widget tree synchronously so the first visible frame is
// already drawn — QListView delegates and other children don't paint until
// explicitly repainted while the top-level window is still invisible.
static void flushWidgetRepaints(QWidget* root)
{
	if (!root)
		return;
	root->ensurePolished();
	root->repaint();
	for (QObject* child : root->children()) {
		if (auto* w = qobject_cast<QWidget*>(child))
			flushWidgetRepaints(w);
	}
}

// Hands the metadata dialog the file's current TMDB match and its clear logo, so
// the mini card shows the poster/fanart/logo actually in use. The logo only
// counts when it was resolved for the current match (same rule as the card list).
static void applyExistingTmdb(Mc::ImdbSearchDialog& dlg, qint64 fileId)
{
	const Mc::TmdbExtrasState st = Mc::DatabaseManager::instance().tmdbExtrasState(fileId);
	dlg.setExistingTmdb(st.tmdbId, st.logoTmdbId == st.tmdbId ? st.logoPath : QString{});
}

} // anonymous namespace

namespace Mc {

McMainWindow::McMainWindow(QWidget* parent)
	: QMainWindow(parent)
{
	// Keep the native HWND off-screen until dismissSplash() has painted the
	// backing store — otherwise Windows shows a white client area at restored
	// geometry while the constructor blocks on library load.
	setAttribute(Qt::WA_DontShowOnScreen, true);
	setAttribute(Qt::WA_OpaquePaintEvent, true);

	setWindowTitle("MediaCurator");
	setMinimumSize(900, 600);

	QSettings s(Mc::AppSettings::geometryFilePath(), QSettings::IniFormat);
	const bool firstLaunch = !s.contains("mainWindow/geometry");
	if (!firstLaunch) {
		restoreGeometry(s.value("mainWindow/geometry").toByteArray());
		restoreState(s.value("mainWindow/state").toByteArray());
		// Never start hidden/minimized — dismissSplash() must be able to showNormal().
		setWindowState(windowState() & ~Qt::WindowMinimized);
	}
	// Splitter state is restored after setupUi() creates m_splitter

	m_profile  = new UserProfile(this);
	m_profile->load();

	m_jobQueue = new JobQueue(this);
	m_jobQueue->setWriteJobLog(m_profile->writeJobLog());
	m_jobQueue->setMergeSidecarSubtitles(m_profile->mergeSidecarSubtitles());
	m_jobQueue->setUseLocalStaging(m_profile->useLocalStaging());
	m_jobQueue->setLocalStagingDir(m_profile->localStagingDir());
	m_jobQueue->setDetectSubtitleLanguage(m_profile->detectSidecarSubtitleLanguage());

	connect(m_profile, &UserProfile::profileChanged, this, [this]() {
		m_jobQueue->setWriteJobLog(m_profile->writeJobLog());
		m_jobQueue->setMergeSidecarSubtitles(m_profile->mergeSidecarSubtitles());
		m_jobQueue->setUseLocalStaging(m_profile->useLocalStaging());
		m_jobQueue->setLocalStagingDir(m_profile->localStagingDir());
		m_jobQueue->setDetectSubtitleLanguage(m_profile->detectSidecarSubtitleLanguage());
		PosterManager::instance().setTmdbApiKey(m_profile->tmdbApiKey());
		PosterManager::instance().setWriteNfoFiles(m_profile->writeNfoFiles());
		PosterManager::instance().setClearLogosEnabled(m_profile->showClearLogos());
		PosterManager::instance().setUnderstoodLanguages(m_profile->understoodLanguages());
		PosterManager::instance().setRetryCooldownDays(m_profile->subtitleRetryCooldownDays());
		const bool tmdbConfigured = !m_profile->tmdbApiKey().isEmpty();
		if (auto* d = qobject_cast<McFileCardDelegate*>(m_listView->itemDelegate())) {
			d->setTmdbConfigured(tmdbConfigured);
			d->setClearLogosEnabled(m_profile->showClearLogos());
		}
		m_jobPanel->setTmdbConfigured(tmdbConfigured);
		m_jobPanel->setClearLogosEnabled(m_profile->showClearLogos());
		m_jobPanel->setDownloadSceneNfoEnabled(m_profile->downloadSceneNfoEnabled());
		SubtitleManager::instance().setCredentials(m_profile->openSubtitlesApiKey(),
		                                            m_profile->openSubtitlesUsername(),
		                                            m_profile->openSubtitlesPassword());
		SubtitleManager::instance().setEnabled(m_profile->autoDownloadSubtitles());
		SubtitleManager::instance().setUnderstoodLanguages(m_profile->understoodLanguages());
		SubtitleManager::instance().setDetectSubtitleLanguage(m_profile->detectSidecarSubtitleLanguage());
		SubtitleManager::instance().setEditionTokens(m_profile->editionTokens());
		SubtitleManager::instance().setComputeMovieHash(m_profile->computeSubtitleMovieHash());
		SubtitleManager::instance().setRetryCooldownDays(m_profile->subtitleRetryCooldownDays());
		SceneNfoManager::instance().setEnabled(
			m_profile->downloadSceneNfoEnabled() && m_profile->autoDownloadSceneNfo());
		SceneNfoManager::instance().setWriteNfoFiles(m_profile->writeNfoFiles());
		SceneNfoManager::instance().setRetryCooldownDays(m_profile->subtitleRetryCooldownDays());
	});

	m_savedJobPanelHeight = AppSettings::instance().value("mainWindow/jobPanelHeight", 0).toInt();
	m_jobPanelPinned     = AppSettings::instance().value("mainWindow/queueHidden",    false).toBool();
	m_highscoreBandPinned = AppSettings::instance().value("mainWindow/highscoreHidden", false).toBool();
	m_downloadQueueBandPinned = AppSettings::instance().value("mainWindow/downloadQueueHidden", false).toBool();

	setupActions();
	setupTitleBar();
	setupUi();
	m_jobPanel->setVisible(false);   // hidden until we know there are jobs
	{
		const int saved = AppSettings::instance().value("library/sortOrder", McFilterPanel::SortByName).toInt();
		const int idx   = m_filterPanel->sortCombo()->findData(saved);
		if (idx > 0) {
			m_filterPanel->sortCombo()->setCurrentIndex(idx);
			// setCurrentIndex above predates the sortOrderChanged connection made
			// later in the constructor, so it won't reach the delegate on its own.
			if (auto* d = qobject_cast<McFileCardDelegate*>(m_listView->itemDelegate()))
				d->setActiveDateSortOrder(saved);
		}
	}
	if (const QByteArray sp = s.value("mainWindow/splitter").toByteArray(); !sp.isEmpty()) {
		m_splitter->restoreState(sp);
		m_splitterRestored = true;
	} else {
		m_splitter->setSizes({ 600, 600 });
	}

	if (firstLaunch) {
		if (QScreen* screen = QGuiApplication::primaryScreen()) {
			const QRect avail = screen->availableGeometry();
			setGeometry(avail.adjusted(50, 50, -50, -50));
		}
	}
	setupToolBar();
	setupMenuBar();
	setupStatusBar();

	connect(m_jobQueue, &JobQueue::fileRescanned,
	        m_listModel, &McFileListModel::reloadFile);
	connect(m_jobQueue, &JobQueue::fileRescanned,
	        this, [this](qint64 fid) {
		if (auto* d = qobject_cast<McFileCardDelegate*>(m_listView->itemDelegate()))
			d->invalidateSizeCacheFor(fid);
		PosterManager::instance().enqueue(fid);
		SubtitleManager::instance().enqueue(fid);
	});
	// After a track-mismatch re-analyze rescan completes, auto-analyze just that file
	// so the user doesn't have to manually click Analyze Library.
	connect(m_jobQueue, &JobQueue::fileNeedsReanalysis,
	        this, [this](qint64 fileId) {
		if (m_analyzeThread) return;  // full analysis running — it'll cover this file
		const bool created = analyzeSingleFile(fileId);
		const bool hasExistingJob = DatabaseManager::instance().activeJobForFile(fileId).has_value();
		if (created || hasExistingJob) {
			m_jobPanel->refresh();
			m_listModel->refreshJobFilter();
		}
		if (created) {
			updateJobPanelVisibility(/*forceShow=*/true);
			m_jobPanel->scrollToFileJob(fileId);
		}
	});

	m_analyzeRefreshTimer = new QTimer(this);
	m_analyzeRefreshTimer->setSingleShot(true);
	m_analyzeRefreshTimer->setInterval(300);
	connect(m_analyzeRefreshTimer, &QTimer::timeout, this, [this] {
		m_jobPanel->refresh();
		m_listModel->refreshJobFilter();
	});

	connect(m_jobQueue, &JobQueue::jobStarted, this, [this](qint64 jobId) {
		const auto rec = DatabaseManager::instance().jobDisplayRecordById(jobId);
		if (rec)
			m_runningJobNames.insert(jobId, jobStatusLabel(*rec));
		m_runningJobProgress.insert(jobId, 0);
		m_queuedAtStart = DatabaseManager::instance().queuedJobCount();
		updateRemuxStatusBar();
	});

	connect(m_jobQueue, &JobQueue::progressChanged, this, [this](qint64 jobId, int pct) {
		m_runningJobProgress.insert(jobId, pct);
		updateRemuxStatusBar();
	});

	// A single-job cancel (JobQueue::cancelJob) sends one job back to "queued"
	// without emitting allFinished (other jobs may still be running), so this is
	// the only place that job's entry gets dropped from the running-jobs maps.
	// A bulk cancel() also emits jobRequeued for each job it stops, but that's
	// immediately followed by allFinished(), which does its own full clear —
	// this handler still runs first and is harmless in that case.
	connect(m_jobQueue, &JobQueue::jobRequeued, this, [this](qint64 jobId) {
		m_runningJobNames.remove(jobId);
		m_runningJobProgress.remove(jobId);
		if (!m_runningJobNames.isEmpty()) {
			updateRemuxStatusBar();
		} else {
			m_progressBar->setRange(0, 100);
			m_progressBar->setVisible(false);
			m_progressBar->setValue(0);
			m_statusLabel->setText(tr("Stopped — %1 job(s) queued")
			                       .arg(DatabaseManager::instance().queuedJobCount()));
#ifdef Q_OS_WIN
			clearTaskbarProgress();
#endif
		}
	});

	connect(m_jobQueue, &JobQueue::jobFinished, this, [this](qint64 jobId, bool success, qint64) {
		updateSavedLabel();
		const QString failedName = m_runningJobNames.value(jobId);
		m_runningJobNames.remove(jobId);
		m_runningJobProgress.remove(jobId);

		if (!success) {
			m_progressBar->setRange(0, 100);
			m_progressBar->setVisible(false);
			m_progressBar->setValue(0);
			// A track-mismatch review already reported this job as failed via this
			// same signal when the review dialog was raised (JobQueue::onRemuxJobFinished).
			// Resolving that review (accept/re-analyze/discard) re-emits jobFinished for
			// bookkeeping, but by then the name has already been consumed above — skip
			// re-showing the message so it doesn't render as "Job failed for ''".
			if (!failedName.isEmpty()) {
				m_statusLabel->setText(tr("Job failed for '%1'").arg(failedName));
#ifdef Q_OS_WIN
				if (m_taskbar) {
					m_taskbar->SetProgressState(reinterpret_cast<HWND>(winId()), TBPF_ERROR);
				}
#endif
			}
		} else if (m_jobQueue->isPaused()) {
			m_progressBar->setRange(0, 100);
			m_progressBar->setVisible(false);
			m_progressBar->setValue(0);
			// More jobs are waiting but the queue is paused; allFinished won't
			// fire until the user resumes and the last job completes.
			m_statusLabel->setText(tr("Paused — click Start to resume"));
#ifdef Q_OS_WIN
			clearTaskbarProgress();
#endif
		} else if (!m_runningJobNames.isEmpty()) {
			updateRemuxStatusBar();
		} else {
			m_progressBar->setRange(0, 100);
			m_progressBar->setVisible(false);
			m_progressBar->setValue(0);
		}
	});

	if (HighscoreClient::instance().isEnabled()) {
		m_highscoreDebounce = new QTimer(this);
		m_highscoreDebounce->setSingleShot(true);
		m_highscoreDebounce->setInterval(5000);   // coalesces bursts (e.g. a bulk job run)
		connect(m_highscoreDebounce, &QTimer::timeout, this, &McMainWindow::submitHighscoreIfDue);

		connect(m_jobQueue, &JobQueue::jobFinished, this, [this](qint64, bool success, qint64) {
			if (success)
				m_highscoreDebounce->start();
		});

		connect(&HighscoreClient::instance(), &HighscoreClient::leaderboardReady,
		        this, &McMainWindow::onHighscoreLeaderboardReady);
		connect(&HighscoreClient::instance(), &HighscoreClient::scoreSubmitted,
		        this, [](bool ok, qint64) {
			        if (ok)
				        HighscoreClient::instance().fetchLeaderboard();
		        });

		// Recover a submission a previous session's closeEvent flush didn't catch
		// (crash, forced shutdown, killed process) — only for players who already
		// joined, so this never surprises a first-time user with the join prompt.
		// Decided in onHighscoreLeaderboardReady() against dreamlo's own record,
		// not a locally cached "last submitted" value: the closeEvent flush's
		// request usually reaches dreamlo but the process exits before the reply
		// is handled, so a local cache stays stale and every following launch
		// re-submitted the same score — and every /add bumps dreamlo's "date"
		// (Last active), making merely launching the app look like activity.
		m_highscoreStartupCheckPending =
		    !AppSettings::instance().value("highscore/playerName").toString().isEmpty();
	}

	connect(&DownloadClientRegistry::instance(), &DownloadClientRegistry::queueChanged,
	        this, &McMainWindow::onDownloadQueueChanged);
	connect(&DownloadClientRegistry::instance(), &DownloadClientRegistry::downloadsCompleted,
	        this, &McMainWindow::onDownloadsCompleted);

	connect(&StoragePriceService::instance(), &StoragePriceService::priceRefreshed,
	        this, &McMainWindow::updateSavedLabel);
	connect(&StoragePriceService::instance(), &StoragePriceService::moneySavedChanged,
	        this, &McMainWindow::updateSavedLabel);

	connect(m_jobQueue, &JobQueue::reviewRequested, this,
	        [this](qint64 jobId, const QString& filename, const QString& warningText,
	               const QString& cmdArgs,
	               const QList<StreamRecord>& srcStreams,
	               const QList<StreamRecord>& outStreams) {
		auto* dlg = new McJobReviewDialog(jobId, filename, warningText,
		                                  cmdArgs, srcStreams, outStreams, this);
		connect(dlg, &QDialog::finished, this, [this, jobId](int result) {
			if (result == QDialog::Accepted)
				m_jobQueue->commitReview(jobId);
			else if (result == 2)
				m_jobQueue->rejectReview(jobId, true);
			else
				m_jobQueue->rejectReview(jobId, false);
		});
		dlg->show();
	});

	connect(m_jobQueue, &JobQueue::allFinished, this, [this] {
		m_progressBar->setVisible(false);
		m_progressBar->setValue(0);
		m_runningJobNames.clear();
		m_runningJobProgress.clear();
		updateSavedLabel();
		const int queued = DatabaseManager::instance().queuedJobCount();
		if (queued > 0) {
			m_statusLabel->setText(tr("Stopped — %1 job(s) queued").arg(queued));
		} else {
			const int total    = m_listModel->totalCount();
			const int proposed = DatabaseManager::instance().totalJobCount();
			QString msg = tr("All jobs finished — %1 files in library").arg(total);
			if (proposed > 0)
				msg += tr(", %1 proposed").arg(proposed);
			m_statusLabel->setText(msg);
		}
#ifdef Q_OS_WIN
		clearTaskbarProgress();
#endif
	});

	connect(m_jobQueue, &JobQueue::warning,
	        this, [this](const QString& msg) { m_statusLabel->setText(msg); });

	// A failed job used to show only in the status bar while the queue moved on.
	// When the queue pauses itself over one, say so properly — also as a tray
	// notification when the window is hidden there.
	connect(m_jobQueue, &JobQueue::pausedAfterFailure, this, [this](const QString& fileName, const QString& reason) {
		m_statusLabel->setText(tr("Queue paused after a failed job"));
#ifdef Q_OS_WIN
		if (m_trayIcon && m_trayIcon->isVisible() && !isVisible())
			m_trayIcon->showMessage(tr("MediaCurator: queue paused"),
			                        tr("The job for '%1' failed. %2").arg(fileName, reason), QSystemTrayIcon::Warning);
#endif
		auto* box = new QMessageBox(QMessageBox::Warning, tr("Job Queue Paused"),
		                            tr("The job for '%1' failed, so the queue has been paused instead of moving on "
		                               "to the next file.").arg(fileName),
		                            QMessageBox::Ok, this);
		box->setInformativeText(tr("%1\n\nThe original file was not changed: a file is only replaced once its "
		                           "job has succeeded. The job's log in the Job Queue has the details. Press "
		                           "Resume once the problem is fixed.").arg(reason));
		box->setAttribute(Qt::WA_DeleteOnClose);
		box->open();
	});

	// ── Poster manager ────────────────────────────────────────────────────────
	auto& pm = PosterManager::instance();
	pm.start(m_profile->tmdbApiKey());
	pm.setWriteNfoFiles(m_profile->writeNfoFiles());
	pm.setClearLogosEnabled(m_profile->showClearLogos());
	pm.setUnderstoodLanguages(m_profile->understoodLanguages());
	pm.setRetryCooldownDays(m_profile->subtitleRetryCooldownDays());
	connect(&pm, &PosterManager::posterReady,
	        m_listModel, &McFileListModel::onPosterReady);
	connect(&pm, &PosterManager::fanartReady,
	        m_listModel, &McFileListModel::onFanartReady);
	connect(&pm, &PosterManager::posterReady, this, [this](qint64, const QString&) {
		if (auto* d = qobject_cast<McFileCardDelegate*>(m_listView->itemDelegate()))
			d->scheduleArtworkPrefetch();
	});
	connect(&pm, &PosterManager::fanartReady, this, [this](qint64, const QString&, const QImage&) {
		if (auto* d = qobject_cast<McFileCardDelegate*>(m_listView->itemDelegate()))
			d->scheduleArtworkPrefetch();
	});
	connect(&pm, &PosterManager::imdbIdSaved,
	        m_listModel, &McFileListModel::onImdbIdSaved);
	connect(&pm, &PosterManager::tmdbIdSaved,
	        m_listModel, &McFileListModel::onTmdbIdSaved);
	connect(&pm, &PosterManager::tmdbDataReady,
	        m_listModel, &McFileListModel::onTmdbDataReady);
	connect(&pm, &PosterManager::releaseDatesReady,
	        m_listModel, &McFileListModel::onReleaseDatesReady);
	connect(&pm, &PosterManager::trailerReady,
	        m_listModel, &McFileListModel::onTrailerReady);
	connect(&pm, &PosterManager::collectionReady,
	        m_listModel, &McFileListModel::onCollectionReady);
	connect(&pm, &PosterManager::logoReady,
	        m_listModel, &McFileListModel::onLogoReady);
	// Keep job-card media types (and category pills) current during enrichment.
	connect(&pm, &PosterManager::tmdbDataReady, this,
	        [this](qint64 fileId, const QString& title, int year, double, const QString& mediaType) {
		m_jobPanel->setTitleForFile(fileId, title, year);
		if (mediaType.isEmpty() || mediaType == QLatin1String(MediaTypes::Unknown))
			return;
		m_jobPanel->setMediaTypeForFile(fileId, mediaType);
	});
	connect(&pm, &PosterManager::batchProgressChanged, this, [this](int done, int total) {
		m_posterProgressBar->setRange(0, total);
		m_posterProgressBar->setValue(done);
		m_posterProgressBar->setVisible(true);
		m_btnCancelPosterRefresh->setVisible(true);
		m_btnCancelPosterRefresh->setEnabled(true);
		m_btnCancelPosterRefresh->setText(tr("Cancel Poster Refresh"));
		m_statusLabel->setText(tr("Refreshing posters… %1 of %2").arg(done).arg(total));
	});
	connect(&pm, &PosterManager::batchFinished, this, [this](int done, int total, bool cancelled) {
		m_posterProgressBar->setVisible(false);
		m_btnCancelPosterRefresh->setVisible(false);
		m_statusLabel->setText(cancelled
		    ? tr("Poster refresh cancelled after %1 of %2").arg(done).arg(total)
		    : tr("Refreshed %1 poster(s)").arg(total));
	});

	// ── Subtitle manager ──────────────────────────────────────────────────────
	auto& sm = SubtitleManager::instance();
	sm.start(m_profile->openSubtitlesApiKey(), m_profile->openSubtitlesUsername(),
	         m_profile->openSubtitlesPassword(), m_profile->autoDownloadSubtitles(),
	         m_profile->understoodLanguages());
	sm.setDetectSubtitleLanguage(m_profile->detectSidecarSubtitleLanguage());
	sm.setEditionTokens(m_profile->editionTokens());
	sm.setComputeMovieHash(m_profile->computeSubtitleMovieHash());
	sm.setRetryCooldownDays(m_profile->subtitleRetryCooldownDays());
	connect(&sm, &SubtitleManager::subtitlesReady, this, [this](qint64 fileId, int downloaded) {
		m_listModel->reloadFile(fileId);
		m_jobPanel->refresh();
		const auto fileOpt = DatabaseManager::instance().fileById(fileId);
		m_statusLabel->setText(
			tr("Downloaded %1 subtitle(s) for %2").arg(downloaded)
				.arg(fileOpt ? fileOpt->filename : QString::number(fileId)));
	});
	connect(&sm, &SubtitleManager::quotaExhausted, this, [this](qint64 resumeAtEpoch) {
		const QDateTime resumeAt = QDateTime::fromSecsSinceEpoch(resumeAtEpoch);
		m_statusLabel->setText(
			tr("OpenSubtitles rate limit reached — automatic subtitle downloads paused until %1.")
				.arg(QLocale::system().toString(resumeAt, QLocale::ShortFormat)));
	});
	connect(&sm, &SubtitleManager::queueActiveChanged, this, [this](bool active) {
		m_btnCancelSubtitles->setVisible(active);
		if (active) {
			m_btnCancelSubtitles->setEnabled(true);
			m_btnCancelSubtitles->setText(tr("Cancel Subtitle Downloads"));
		}
	});

	// ── Scene NFO manager ─────────────────────────────────────────────────────
	auto& snm = SceneNfoManager::instance();
	snm.start(m_profile->downloadSceneNfoEnabled() && m_profile->autoDownloadSceneNfo());
	snm.setWriteNfoFiles(m_profile->writeNfoFiles());
	snm.setRetryCooldownDays(m_profile->subtitleRetryCooldownDays());
	connect(&snm, &SceneNfoManager::sceneNfoReady, this, [this](qint64 fileId) {
		m_listModel->reloadFile(fileId);
		m_jobPanel->refresh();
		m_listView->viewport()->repaint();
		const auto fileOpt = DatabaseManager::instance().fileById(fileId);
		m_statusLabel->setText(
			tr("Downloaded scene NFO for %1").arg(fileOpt ? fileOpt->filename : QString::number(fileId)));
	});
	connect(&snm, &SceneNfoManager::queueActiveChanged, this, [this](bool active) {
		m_btnCancelSceneNfo->setVisible(active);
		if (active) {
			m_btnCancelSceneNfo->setEnabled(true);
			m_btnCancelSceneNfo->setText(tr("Cancel Scene NFO Downloads"));
			m_btnCancelSceneNfo->setToolTip(QString());
		}
	});

	// ── Update checker ────────────────────────────────────────────────────────
	connect(&UpdateChecker::instance(), &UpdateChecker::updateAvailable,
	        this, &McMainWindow::onUpdateAvailable);
	connect(&UpdateChecker::instance(), &UpdateChecker::upToDate,
	        this, &McMainWindow::onUpdateUpToDate);
	connect(&UpdateChecker::instance(), &UpdateChecker::checkFailed,
	        this, &McMainWindow::onUpdateCheckFailed);
	connect(&UpdateChecker::instance(), &UpdateChecker::downloadProgress,
	        this, &McMainWindow::onUpdateDownloadProgress);
	connect(&UpdateChecker::instance(), &UpdateChecker::downloadFailed,
	        this, &McMainWindow::onUpdateDownloadFailed);
	connect(&UpdateChecker::instance(), &UpdateChecker::installerReady,
	        this, &McMainWindow::onUpdateInstallerReady);

	startLibraryLoader();

	// Delayed so it never competes with the initial library load for DB/CPU time —
	// see the earlier startup-slowness bug caused by an unrelated per-file rebuild.
	QTimer::singleShot(5000, this, &McMainWindow::startEditionBackfill);
	QTimer::singleShot(5000, this, &McMainWindow::startDvProfileBackfill);
}

McMainWindow::~McMainWindow()
{
#ifdef Q_OS_WIN
	if (m_taskbar) { m_taskbar->Release(); m_taskbar = nullptr; }
	if (m_nativeBgBrush) {
		DeleteObject(static_cast<HBRUSH>(m_nativeBgBrush));
		m_nativeBgBrush = nullptr;
	}
#endif
}

McMainWindow::RemoveFileChoice McMainWindow::showRemoveFileDialog(const QString& title,
                                                                   const QString& body,
                                                                   int fileCount, int folderCount)
{
	QMessageBox dlg(this);
	dlg.setWindowTitle(title);
	dlg.setText(body);
	dlg.setIcon(QMessageBox::Question);

	// QMessageBox sizes itself to its label's wrapped width, which breaks a long
	// filename across two lines — widen it with the standard Qt trick of
	// stretching an invisible spacer across the underlying grid layout.
	if (auto* grid = qobject_cast<QGridLayout*>(dlg.layout())) {
		auto* spacer = new QSpacerItem(480, 0, QSizePolicy::Minimum, QSizePolicy::Expanding);
		grid->addItem(spacer, grid->rowCount(), 0, 1, grid->columnCount());
	}

	QAbstractButton* deleteFolderBtn = nullptr;
	if (folderCount > 0) {
		deleteFolderBtn = dlg.addButton(
			folderCount > 1 ? tr("Delete Folders from Disk") : tr("Delete Folder from Disk"),
			QMessageBox::DestructiveRole);
		deleteFolderBtn->setToolTip(tr("Deletes the entire containing folder — including any "
		                               "other editions, extras, or sidecar files in it."));
	}
	auto* deleteFilesBtn = dlg.addButton(
		fileCount > 1 ? tr("Delete Files from Disk") : tr("Delete File from Disk"),
		QMessageBox::DestructiveRole);
	auto* removeBtn = dlg.addButton(tr("Remove from Library Only"), QMessageBox::AcceptRole);
	dlg.addButton(QMessageBox::Cancel);
	dlg.setDefaultButton(QMessageBox::Cancel);
	dlg.exec();

	QAbstractButton* clicked = dlg.clickedButton();
	if (clicked != deleteFolderBtn && clicked != deleteFilesBtn) {
		if (clicked == removeBtn) return RemoveFileChoice::RemoveFromLibrary;
		return RemoveFileChoice::Cancelled;
	}

	// Both delete buttons sit right next to Cancel/Remove in the same dialog, so
	// a misclick immediately deletes from disk with no way back — require a
	// second, explicit confirmation (defaulted to Cancel) before actually doing it.
	const bool isFolder = (clicked == deleteFolderBtn);
	QMessageBox confirm(this);
	confirm.setWindowTitle(tr("Confirm Delete"));
	confirm.setIcon(QMessageBox::Warning);
	confirm.setText(isFolder
		? (folderCount > 1
		       ? tr("Permanently delete %1 folder(s) from disk? This cannot be undone.").arg(folderCount)
		       : tr("Permanently delete this folder from disk? This cannot be undone."))
		: (fileCount > 1
		       ? tr("Permanently delete %1 file(s) from disk? This cannot be undone.").arg(fileCount)
		       : tr("Permanently delete this file from disk? This cannot be undone.")));
	auto* confirmDeleteBtn = confirm.addButton(tr("Delete"), QMessageBox::DestructiveRole);
	confirm.addButton(QMessageBox::Cancel);
	confirm.setDefaultButton(QMessageBox::Cancel);
	confirm.exec();
	if (confirm.clickedButton() != confirmDeleteBtn)
		return RemoveFileChoice::Cancelled;

	return isFolder ? RemoveFileChoice::DeleteFolders : RemoveFileChoice::DeleteFiles;
}

void McMainWindow::addCopyToFolderMenuAction(QMenu& menu)
{
	const int n = m_listModel->checkedCount();
	if (n == 0) return;

	menu.addSeparator();
	auto* copyAction = menu.addAction(svgIcon(":/icons/folder_open.svg"),
	                                   m_copyThread ? tr("Add %1 Checked File(s) to &Copy Queue…").arg(n)
	                                                : tr("&Copy %1 Checked File(s) to Folder…").arg(n));
	connect(copyAction, &QAction::triggered, this, &McMainWindow::onCopyCheckedFilesToFolder);
}

void McMainWindow::setupUi()
{
	m_splitter = new QSplitter(Qt::Vertical, this);
	auto* splitter = m_splitter;
	splitter->setChildrenCollapsible(false);

	// ── File list (top) ───────────────────────────────────────────────────────
	m_listModel = new McFileListModel(this);

	m_listView = new QListView(this);
	m_listView->setModel(m_listModel);
	auto* fileDelegate = new McFileCardDelegate(m_listView);
	connect(fileDelegate, &McFileCardDelegate::playRequested,
	        this, [this](const QModelIndex& idx) {
		launchInDefaultPlayer(idx.data(McFileListModel::FileRole).value<FileRecord>().path);
	});
	connect(fileDelegate, &McFileCardDelegate::groupMemberPlayRequested,
	        this, [this](const QModelIndex&, qint64 fileId) {
		if (const auto file = DatabaseManager::instance().fileById(fileId))
			launchInDefaultPlayer(file->path);
	});
	connect(fileDelegate, &McFileCardDelegate::trailerRequested,
	        this, [this](const QModelIndex& idx) {
		const QString key = idx.data(McFileListModel::TrailerKeyRole).toString();
		if (!key.isEmpty())
			QDesktopServices::openUrl(QUrl(QStringLiteral("https://www.youtube.com/watch?v=%1").arg(key)));
	});
	connect(fileDelegate, &McFileCardDelegate::imdbPageRequested,
	        this, [this](const QModelIndex& idx) {
		const QString id = idx.data(McFileListModel::ImdbRole).toString();
		if (!id.isEmpty())
			QDesktopServices::openUrl(QUrl(QStringLiteral("https://www.imdb.com/title/%1/").arg(id)));
	});
	connect(fileDelegate, &McFileCardDelegate::tmdbPageRequested,
	        this, [this](const QModelIndex& idx) {
		const int id = idx.data(McFileListModel::TmdbRole).toInt();
		if (id <= 0) return;
		const QString kind = idx.data(McFileListModel::FileRole).value<FileRecord>().mediaType
		                   == QLatin1String(MediaTypes::Tv) ? QStringLiteral("tv") : QStringLiteral("movie");
		QDesktopServices::openUrl(QUrl(QStringLiteral("https://www.themoviedb.org/%1/%2").arg(kind).arg(id)));
	});
	connect(fileDelegate, &McFileCardDelegate::nfoViewRequested,
	        this, [this](const QModelIndex& idx) {
		// Cached at scan time (DatabaseManager::sceneNfoText) rather than read
		// live here — this library lives on a NAS, and a live read could wake
		// a spun-down drive and block the UI thread while it did.
		const FileRecord file = idx.data(McFileListModel::FileRole).value<FileRecord>();
		const QString path = file.path;
		const QString art  = DatabaseManager::instance().sceneNfoText(file.id);
		if (art.isEmpty()) return;

		(new McSceneNfoDialog(path, art, this))->show();
	});
	// Collection chip → switch to Group by Collection and land on this film.
	connect(fileDelegate, &McFileCardDelegate::collectionChipClicked,
	        this, [this](const QModelIndex& idx) {
		const qint64 fileId = idx.data(McFileListModel::FileIdRole).toLongLong();
		QComboBox* sort = m_filterPanel->sortCombo();
		const int   i   = sort->findData(int(McFilterPanel::GroupedByCollection));
		if (i >= 0) sort->setCurrentIndex(i);   // emits sortOrderChanged → model re-groups synchronously
		// Defer the scroll one turn so the list view has laid out the regrouped rows.
		QTimer::singleShot(0, this, [this, fileId] { revealFileInLibrary(fileId); });
	});
	// Status pill (proposed/queued/running) → same as context menu "Find in Queue".
	connect(fileDelegate, &McFileCardDelegate::statusPillClicked,
	        this, [this](const QModelIndex& idx) {
		const qint64 fileId = idx.data(McFileListModel::FileIdRole).toLongLong();
		updateJobPanelVisibility(/*forceShow=*/true);
		if (!m_jobPanel->revealJob(fileId))
			m_statusLabel->setText(tr("This file is not in the job queue"));
	});
	connect(fileDelegate, &McFileCardDelegate::streamToggleRequested,
	        this, [this](const QModelIndex& idx, int streamIndex) {
		const qint64 fileId = idx.data(McFileListModel::FileRole).value<FileRecord>().id;
		QApplication::setOverrideCursor(Qt::WaitCursor);
		m_listModel->toggleForcedRemoval(fileId, streamIndex);
		QApplication::restoreOverrideCursor();
	});
	connect(fileDelegate, &McFileCardDelegate::checkToggleRequested,
	        this, [this](qint64 fileId) {
		if (fileId > 0) m_listModel->toggleChecked(fileId);
	});
	// A checked file's checkbox may be drawn as its own row or nested inside a
	// mega card, and the checked set is keyed by fileId rather than row — a plain
	// viewport repaint is simpler and cheap (only fires on a checkbox click) than
	// tracking which visual rows are affected.
	connect(m_listModel, &McFileListModel::checkedCountChanged, this, [this](int) {
		m_listView->viewport()->update();
	});

	m_listView->setItemDelegate(fileDelegate);
	fileDelegate->setTmdbConfigured(!m_profile->tmdbApiKey().isEmpty());
	fileDelegate->setClearLogosEnabled(m_profile->showClearLogos());
	fileDelegate->setMultiGroupBadgeEnabled(StorageGroupSettings::multipleGroupsInUse());
	fileDelegate->setFanartOpacity(
	    AppSettings::instance().value("library/fanartOpacity", 5).toInt() / 100.0);

	// When stream layout changes, the delegate's size cache may hold stale heights.
	// Only clear it for roles that actually affect card height (streams / overrides).
	// Title, year, rating, and poster path never change the badge row count or height.
	connect(m_listModel, &QAbstractItemModel::dataChanged, this,
	        [this](const QModelIndex& topLeft, const QModelIndex&, const QList<int>& roles) {
		if (!topLeft.isValid()) return;
		// A logo arriving doesn't change the card's height, but sizeHint() also
		// caches the logo band (logoExtra, 0 while there was no logo); left stale,
		// a new logo is squeezed into the plain title row until the next relayout.
		const bool affectsHeight = roles.contains(McFileListModel::StreamsRole)
		    || roles.contains(McFileListModel::OverridesRole)
		    || roles.contains(McFileListModel::LogoPathRole);
		if (!affectsHeight) return;
		if (auto* d = qobject_cast<McFileCardDelegate*>(m_listView->itemDelegate())) {
			const auto file = topLeft.data(McFileListModel::FileRole).value<FileRecord>();
			d->invalidateSizeCacheFor(file.id);
		}
	});

	// A full model reset (e.g. applyFilter()'s rebuild-from-scratch fallback) replaces
	// rows without emitting per-row dataChanged, so the size cache above never sees it —
	// leaving cards sized for whatever their previous content was. Clear it wholesale.
	connect(m_listModel, &QAbstractItemModel::modelReset, this, [this]() {
		if (auto* d = qobject_cast<McFileCardDelegate*>(m_listView->itemDelegate()))
			d->clearSizeCache();
	});

	// Double-click on the poster column → open IMDb search dialog
	connect(m_listView, &QAbstractItemView::doubleClicked, this,
	        [this](const QModelIndex& idx) {
		if (!idx.isValid()) return;
		const QPoint pos    = m_listView->viewport()->mapFromGlobal(QCursor::pos());
		const QRect  iRect  = m_listView->visualRect(idx);
		const auto*  cardDelegate = qobject_cast<McFileCardDelegate*>(m_listView->itemDelegate());
		const int    posterW = cardDelegate ? cardDelegate->posterColumnWidth() : McFileCardDelegate::kPosterW;
		if (pos.x() > iRect.left() + posterW) return;
		const FileRecord file     = idx.data(McFileListModel::FileRole).value<FileRecord>();
		const QString    suggested = smartSuggestedTitle(file);
		const QString    existing  = NfoParser::readImdbId(file.path);
		const QString    exPoster  = idx.data(McFileListModel::PosterRole).toString();
		const QString    exFanart  = idx.data(McFileListModel::FanartRole).toString();
		ImdbSearchDialog dlg(file.path, suggested, existing, m_profile->tmdbApiKey(), this, exPoster, exFanart);
		dlg.setUnderstoodLanguages(m_profile->understoodLanguages());
		dlg.setShowLogos(m_profile->showClearLogos());
		applyExistingTmdb(dlg, file.id);
		if (existing.isEmpty()) dlg.setAutoSelectSingle(true);
		if (dlg.exec() == QDialog::Accepted) {
			const QString id = dlg.selectedImdbId();
			if (!id.isEmpty()) {
				if (m_profile->writeNfoFiles()) {
					NfoMovieMeta meta;
					meta.tmdbId        = dlg.selectedTmdbId();
					meta.title         = dlg.selectedTitle();
					meta.originalTitle = dlg.selectedOriginalTitle();
					meta.year          = dlg.selectedYear();
					meta.premiered     = dlg.selectedReleaseDate();
					meta.voteAverage   = dlg.selectedVoteAverage();
					meta.voteCount     = dlg.selectedVoteCount();
					NfoParser::writeMovieNfo(file.path, id, meta);
				}
				PosterManager::instance().refresh(file.id, dlg.selectedPosterPath(), dlg.selectedImageData(), id,
				                                 dlg.selectedVoteAverage(), dlg.selectedVoteCount(),
				                                 dlg.selectedFanartPath(), dlg.selectedTmdbId());
				if (!dlg.selectedLogoPath().isEmpty())
					PosterManager::instance().setUserLogo(file.id, dlg.selectedTmdbId(), id, dlg.selectedLogoPath());
				if (dlg.selectedVoteAverage() > 0) {
					m_listModel->setRatingForFile(file.id, dlg.selectedVoteAverage());
					m_jobPanel->setRatingForFile(file.id, dlg.selectedVoteAverage());
				}
				const QString origLang = McLanguageFlags::iso6392FromIso1(dlg.selectedOriginalLanguage());
				if (!origLang.isEmpty())
					DatabaseManager::instance().updateFileOriginalLanguage(file.id, origLang);
				const QString title = dlg.selectedTitle();
				if (!title.isEmpty()) {
					DatabaseManager::instance().updateDisplayTitle(file.id, title, dlg.selectedYear());
					DatabaseManager::instance().updateOriginalTitle(file.id, dlg.selectedOriginalTitle());
					m_listModel->setDisplayTitleForFile(file.id, title, dlg.selectedYear());
					m_jobPanel->setTitleForFile(file.id, title, dlg.selectedYear());
				}
				const QString mediaType = dlg.selectedMediaType();
				if (!mediaType.isEmpty() && mediaType != QLatin1String(MediaTypes::Unknown)) {
					DatabaseManager::instance().updateMediaType(file.id, mediaType);
					m_listModel->setMediaTypeForFile(file.id, mediaType);
					m_jobPanel->setMediaTypeForFile(file.id, mediaType);
				}
				m_listView->viewport()->repaint();
			}
		}
	});

	m_listView->setSelectionMode(QAbstractItemView::ExtendedSelection);
	m_listView->setMouseTracking(true);
	m_listView->viewport()->setMouseTracking(true);
	m_listView->setUniformItemSizes(false);
	m_listView->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	// AlwaysOn, not the AsNeeded default: row heights depend on viewport width
	// (badge wrapping), so if the scrollbar's own presence toggles with total
	// content height, its width changes the viewport width, which triggers
	// another resize → another relayout → possibly toggles the scrollbar again.
	// Pinning it removes that feedback loop entirely (see McCardDelegate's
	// resize-relayout handling).
	m_listView->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
	// Per-item (not per-pixel): each wheel notch/arrow-key press moves exactly one
	// card regardless of its height, instead of a small fixed pixel amount that
	// used to make tall mega cards feel like they barely moved per scroll tick.
	m_listView->setVerticalScrollMode(QAbstractItemView::ScrollPerItem);
	m_listView->setAlternatingRowColors(true);
	m_listView->setSpacing(0);
	// Fixed, not Adjust: with setUniformItemSizes(false), Adjust mode forces a full
	// doItemsLayout() (re-querying every row's sizeHint) on every single resize
	// tick during a live drag — badly janky with thousands of cards. McCardDelegate
	// now handles post-resize relayout itself (debounced, visible-rows-only; see
	// McCardDelegate::relayoutVisibleRows), so Qt's own per-tick relayout is redundant.
	m_listView->setResizeMode(QListView::Fixed);
	m_listView->setContextMenuPolicy(Qt::CustomContextMenu);

	connect(m_listView, &QListView::customContextMenuRequested,
	        this, [this](const QPoint& pos) {
		const QModelIndex idx = m_listView->indexAt(pos);
		if (!idx.isValid()) return;
		FileRecord file = idx.data(McFileListModel::FileRole).value<FileRecord>();

		// Detect whether the right-click landed on a specific track badge — same
		// pattern as McJobPanel's badge context menu (customContextMenuRequested
		// gives pos in list-view widget coordinates; hitTestBadgeStream and
		// visualRect() both work in viewport coordinates).
		// Mega cards (Group by Movie) stack one header+badge block per member
		// (see McCardDelegate::layoutGroupCard), each with its own stream list —
		// hitTestBadgeStream only knows the single-file layout (one header, one
		// badge block right below it), so it needs the dedicated per-member
		// hitTestGroupMemberBadgeStream instead, which also tells us which
		// member (not just which stream) was clicked so the actions below apply
		// to the right file.
		{
			const QPoint vpPos = m_listView->viewport()->mapFrom(m_listView, pos);
			QList<StreamRecord> streams;
			int hitStreamIdx = -1;
			if (auto* del = qobject_cast<McCardDelegate*>(m_listView->itemDelegate())) {
				if (idx.data(McFileListModel::IsGroupCardRole).toBool()) {
					const auto hit = del->hitTestGroupMemberBadgeStream(vpPos, m_listView->visualRect(idx), idx);
					if (hit.fileId >= 0) {
						if (const auto memberFile = DatabaseManager::instance().fileById(hit.fileId)) {
							file          = *memberFile;
							streams       = DatabaseManager::instance().streamsForFile(hit.fileId);
							hitStreamIdx  = hit.streamIndex;
						}
					}
				} else {
					streams = idx.data(McFileListModel::StreamsRole).value<QList<StreamRecord>>();
					const bool hasImdb = !idx.data(McFileListModel::ImdbRole).toString().isEmpty();
					const bool hasTmdb = idx.data(McFileListModel::TmdbRole).toInt() > 0;
					hitStreamIdx = del->hitTestBadgeStream(vpPos, m_listView->visualRect(idx),
					                                        streams, m_listView->font(),
					                                        hasImdb, hasTmdb, idx);
				}
			}
			const StreamRecord* hitStream = nullptr;
			for (const StreamRecord& s : streams) {
				if (s.streamIndex == hitStreamIdx) { hitStream = &s; break; }
			}
			if (hitStream) {
				QMenu menu(this);
				const StreamRecord streamCopy = *hitStream;
				buildTrackFlagMenu(menu, streamCopy, devicePixelRatioF(), /*showFlagRowsForExternal=*/false,
					[this, file, hitStreamIdx](const QString& flag, bool value) {
						TrackFlagService::instance().apply(file.id, hitStreamIdx, flag, value,
							[this, file, flag](bool ok) {
								if (!ok) {
									m_statusLabel->setText(
										tr("Failed to update track flag for %1").arg(file.filename));
									return;
								}
								m_listModel->reloadFile(file.id);
								// "original" never changes a removal decision — RuleEngine's removal
								// logic only consults file.originalLanguage, never the per-track flag
								// — and re-analyzing immediately would fight the user: the flag-fix
								// pass (RuleEngine::evaluateFile) would see the value they JUST set as
								// "wrong" (still mismatched against file.originalLanguage) and propose
								// flipping it right back, re-triggering the expensive job-panel
								// refresh below on every single toggle. default/forced CAN change
								// subtitle keep/remove decisions, so those still re-analyze.
								if (flag == QLatin1String("original")) return;
								// Flag toggles almost never change removal decisions, so most
								// calls here return created=false — gate the expensive full-job-list
								// refresh (McJobListModel::reload() re-queries every job in the DB)
								// on it actually being needed. Still refresh if this file already has
								// a job in the queue, since its card's track badges may now be stale.
								const bool created = analyzeSingleFile(file.id);
								const bool hasExistingJob =
									DatabaseManager::instance().activeJobForFile(file.id).has_value();
								if (created || hasExistingJob) {
									m_jobPanel->refresh();
									m_listModel->refreshJobFilter();
								}
								if (created) {
									updateJobPanelVisibility(/*forceShow=*/true);
									m_jobPanel->scrollToFileJob(file.id);
								}
							});
					},
					[this, file, streamCopy](const QString& code) {
						setSubtitleLanguage(file, streamCopy, code);
					});

				if (streamCopy.codecType == QLatin1String("video")
				    && streamCopy.hdrFormat == QLatin1String("DolbyVision")
				    && streamCopy.dvElPresent
				    && m_profile->deepDolbyVisionScanEnabled()) {
					int videoOrdinal = 0;
					for (const StreamRecord& s : streams) {
						if (s.codecType == QLatin1String("video") && s.streamIndex < streamCopy.streamIndex)
							++videoOrdinal;
					}
					menu.addSeparator();
					auto* deepScanAction = menu.addAction(tr("Deep Scan for FEL/MEL…"));
					connect(deepScanAction, &QAction::triggered, this,
						[this, fileId = file.id, filePath = file.path,
						 streamIndex = streamCopy.streamIndex, videoOrdinal] {
							startDeepDolbyVisionScan(fileId, filePath, streamIndex, videoOrdinal);
						});
				}

				menu.exec(m_listView->viewport()->mapToGlobal(pos));
				return;
			}
		}

		// ── Mega card (Group by Movie) — trimmed, differently-scoped menu ────────
		// Row click acts on one edition/file; a click elsewhere on the card acts on
		// every file in the group. Deliberately separate from the flat-view menu
		// below rather than threading group semantics through its selRows/
		// selectedFileIds batch logic.
		if (idx.data(McFileListModel::IsGroupCardRole).toBool()) {
			qint64 memberFileId = -1;
			if (auto* del = qobject_cast<McCardDelegate*>(m_listView->itemDelegate())) {
				const QPoint vpPos = m_listView->viewport()->mapFrom(m_listView, pos);
				memberFileId = del->hitTestGroupMember(vpPos, m_listView->visualRect(idx), idx);
			}

			const auto members = idx.data(McFileListModel::GroupMembersRole).value<GroupMemberList>();
			QList<qint64> allMemberIds;
			for (const auto& m : members) allMemberIds << m.fileId;

			QMenu menu(this);

			if (memberFileId >= 0) {
				const auto rowFileOpt = DatabaseManager::instance().fileById(memberFileId);
				if (!rowFileOpt) return;
				const FileRecord rowFile = *rowFileOpt;

				auto* analyzeAction = menu.addAction(svgIcon(":/icons/manage_search.svg"), tr("&Analyze File"));
				connect(analyzeAction, &QAction::triggered, this, [this, rowFile] {
					const bool created = analyzeSingleFile(rowFile.id);
					const auto existing = DatabaseManager::instance().activeJobForFile(rowFile.id);
					if (created || existing) {
						m_jobPanel->refresh();
						m_listModel->refreshJobFilter();
					}
					if (created) {
						updateJobPanelVisibility(/*forceShow=*/true);
						m_jobPanel->scrollToFileJob(rowFile.id);
						m_statusLabel->setText(tr("Proposed job for %1").arg(rowFile.filename));
					} else if (!existing || existing->jobType == QLatin1String("tag_edit")) {
						m_statusLabel->setText(tr("No removals found for %1").arg(rowFile.filename));
					}
				});

				auto* previewAction = menu.addAction(svgIcon(":/icons/visibility.svg"), tr("&Preview Tracks…"));
				connect(previewAction, &QAction::triggered, this, [this, rowFile] { onShowPreview(rowFile.id); });

				menu.addSeparator();

				if (rowFile.ignored) {
					auto* act = menu.addAction(svgIcon(":/icons/visibility_off.svg"), tr("&Unignore File"));
					connect(act, &QAction::triggered, this, [this, rowFile] {
						DatabaseManager::instance().setFileIgnored(rowFile.id, false);
						m_listModel->setIgnoredBatch({rowFile.id}, false);
						m_listModel->refreshJobFilter();
						m_jobPanel->refresh();
						m_statusLabel->setText(tr("Unignored file"));
					});
				} else {
					auto* act = menu.addAction(svgIcon(":/icons/block.svg"), tr("&Ignore File"));
					connect(act, &QAction::triggered, this, [this, rowFile] {
						DatabaseManager::instance().setFileIgnored(rowFile.id, true);
						m_listModel->setIgnoredBatch({rowFile.id}, true);
						m_listModel->refreshJobFilter();
						m_jobPanel->refresh();
						m_statusLabel->setText(tr("Ignored file — switch to \"Ignored files\" filter to manage it"));
					});
				}

				menu.addSeparator();

				if (!m_profile->openSubtitlesApiKey().isEmpty()) {
					auto* dlSubsAction = menu.addAction(svgIcon(":/icons/translate.svg"), tr("&Download Subtitles…"));
					connect(dlSubsAction, &QAction::triggered, this, [this, rowFile] {
						QString imdbId;
						if (const auto pr = DatabaseManager::instance().posterForFile(rowFile.id))
							imdbId = pr->imdbId;
						if (imdbId.isEmpty())
							imdbId = NfoParser::readImdbId(rowFile.path);
						if (imdbId.isEmpty()) {
							QMessageBox::information(this, tr("Download Subtitles"),
								tr("No IMDb ID found for \"%1\".\n"
								   "Use \"Edit Movie Metadata\" to identify the movie first.").arg(rowFile.filename));
							return;
						}
						const auto streams   = DatabaseManager::instance().streamsForFile(rowFile.id);
						const auto remaining = streamsRemainingForFile(rowFile.id, streams, m_listModel);
						const QStringList missingIso6392 =
							Mc::missingSubtitleLanguages(remaining, m_profile->understoodLanguages());
						if (missingIso6392.isEmpty()) {
							QMessageBox::information(this, tr("Download Subtitles"),
								tr("All subtitle languages are already covered for \"%1\".").arg(rowFile.filename));
							return;
						}
						const qint64  fileId   = rowFile.id;
						const QString filePath = rowFile.path;
						const QString movieTitle = rowFile.displayTitle.isEmpty()
						    ? QFileInfo(filePath).completeBaseName()
						    : (rowFile.displayYear > 0
						        ? QStringLiteral("%1 (%2)").arg(rowFile.displayTitle).arg(rowFile.displayYear)
						        : rowFile.displayTitle);
						auto* dlg = new Mc::McSubtitleDownloadDialog(
							m_profile->openSubtitlesApiKey(),
							m_profile->openSubtitlesUsername(),
							m_profile->openSubtitlesPassword(),
							imdbId, missingIso6392, filePath, rowFile.durationSec,
							m_profile->editionTokens(), m_profile->computeSubtitleMovieHash(),
							streams, movieTitle, this);
						dlg->setAttribute(Qt::WA_DeleteOnClose);
						connect(dlg, &Mc::McSubtitleDownloadDialog::downloadComplete, this,
							[this, fileId, filePath](int downloaded) {
								if (downloaded == 0) return;
								auto& db = DatabaseManager::instance();
								const auto existing = db.streamsForFile(fileId);
								QList<StreamRecord> containerStreams;
								for (const auto& s : existing)
									if (!s.isExternal) containerStreams << s;
								const auto sidecars = ScanWorker::scanSidecarSubtitles(
									filePath, ScanWorker::nextSidecarStreamIndex(containerStreams),
									m_profile->detectSidecarSubtitleLanguage());
								auto allStreams = containerStreams;
								allStreams.append(sidecars);
								db.insertStreams(fileId, allStreams);
								m_listModel->reloadFile(fileId);
								m_listView->viewport()->repaint();
								m_statusLabel->setText(
									tr("Downloaded %1 subtitle(s) for %2").arg(downloaded)
										.arg(QFileInfo(filePath).fileName()));
							});
						dlg->open();
					});
				}

				if (m_profile->downloadSceneNfoEnabled()) {
					auto* dlSceneNfoAction = menu.addAction(svgIcon(":/icons/terminal.svg"),
					                                         tr("Download &Scene NFO…"));
					connect(dlSceneNfoAction, &QAction::triggered, this, [this, rowFile] {
						QString imdbId;
						if (const auto pr = DatabaseManager::instance().posterForFile(rowFile.id))
							imdbId = pr->imdbId;
						if (imdbId.isEmpty())
							imdbId = NfoParser::readImdbId(rowFile.path);

						const qint64  fileId   = rowFile.id;
						const QString filePath = rowFile.path;
						const QString movieTitle = rowFile.displayTitle.isEmpty()
						    ? QFileInfo(filePath).completeBaseName()
						    : (rowFile.displayYear > 0
						        ? QStringLiteral("%1 (%2)").arg(rowFile.displayTitle).arg(rowFile.displayYear)
						        : rowFile.displayTitle);
						auto* dlg = new Mc::McSceneNfoDownloadDialog(filePath, imdbId, movieTitle, this);
						dlg->setAttribute(Qt::WA_DeleteOnClose);
						connect(dlg, &Mc::McSceneNfoDownloadDialog::downloadSucceeded, this,
							[this, fileId, filePath](const QByteArray& rawContent) {
								auto& db = DatabaseManager::instance();
								db.updateSceneNfo(fileId, true, NfoParser::decodeSceneNfoBytes(rawContent));
								if (!m_profile->writeNfoFiles())
									NfoParser::writeSceneNfoFile(filePath, rawContent);
								m_listModel->reloadFile(fileId);
								m_listView->viewport()->repaint();
								m_statusLabel->setText(
									tr("Downloaded scene NFO for %1").arg(QFileInfo(filePath).fileName()));
							});
						dlg->open();
					});
				}

				menu.addSeparator();

				auto* openFolderAction = menu.addAction(svgIcon(":/icons/folder_open.svg"),
				                                         tr("Open &Containing Folder"));
				connect(openFolderAction, &QAction::triggered, this, [rowFile] {
					revealInFileManager(rowFile.path);
				});

				menu.addSeparator();

				auto* removeAction = menu.addAction(svgIcon(":/icons/delete.svg"), tr("Remove &Edition from Library…"));
				connect(removeAction, &QAction::triggered, this, [this, rowFile] {
					const QString folder = QFileInfo(rowFile.path).absolutePath();
					const int folderCount = isConfiguredScanRoot(folder) ? 0 : 1;
					const auto choice = showRemoveFileDialog(tr("Remove Edition"),
						tr("\"%1\" will be removed from MediaCurator.").arg(rowFile.filename),
						/*fileCount=*/1, folderCount);
					if (choice == RemoveFileChoice::Cancelled) return;

					auto& db = DatabaseManager::instance();
					if (choice == RemoveFileChoice::DeleteFolders) {
						qint64 totalBytes = 0;
						for (const FileRecord& fr : db.filesUnderPath(folder)) {
							totalBytes += fr.sizeBytes;
							db.deleteJobsForFile(fr.id);
							if (db.deleteFile(fr.id)) {
								m_listModel->removeEntry(fr.id);
								m_jobPanel->removeJobsForFile(fr.id);
							}
						}
						deleteFoldersAsync({ folder }, totalBytes);
						m_statusLabel->setText(tr("Deleted folder \"%1\" from disk").arg(QDir(folder).dirName()));
						return;
					}

					db.deleteJobsForFile(rowFile.id);
					if (db.deleteFile(rowFile.id)) {
						if (choice == RemoveFileChoice::DeleteFiles) {
							deleteFileAndSidecarsAsync(rowFile.path);
						}
						m_listModel->removeEntry(rowFile.id);
						m_jobPanel->removeJobsForFile(rowFile.id);
						m_statusLabel->setText(tr("Removed \"%1\" from library").arg(rowFile.filename));
					}
				});
			} else {
				// Card-level click (poster/backdrop/title area) — acts on every file
				// in the group, not just the representative shown on the card.
				const FileRecord repFile = idx.data(McFileListModel::FileRole).value<FileRecord>();

				{
					auto* catMenu = menu.addMenu(tr("Set &Category"));
					const QString currentType = MediaTypes::normalize(repFile.mediaType);
					struct CatOpt { const char* type; const char* label; };
					const CatOpt cats[] = {
						{ MediaTypes::Movie,       "Movie" },
						{ MediaTypes::Tv,          "TV Series" },
						{ MediaTypes::Documentary, "Documentary" },
						{ MediaTypes::Misc,        "Misc" },
						{ MediaTypes::Unknown,     "Unknown" },
					};
					for (const CatOpt& c : cats) {
						auto* act = catMenu->addAction(tr(c.label));
						act->setCheckable(true);
						act->setChecked(currentType == QLatin1String(c.type));
						const QString typeStr = QString::fromLatin1(c.type);
						connect(act, &QAction::triggered, this, [this, allMemberIds, typeStr] {
							auto& db = DatabaseManager::instance();
							for (qint64 fid : allMemberIds) {
								db.updateMediaType(fid, typeStr);
								m_jobPanel->setMediaTypeForFile(fid, typeStr);
							}
							m_listModel->setMediaTypeBatch(allMemberIds, typeStr);
							m_statusLabel->setText(tr("Set category to “%1” for %2 file(s)")
							    .arg(typeStr, QString::number(allMemberIds.size())));
							m_listView->viewport()->repaint();
						});
					}
				}

				menu.addSeparator();

				auto* refreshPosterAction = menu.addAction(svgIcon(":/icons/refresh.svg"), tr("Refresh &Poster"));
				connect(refreshPosterAction, &QAction::triggered, this, [allMemberIds] {
					PosterManager::instance().refreshBatch(allMemberIds);
				});

				auto* imdbAction = menu.addAction(svgIcon(":/icons/link.svg"), tr("Edit &Movie Metadata…"));
				connect(imdbAction, &QAction::triggered, this, [this, repFile] {
					const QString suggested = smartSuggestedTitle(repFile);
					QString existing, exPoster, exFanart;
					if (const auto pr = DatabaseManager::instance().posterForFile(repFile.id)) {
						existing = pr->imdbId;
						exPoster = pr->imagePath;
						exFanart = pr->fanartPath;
					}
					if (existing.isEmpty()) existing = NfoParser::readImdbId(repFile.path);
					ImdbSearchDialog dlg(repFile.path, suggested, existing, m_profile->tmdbApiKey(), this,
					                     exPoster, exFanart);
					dlg.setUnderstoodLanguages(m_profile->understoodLanguages());
					dlg.setShowLogos(m_profile->showClearLogos());
					applyExistingTmdb(dlg, repFile.id);
					if (existing.isEmpty()) dlg.setAutoSelectSingle(true);
					if (dlg.exec() != QDialog::Accepted) return;
					const QString imdbId = dlg.selectedImdbId();
					if (imdbId.isEmpty()) return;
					if (m_profile->writeNfoFiles()) {
						NfoMovieMeta meta;
						meta.tmdbId        = dlg.selectedTmdbId();
						meta.title         = dlg.selectedTitle();
						meta.originalTitle = dlg.selectedOriginalTitle();
						meta.year          = dlg.selectedYear();
						meta.premiered     = dlg.selectedReleaseDate();
						meta.voteAverage   = dlg.selectedVoteAverage();
						meta.voteCount     = dlg.selectedVoteCount();
						NfoParser::writeMovieNfo(repFile.path, imdbId, meta);
					}
					PosterManager::instance().refresh(repFile.id, dlg.selectedPosterPath(), dlg.selectedImageData(),
					                                 imdbId, dlg.selectedVoteAverage(), dlg.selectedVoteCount(),
					                                 dlg.selectedFanartPath(), dlg.selectedTmdbId());
					if (!dlg.selectedLogoPath().isEmpty())
						PosterManager::instance().setUserLogo(repFile.id, dlg.selectedTmdbId(), imdbId, dlg.selectedLogoPath());
					if (dlg.selectedVoteAverage() > 0) {
						m_listModel->setRatingForFile(repFile.id, dlg.selectedVoteAverage());
						m_jobPanel->setRatingForFile(repFile.id, dlg.selectedVoteAverage());
					}
					const QString origLang = McLanguageFlags::iso6392FromIso1(dlg.selectedOriginalLanguage());
					if (!origLang.isEmpty())
						DatabaseManager::instance().updateFileOriginalLanguage(repFile.id, origLang);
					const QString title = dlg.selectedTitle();
					if (!title.isEmpty()) {
						DatabaseManager::instance().updateDisplayTitle(repFile.id, title, dlg.selectedYear());
						DatabaseManager::instance().updateOriginalTitle(repFile.id, dlg.selectedOriginalTitle());
						m_listModel->setDisplayTitleForFile(repFile.id, title, dlg.selectedYear());
						m_jobPanel->setTitleForFile(repFile.id, title, dlg.selectedYear());
					}
					const QString mediaType = dlg.selectedMediaType();
					if (!mediaType.isEmpty() && mediaType != QLatin1String(MediaTypes::Unknown)) {
						DatabaseManager::instance().updateMediaType(repFile.id, mediaType);
						m_listModel->setMediaTypeForFile(repFile.id, mediaType);
						m_jobPanel->setMediaTypeForFile(repFile.id, mediaType);
					}
					m_listView->viewport()->repaint();
				});

				menu.addSeparator();

				const QString removeLabel = allMemberIds.size() > 1
				    ? tr("Remove Movie (%1 Files) from Library…").arg(allMemberIds.size())
				    : tr("Remove from Library…");
				auto* removeAction = menu.addAction(svgIcon(":/icons/delete.svg"), removeLabel);
				connect(removeAction, &QAction::triggered, this, [this, allMemberIds, repFile] {
					const int n = allMemberIds.size();
					const QString body = n > 1
					    ? tr("All %1 editions of \"%2\" will be removed from MediaCurator.")
					          .arg(n).arg(repFile.displayTitle.isEmpty() ? repFile.filename : repFile.displayTitle)
					    : tr("\"%1\" will be removed from MediaCurator.").arg(repFile.filename);

					auto& db = DatabaseManager::instance();
					QSet<QString> folderSet;
					for (qint64 fid : allMemberIds) {
						if (const auto fOpt = db.fileById(fid))
							folderSet.insert(QFileInfo(fOpt->path).absolutePath());
					}
					bool anyIsScanRoot = false;
					for (const QString& folder : folderSet)
						if (isConfiguredScanRoot(folder)) { anyIsScanRoot = true; break; }
					const int folderCount = anyIsScanRoot ? 0 : folderSet.size();

					const auto choice = showRemoveFileDialog(n > 1 ? tr("Remove Movie") : tr("Remove File"),
						body, /*fileCount=*/n, folderCount);
					if (choice == RemoveFileChoice::Cancelled) return;

					if (choice == RemoveFileChoice::DeleteFolders) {
						qint64 totalBytes = 0;
						QSet<qint64> removedIds;
						for (const QString& folder : folderSet) {
							for (const FileRecord& fr : db.filesUnderPath(folder)) {
								if (removedIds.contains(fr.id)) continue;
								totalBytes += fr.sizeBytes;
								db.deleteJobsForFile(fr.id);
								if (db.deleteFile(fr.id)) {
									m_listModel->removeEntry(fr.id);
									m_jobPanel->removeJobsForFile(fr.id);
									removedIds.insert(fr.id);
								}
							}
						}
						deleteFoldersAsync(folderSet.values(), totalBytes);
						m_statusLabel->setText(tr("Deleted %1 folder(s) (%2 file(s)) from disk")
						    .arg(folderSet.size()).arg(removedIds.size()));
						return;
					}

					const bool deleteFromDisk = (choice == RemoveFileChoice::DeleteFiles);
					int removed = 0;
					for (qint64 fid : allMemberIds) {
						const auto fOpt = db.fileById(fid);
						db.deleteJobsForFile(fid);
						if (!db.deleteFile(fid)) continue;
						if (deleteFromDisk && fOpt) {
							deleteFileAndSidecarsAsync(fOpt->path);
						}
						m_listModel->removeEntry(fid);
						m_jobPanel->removeJobsForFile(fid);
						++removed;
					}
					m_statusLabel->setText(deleteFromDisk
					    ? tr("Deleted %1 file(s) from disk and library").arg(removed)
					    : tr("Removed %1 file(s) from library").arg(removed));
				});
			}

			addCopyToFolderMenuAction(menu);
			menu.exec(m_listView->viewport()->mapToGlobal(pos));
			return;
		}

		QSet<int> selRows;
		int firstSelRow = idx.row();
		for (const QModelIndex& si : m_listView->selectionModel()->selectedIndexes()) {
			selRows.insert(si.row());
			firstSelRow = qMin(firstSelRow, si.row());
		}
		const int selCount = selRows.size();

		QMenu menu(this);

		auto* analyzeAction = menu.addAction(svgIcon(":/icons/manage_search.svg"),
		                                      tr("&Analyze File"));
		connect(analyzeAction, &QAction::triggered, this, [this, file] {
			const bool created = analyzeSingleFile(file.id);
			const auto existing = DatabaseManager::instance().activeJobForFile(file.id);
			if (created || existing) {
				m_jobPanel->refresh();
				m_listModel->refreshJobFilter();
			}
			if (created) {
				updateJobPanelVisibility(/*forceShow=*/true);
				m_jobPanel->scrollToFileJob(file.id);
				m_statusLabel->setText(tr("Proposed job for %1").arg(file.filename));
			} else {
				if (!existing || existing->jobType == QLatin1String("tag_edit"))
					m_statusLabel->setText(tr("No removals found for %1").arg(file.filename));
			}
		});

		auto* previewAction = menu.addAction(svgIcon(":/icons/visibility.svg"),
		                                      tr("&Preview Tracks…"));
		previewAction->setEnabled(selCount == 1);
		connect(previewAction, &QAction::triggered,
		        this, [this, file] { onShowPreview(file.id); });

		auto* findInQueueAction = menu.addAction(svgIcon(":/icons/playlist_add_check.svg"),
		                                          tr("Find in &Queue"));
		findInQueueAction->setEnabled(selCount == 1);
		connect(findInQueueAction, &QAction::triggered, this, [this, file] {
			updateJobPanelVisibility(/*forceShow=*/true);
			if (m_jobPanel->revealJob(file.id))
				m_statusLabel->setText(tr("Found %1 in the job queue").arg(file.filename));
			else
				m_statusLabel->setText(tr("%1 is not in the job queue").arg(file.filename));
		});

		menu.addSeparator();

		// Ignore / Unignore — collect all selected file IDs for batch operation.
		QList<qint64> selectedFileIds;
		{
			QSet<int> seen;
			for (const QModelIndex& si : m_listView->selectionModel()->selectedIndexes()) {
				if (seen.contains(si.row())) continue;
				seen.insert(si.row());
				const qint64 fid = si.data(McFileListModel::FileRole).value<FileRecord>().id;
				if (fid > 0) selectedFileIds << fid;
			}
			if (!selectedFileIds.contains(file.id)) selectedFileIds.prepend(file.id);
		}

		// Set Category — manual override when TMDB is wrong or unmatched.
		{
			auto* catMenu = menu.addMenu(tr("Set &Category"));
			const QString currentType = MediaTypes::normalize(file.mediaType);
			struct CatOpt { const char* type; const char* label; };
			const CatOpt cats[] = {
				{ MediaTypes::Movie,       "Movie" },
				{ MediaTypes::Tv,          "TV Series" },
				{ MediaTypes::Documentary, "Documentary" },
				{ MediaTypes::Misc,        "Misc" },
				{ MediaTypes::Unknown,     "Unknown" },
			};
			for (const CatOpt& c : cats) {
				auto* act = catMenu->addAction(tr(c.label));
				act->setCheckable(true);
				act->setChecked(currentType == QLatin1String(c.type));
				const QString typeStr = QString::fromLatin1(c.type);
				connect(act, &QAction::triggered, this, [this, selectedFileIds, typeStr] {
					auto& db = DatabaseManager::instance();
					for (qint64 fid : selectedFileIds) {
						db.updateMediaType(fid, typeStr);
						m_jobPanel->setMediaTypeForFile(fid, typeStr);
					}
					m_listModel->setMediaTypeBatch(selectedFileIds, typeStr);
					m_statusLabel->setText(tr("Set category to “%1” for %2 file(s)")
					    .arg(typeStr, QString::number(selectedFileIds.size())));
					m_listView->viewport()->repaint();
				});
			}
		}

		menu.addSeparator();

		const QString refreshPosterLabel = selectedFileIds.size() > 1
		    ? tr("Refresh %1 &Posters").arg(selectedFileIds.size())
		    : tr("Refresh &Poster");
		auto* refreshPosterAction = menu.addAction(svgIcon(":/icons/refresh.svg"), refreshPosterLabel);
		connect(refreshPosterAction, &QAction::triggered, this, [selectedFileIds] {
			auto& pm = PosterManager::instance();
			if (selectedFileIds.size() > 1)
				pm.refreshBatch(selectedFileIds);
			else
				pm.refresh(selectedFileIds.first());
		});

		if (!m_profile->openSubtitlesApiKey().isEmpty()) {
			auto* dlSubsAction = menu.addAction(svgIcon(":/icons/translate.svg"),
			                                     tr("&Download Subtitles…"));
			dlSubsAction->setEnabled(selCount == 1);
			connect(dlSubsAction, &QAction::triggered, this, [this, file] {
				// Resolve IMDB ID (poster_cache first, then NFO file fallback)
				QString imdbId;
				if (const auto pr = DatabaseManager::instance().posterForFile(file.id))
					imdbId = pr->imdbId;
				if (imdbId.isEmpty())
					imdbId = NfoParser::readImdbId(file.path);
				if (imdbId.isEmpty()) {
					QMessageBox::information(this, tr("Download Subtitles"),
						tr("No IMDb ID found for \"%1\".\n"
						   "Use \"Edit Movie Metadata\" to identify the movie first.").arg(file.filename));
					return;
				}

				// Find which understood languages have no subtitle coverage among the tracks
				// that will actually remain — a track already toggled off for removal
				// doesn't count as covering its language.
				const auto streams  = DatabaseManager::instance().streamsForFile(file.id);
				const auto remaining = streamsRemainingForFile(file.id, streams, m_listModel);
				const QStringList missingIso6392 =
					Mc::missingSubtitleLanguages(remaining, m_profile->understoodLanguages());

				if (missingIso6392.isEmpty()) {
					QMessageBox::information(this, tr("Download Subtitles"),
						tr("All subtitle languages are already covered for \"%1\".").arg(file.filename));
					return;
				}

				const qint64  fileId   = file.id;
				const QString filePath = file.path;
				const QString movieTitle = file.displayTitle.isEmpty()
				    ? QFileInfo(filePath).completeBaseName()
				    : (file.displayYear > 0
				        ? QStringLiteral("%1 (%2)").arg(file.displayTitle).arg(file.displayYear)
				        : file.displayTitle);
				auto* dlg = new Mc::McSubtitleDownloadDialog(
					m_profile->openSubtitlesApiKey(),
					m_profile->openSubtitlesUsername(),
					m_profile->openSubtitlesPassword(),
					imdbId, missingIso6392, filePath, file.durationSec,
					m_profile->editionTokens(), m_profile->computeSubtitleMovieHash(),
					streams, movieTitle, this);
				dlg->setAttribute(Qt::WA_DeleteOnClose);
				connect(dlg, &Mc::McSubtitleDownloadDialog::downloadComplete, this,
					[this, fileId, filePath](int downloaded) {
						if (downloaded == 0) return;
						// Refresh sidecar streams in DB so the card reflects new files.
						auto& db = DatabaseManager::instance();
						const auto existing = db.streamsForFile(fileId);
						QList<StreamRecord> containerStreams;
						for (const auto& s : existing)
							if (!s.isExternal) containerStreams << s;
						const auto sidecars = ScanWorker::scanSidecarSubtitles(
							filePath, ScanWorker::nextSidecarStreamIndex(containerStreams),
							m_profile->detectSidecarSubtitleLanguage());
						auto allStreams = containerStreams;
						allStreams.append(sidecars);
						db.insertStreams(fileId, allStreams);
						m_listModel->reloadFile(fileId);
						m_listView->viewport()->repaint();
						m_statusLabel->setText(
							tr("Downloaded %1 subtitle(s) for %2").arg(downloaded)
								.arg(QFileInfo(filePath).fileName()));
					});
				dlg->open();
			});
		}

		if (m_profile->downloadSceneNfoEnabled()) {
			auto* dlSceneNfoAction = menu.addAction(svgIcon(":/icons/terminal.svg"),
			                                         tr("Download &Scene NFO…"));
			dlSceneNfoAction->setEnabled(selCount == 1);
			connect(dlSceneNfoAction, &QAction::triggered, this, [this, file] {
				QString imdbId;
				if (const auto pr = DatabaseManager::instance().posterForFile(file.id))
					imdbId = pr->imdbId;
				if (imdbId.isEmpty())
					imdbId = NfoParser::readImdbId(file.path);

				const qint64  fileId   = file.id;
				const QString filePath = file.path;
				const QString movieTitle = file.displayTitle.isEmpty()
				    ? QFileInfo(filePath).completeBaseName()
				    : (file.displayYear > 0
				        ? QStringLiteral("%1 (%2)").arg(file.displayTitle).arg(file.displayYear)
				        : file.displayTitle);
				auto* dlg = new Mc::McSceneNfoDownloadDialog(filePath, imdbId, movieTitle, this);
				dlg->setAttribute(Qt::WA_DeleteOnClose);
				connect(dlg, &Mc::McSceneNfoDownloadDialog::downloadSucceeded, this,
					[this, fileId, filePath](const QByteArray& rawContent) {
						auto& db = DatabaseManager::instance();
						db.updateSceneNfo(fileId, true, NfoParser::decodeSceneNfoBytes(rawContent));
						if (!m_profile->writeNfoFiles())
							NfoParser::writeSceneNfoFile(filePath, rawContent);
						m_listModel->reloadFile(fileId);
						m_listView->viewport()->repaint();
						m_statusLabel->setText(
							tr("Downloaded scene NFO for %1").arg(QFileInfo(filePath).fileName()));
					});
				dlg->open();
			});
		}

		// Collect selected files so right-clicking on a multi-selection gives a batch action.
		QList<FileRecord> imdbFiles;
		{
			QSet<int> seen;
			for (const QModelIndex& si : m_listView->selectionModel()->selectedIndexes()) {
				if (seen.contains(si.row())) continue;
				seen.insert(si.row());
				imdbFiles << si.data(McFileListModel::FileRole).value<FileRecord>();
			}
			bool alreadyIn = false;
			for (const auto& f : imdbFiles) if (f.id == file.id) { alreadyIn = true; break; }
			if (!alreadyIn) imdbFiles.prepend(file);
		}
		const QString imdbLabel = imdbFiles.size() > 1
		    ? tr("Edit &Movie Metadata (%1 files)…").arg(imdbFiles.size())
		    : tr("Edit &Movie Metadata…");
		auto* imdbAction = menu.addAction(svgIcon(":/icons/link.svg"), imdbLabel);
		connect(imdbAction, &QAction::triggered, this, [this, imdbFiles, firstSelRow] {
			const int total = imdbFiles.size();
			for (int i = 0; i < total; ++i) {
				const FileRecord& f = imdbFiles[i];
				const QString suggested = smartSuggestedTitle(f);
				QString existing;
				QString exPoster;
				QString exFanart;
				if (const auto pr = DatabaseManager::instance().posterForFile(f.id)) {
					existing = pr->imdbId;
					exPoster = pr->imagePath;
					exFanart = pr->fanartPath;
				}
				if (existing.isEmpty()) existing = NfoParser::readImdbId(f.path);
				ImdbSearchDialog dlg(f.path, suggested, existing, m_profile->tmdbApiKey(), this, exPoster, exFanart);
				dlg.setUnderstoodLanguages(m_profile->understoodLanguages());
				dlg.setShowLogos(m_profile->showClearLogos());
				applyExistingTmdb(dlg, f.id);
				if (existing.isEmpty()) dlg.setAutoSelectSingle(true);
				if (total > 1) dlg.setBatchMode(i + 1, total);
				const int result = dlg.exec();
				if (result == ImdbSearchDialog::CancelBatch) break;
				if (result != QDialog::Accepted) continue;
				const QString imdbId = dlg.selectedImdbId();
				if (imdbId.isEmpty()) continue;
				if (m_profile->writeNfoFiles()) {
					NfoMovieMeta meta;
					meta.tmdbId        = dlg.selectedTmdbId();
					meta.title         = dlg.selectedTitle();
					meta.originalTitle = dlg.selectedOriginalTitle();
					meta.year          = dlg.selectedYear();
					meta.premiered     = dlg.selectedReleaseDate();
					meta.voteAverage   = dlg.selectedVoteAverage();
					meta.voteCount     = dlg.selectedVoteCount();
					NfoParser::writeMovieNfo(f.path, imdbId, meta);
				}
				PosterManager::instance().refresh(f.id, dlg.selectedPosterPath(), dlg.selectedImageData(), imdbId,
				                                 dlg.selectedVoteAverage(), dlg.selectedVoteCount(),
				                                 dlg.selectedFanartPath(), dlg.selectedTmdbId());
				if (!dlg.selectedLogoPath().isEmpty())
					PosterManager::instance().setUserLogo(f.id, dlg.selectedTmdbId(), imdbId, dlg.selectedLogoPath());
				if (dlg.selectedVoteAverage() > 0) {
					m_listModel->setRatingForFile(f.id, dlg.selectedVoteAverage());
					m_jobPanel->setRatingForFile(f.id, dlg.selectedVoteAverage());
				}
				const QString origLang = McLanguageFlags::iso6392FromIso1(dlg.selectedOriginalLanguage());
				if (!origLang.isEmpty())
					DatabaseManager::instance().updateFileOriginalLanguage(f.id, origLang);
				const QString title = dlg.selectedTitle();
				if (!title.isEmpty()) {
					DatabaseManager::instance().updateDisplayTitle(f.id, title, dlg.selectedYear());
					DatabaseManager::instance().updateOriginalTitle(f.id, dlg.selectedOriginalTitle());
					m_listModel->setDisplayTitleForFile(f.id, title, dlg.selectedYear());
					m_jobPanel->setTitleForFile(f.id, title, dlg.selectedYear());
				}
				const QString mediaType = dlg.selectedMediaType();
				if (!mediaType.isEmpty() && mediaType != QLatin1String(MediaTypes::Unknown)) {
					DatabaseManager::instance().updateMediaType(f.id, mediaType);
					m_listModel->setMediaTypeForFile(f.id, mediaType);
					m_jobPanel->setMediaTypeForFile(f.id, mediaType);
				}
			}
			m_listView->viewport()->repaint();
			// onPosterReady() calls applyFilter() (beginResetModel) synchronously when
			// the "missing IMDb" filter is active, clearing the scroll position.
			// Restore selection to the nearest surviving row if it was wiped.
			if (m_listView->selectionModel()->selectedIndexes().isEmpty()) {
				const int n = m_listModel->rowCount();
				if (n > 0) {
					const QModelIndex next = m_listModel->index(qMin(firstSelRow, n - 1), 0);
					m_listView->selectionModel()->setCurrentIndex(next, QItemSelectionModel::ClearAndSelect);
					m_listView->scrollTo(next);
				}
			}
		});

		menu.addSeparator();

		auto* openFolderAction = menu.addAction(svgIcon(":/icons/folder_open.svg"),
		                                         tr("Open &Containing Folder"));
		connect(openFolderAction, &QAction::triggered, this, [file] {
			revealInFileManager(file.path);
		});

		menu.addSeparator();

		// Ignore / Unignore — second-to-last, directly above Remove, matching
		// the job queue's context menu (see McJobPanel.cpp).
		if (file.ignored) {
			const QString unignoreLabel = selectedFileIds.size() > 1
			    ? tr("&Unignore %1 Files").arg(selectedFileIds.size())
			    : tr("&Unignore File");
			auto* unignoreAction = menu.addAction(svgIcon(":/icons/visibility_off.svg"), unignoreLabel);
			connect(unignoreAction, &QAction::triggered, this, [this, selectedFileIds, firstSelRow] {
				auto& db = DatabaseManager::instance();
				for (qint64 fid : selectedFileIds) db.setFileIgnored(fid, false);
				m_listModel->setIgnoredBatch(selectedFileIds, false);
				m_listModel->refreshJobFilter();
				m_jobPanel->refresh();
				m_statusLabel->setText(tr("Unignored %1 file(s)").arg(selectedFileIds.size()));
				QTimer::singleShot(0, this, [this, firstSelRow] {
					const int n = m_listModel->rowCount();
					if (n > 0) {
						const QModelIndex next = m_listModel->index(qMin(firstSelRow, n - 1), 0);
						m_listView->selectionModel()->setCurrentIndex(next, QItemSelectionModel::ClearAndSelect);
						m_listView->scrollTo(next, QAbstractItemView::EnsureVisible);
					}
				});
			});
		} else {
			const QString ignoreLabel = selectedFileIds.size() > 1
			    ? tr("&Ignore %1 Files").arg(selectedFileIds.size())
			    : tr("&Ignore File");
			auto* ignoreAction = menu.addAction(svgIcon(":/icons/block.svg"), ignoreLabel);
			connect(ignoreAction, &QAction::triggered, this, [this, selectedFileIds, firstSelRow] {
				auto& db = DatabaseManager::instance();
				for (qint64 fid : selectedFileIds) db.setFileIgnored(fid, true);
				m_listModel->setIgnoredBatch(selectedFileIds, true);
				m_listModel->refreshJobFilter();
				m_jobPanel->refresh();
				m_statusLabel->setText(tr("Ignored %1 file(s) — switch to \"Ignored files\" filter to manage them")
				    .arg(selectedFileIds.size()));
				QTimer::singleShot(0, this, [this, firstSelRow] {
					const int n = m_listModel->rowCount();
					if (n > 0) {
						const QModelIndex next = m_listModel->index(qMin(firstSelRow, n - 1), 0);
						m_listView->selectionModel()->setCurrentIndex(next, QItemSelectionModel::ClearAndSelect);
						m_listView->scrollTo(next, QAbstractItemView::EnsureVisible);
					}
				});
			});
		}

		menu.addSeparator();

		const QString removeLabel = imdbFiles.size() > 1
		    ? tr("Remove %1 Files from Library…").arg(imdbFiles.size())
		    : tr("Remove from Library…");
		auto* removeAction = menu.addAction(svgIcon(":/icons/delete.svg"), removeLabel);
		connect(removeAction, &QAction::triggered, this, [this, imdbFiles, firstSelRow] {
			const int n = imdbFiles.size();
			const QString title = n > 1
			    ? tr("Remove %1 Files").arg(n)
			    : tr("Remove File");
			const QString body = n > 1
			    ? tr("%1 files will be removed from MediaCurator.").arg(n)
			    : tr("\"%1\" will be removed from MediaCurator.").arg(imdbFiles.first().filename);

			auto& db = DatabaseManager::instance();
			QSet<QString> folderSet;
			for (const FileRecord& f : imdbFiles)
				folderSet.insert(QFileInfo(f.path).absolutePath());
			bool anyIsScanRoot = false;
			for (const QString& folder : folderSet)
				if (isConfiguredScanRoot(folder)) { anyIsScanRoot = true; break; }
			const int folderCount = anyIsScanRoot ? 0 : folderSet.size();

			const auto choice = showRemoveFileDialog(title, body, /*fileCount=*/n, folderCount);
			if (choice == RemoveFileChoice::Cancelled) return;

			if (choice == RemoveFileChoice::DeleteFolders) {
				qint64 totalBytes = 0;
				QSet<qint64> removedIds;
				for (const QString& folder : folderSet) {
					for (const FileRecord& fr : db.filesUnderPath(folder)) {
						if (removedIds.contains(fr.id)) continue;
						totalBytes += fr.sizeBytes;
						db.deleteJobsForFile(fr.id);
						if (db.deleteFile(fr.id)) {
							m_listModel->removeEntry(fr.id);
							m_jobPanel->removeJobsForFile(fr.id);
							removedIds.insert(fr.id);
						}
					}
				}
				deleteFoldersAsync(folderSet.values(), totalBytes);
				m_statusLabel->setText(tr("Deleted %1 folder(s) (%2 file(s)) from disk")
				    .arg(folderSet.size()).arg(removedIds.size()));
				const int remaining = m_listModel->rowCount();
				if (remaining > 0) {
					const QModelIndex next = m_listModel->index(qMin(firstSelRow, remaining - 1), 0);
					m_listView->selectionModel()->setCurrentIndex(next, QItemSelectionModel::ClearAndSelect);
					m_listView->scrollTo(next, QAbstractItemView::EnsureVisible);
				}
				return;
			}

			const bool deleteFromDisk = (choice == RemoveFileChoice::DeleteFiles);
			int removed = 0;
			for (const FileRecord& f : imdbFiles) {
				db.deleteJobsForFile(f.id);
				if (!db.deleteFile(f.id)) continue;
				if (deleteFromDisk) {
					deleteFileAndSidecarsAsync(f.path);
				}
				m_listModel->removeEntry(f.id);
				// Targeted removal — m_jobPanel->refresh() would re-query and re-derive
				// the entire jobs table (posters, streams, kept-track diffs for every
				// job ever run), which is the "feels like a fresh load" stall this avoids.
				m_jobPanel->removeJobsForFile(f.id);
				++removed;
			}
			m_statusLabel->setText(deleteFromDisk
			    ? tr("Deleted %1 file(s) from disk and library").arg(removed)
			    : tr("Removed %1 file(s) from library").arg(removed));
			const int remaining = m_listModel->rowCount();
			if (remaining > 0) {
				const QModelIndex next = m_listModel->index(qMin(firstSelRow, remaining - 1), 0);
				m_listView->selectionModel()->setCurrentIndex(next, QItemSelectionModel::ClearAndSelect);
				m_listView->scrollTo(next);
			}
		});

		addCopyToFolderMenuAction(menu);
		menu.exec(m_listView->viewport()->mapToGlobal(pos));
	});

	// ── Filter bar ────────────────────────────────────────────────────────────
	m_filterPanel = new McFilterPanel(this);

	connect(m_filterPanel, &McFilterPanel::filterTextChanged,
	        this, [this](const QString& text) {
		// When clearing, remember the selected card so we can scroll back to it
		qint64 anchorId = -1;
		if (text.isEmpty()) {
			const auto sel = m_listView->selectionModel()->selectedIndexes();
			if (!sel.isEmpty())
				anchorId = sel.first().data(McFileListModel::FileRole).value<FileRecord>().id;
		}
		m_listModel->setFilterText(text);
		if (text.isEmpty() && anchorId >= 0) {
			for (int row = 0; row < m_listModel->rowCount(); ++row) {
				const QModelIndex idx = m_listModel->index(row);
				if (idx.data(McFileListModel::FileRole).value<FileRecord>().id == anchorId) {
					m_listView->setCurrentIndex(idx);
					m_listView->scrollTo(idx, QAbstractItemView::PositionAtCenter);
					break;
				}
			}
		}
	});
	connect(m_filterPanel, &McFilterPanel::filterStatusChanged,
	        this, [this](int status) {
		m_listModel->setStatusFilter(status);
	});
	connect(m_filterPanel, &McFilterPanel::quickFiltersChanged,
	        m_listModel, &McFileListModel::setQuickFilters);
	connect(m_filterPanel, &McFilterPanel::sortOrderChanged,
	        this, [this](int order) {
		m_listModel->setSortOrder(order);
		if (auto* d = qobject_cast<McFileCardDelegate*>(m_listView->itemDelegate()))
			d->setActiveDateSortOrder(order);
	});
	connect(m_filterPanel, &McFilterPanel::ratingFilterChanged,
	        m_listModel, &McFileListModel::setRatingFilter);
	connect(m_filterPanel, &McFilterPanel::storageGroupFilterChanged,
	        m_listModel, &McFileListModel::setStorageGroupFilter);
	connect(m_filterPanel, &McFilterPanel::editionFilterChanged,
	        m_listModel, &McFileListModel::setEditionFilter);
	connect(m_filterPanel, &McFilterPanel::hdrDvFilterChanged,
	        m_listModel, &McFileListModel::setHdrDvFilter);
	connect(m_filterPanel, &McFilterPanel::audioFormatFilterChanged,
	        m_listModel, &McFileListModel::setAudioFormatFilter);
	connect(m_filterPanel, &McFilterPanel::redundantOnlyFilterChanged,
	        m_listModel, &McFileListModel::setRedundantOnlyFilter);
	connect(m_listModel, &McFileListModel::redundantGroupCountChanged,
	        m_filterPanel, &McFilterPanel::setRedundantGroupCount);
	connect(m_filterPanel, &McFilterPanel::collectionOnlyFilterChanged,
	        m_listModel, &McFileListModel::setCollectionOnlyFilter);
	connect(m_listModel, &McFileListModel::collectionCountChanged,
	        m_filterPanel, &McFilterPanel::setCollectionCount);
	// Hide Movies/TV/Docs/Misc until the library has at least one classified type.
	connect(m_listModel, &McFileListModel::mediaCategoriesAvailabilityChanged,
	        m_filterPanel, &McFilterPanel::setMediaCategoryFiltersVisible);
	// Also keep the job queue pills in sync when enrichment classifies a file.
	connect(m_listModel, &McFileListModel::mediaCategoriesAvailabilityChanged,
	        this, [this](bool has) {
		if (has) m_jobPanel->setMediaCategoryFiltersVisible(true);
	});

	auto* topWidget = new QWidget(this);
	auto* topLayout = new QVBoxLayout(topWidget);
	topLayout->setContentsMargins(0, 0, 0, 0);
	topLayout->setSpacing(0);

	if (HighscoreClient::instance().isEnabled()) {
		m_highscoreBand = new McHighscoreBand(topWidget);
		m_highscoreBand->setVisible(false);   // hidden until we have data
		topLayout->addWidget(m_highscoreBand);
		connect(m_highscoreBand, &McHighscoreBand::clicked, this, [this] {
			if (!m_highscoreDialog) {
				m_highscoreDialog = new McHighscoreDialog(
				    m_lastHighscoreEntries,
				    AppSettings::instance().value("highscore/playerName").toString(),
				    this);
				m_highscoreDialog->setAttribute(Qt::WA_DeleteOnClose);
				connect(m_highscoreDialog, &QObject::destroyed, this,
				        [this] { m_highscoreDialog = nullptr; });
				connect(m_highscoreDialog, &McHighscoreDialog::refreshRequested,
				        this, [] { HighscoreClient::instance().fetchLeaderboard(); });
				connect(m_highscoreDialog, &McHighscoreDialog::joinRequested, this, [this] {
					const QString name = promptForHighscoreName(currentReclaimedMb());
					if (!name.isEmpty()) {
						m_highscoreDialog->setLocalPlayerName(name);
						submitHighscoreIfDue();
					}
				});
			}
			m_highscoreDialog->show();
			m_highscoreDialog->raise();
			m_highscoreDialog->activateWindow();
		});
	}

	m_downloadQueueBand = new McDownloadQueueBand(topWidget);
	m_downloadQueueBand->setVisible(false);   // hidden until there's an active/queued download
	topLayout->addWidget(m_downloadQueueBand);
	connect(m_downloadQueueBand, &McDownloadQueueBand::clicked, this, [this] {
		if (!m_downloadQueueDialog) {
			m_downloadQueueDialog = new McDownloadQueueDialog(
			    DownloadClientRegistry::instance().allQueueItems(), m_profile->editionTokens(), this);
			m_downloadQueueDialog->setAttribute(Qt::WA_DeleteOnClose);
			connect(m_downloadQueueDialog, &QObject::destroyed, this,
			        [this] { m_downloadQueueDialog = nullptr; });
		}
		m_downloadQueueDialog->show();
		m_downloadQueueDialog->raise();
		m_downloadQueueDialog->activateWindow();
	});

	topLayout->addWidget(m_filterPanel);
	topLayout->addWidget(m_listView, 1);

	splitter->addWidget(topWidget);

	// ── Job panel (bottom) ────────────────────────────────────────────────────
	m_jobPanel = new McJobPanel(this);
	m_jobPanel->setJobQueue(m_jobQueue);
	m_jobPanel->setTmdbConfigured(!m_profile->tmdbApiKey().isEmpty());
	m_jobPanel->setClearLogosEnabled(m_profile->showClearLogos());
	m_jobPanel->setDownloadSceneNfoEnabled(m_profile->downloadSceneNfoEnabled());
	m_jobPanel->setMultiGroupBadgeEnabled(StorageGroupSettings::multipleGroupsInUse());
	m_jobPanel->setFanartOpacity(
	    AppSettings::instance().value("library/fanartOpacity", 5).toInt() / 100.0);
	m_jobPanel->setMinimumHeight(120);
	splitter->addWidget(m_jobPanel);

	// Sync filter-bar combo widths so they align column-by-column across the splitter.
	// Status combos: both already have their minimum widths set (with different padding
	// for the pill delegate), so take the max.
	// Sort combos: neither has an explicit minimum, so measure via AdjustToContents first.
	{
		const auto syncCombos = [](QComboBox* a, QComboBox* b) {
			const auto pol = QComboBox::AdjustToContents;
			const auto polR = QComboBox::AdjustToContentsOnFirstShow;
			a->setSizeAdjustPolicy(pol);
			b->setSizeAdjustPolicy(pol);
			const int w = qMax(a->sizeHint().width(), b->sizeHint().width());
			a->setMinimumWidth(w);
			b->setMinimumWidth(w);
			a->setSizeAdjustPolicy(polR);
			b->setSizeAdjustPolicy(polR);
		};
		syncCombos(m_filterPanel->statusCombo(), m_jobPanel->statusCombo());
		syncCombos(m_filterPanel->sortCombo(),   m_jobPanel->sortCombo());
	}

	connect(m_jobPanel, &McJobPanel::jobsChanged,
	        this, [this](int) { updateJobPanelVisibility(); });

	connect(m_jobPanel, &McJobPanel::previewRequested,
	        this, &McMainWindow::onShowPreview);

	// Reverse of the library's "Find in Queue": select the file's card (or the
	// mega card it's grouped into), clearing library filters only if they hide it.
	connect(m_jobPanel, &McJobPanel::findInLibraryRequested,
	        this, [this](qint64 fileId) {
		const auto fOpt = DatabaseManager::instance().fileById(fileId);
		const QString name = fOpt ? fOpt->filename : tr("File");
		if (revealFileInLibrary(fileId))
			m_statusLabel->setText(tr("Found %1 in the library").arg(name));
		else
			m_statusLabel->setText(tr("%1 is not in the library view").arg(name));
	});

	connect(m_jobPanel, &McJobPanel::playRequested,
	        this, &McMainWindow::launchInDefaultPlayer);

	connect(m_jobPanel, &McJobPanel::editImdbLinkRequested,
	        this, [this](qint64 fileId) {
		const auto fileOpt = DatabaseManager::instance().fileById(fileId);
		if (!fileOpt) return;
		// Prefer DB-saved id so the dialog shows the correct existing link even
		// when no .nfo file is present on disk.
		QString existingId;
		QString exPoster;
		QString exFanart;
		if (const auto pr = DatabaseManager::instance().posterForFile(fileId)) {
			existingId = pr->imdbId;
			exPoster   = pr->imagePath;
			exFanart   = pr->fanartPath;
		}
		if (existingId.isEmpty())
			existingId = NfoParser::readImdbId(fileOpt->path);
		ImdbSearchDialog dlg(fileOpt->path,
		                     smartSuggestedTitle(*fileOpt),
		                     existingId,
		                     m_profile->tmdbApiKey(), this, exPoster, exFanart);
		dlg.setUnderstoodLanguages(m_profile->understoodLanguages());
		dlg.setShowLogos(m_profile->showClearLogos());
		applyExistingTmdb(dlg, fileId);
		if (existingId.isEmpty()) dlg.setAutoSelectSingle(true);
		if (dlg.exec() == QDialog::Accepted) {
			const QString id = dlg.selectedImdbId();
			if (!id.isEmpty()) {
				if (m_profile->writeNfoFiles()) {
					NfoMovieMeta meta;
					meta.tmdbId        = dlg.selectedTmdbId();
					meta.title         = dlg.selectedTitle();
					meta.originalTitle = dlg.selectedOriginalTitle();
					meta.year          = dlg.selectedYear();
					meta.premiered     = dlg.selectedReleaseDate();
					meta.voteAverage   = dlg.selectedVoteAverage();
					meta.voteCount     = dlg.selectedVoteCount();
					NfoParser::writeMovieNfo(fileOpt->path, id, meta);
				}
				PosterManager::instance().refresh(fileId, dlg.selectedPosterPath(), dlg.selectedImageData(), id,
				                                 dlg.selectedVoteAverage(), dlg.selectedVoteCount(),
				                                 dlg.selectedFanartPath(), dlg.selectedTmdbId());
				if (!dlg.selectedLogoPath().isEmpty())
					PosterManager::instance().setUserLogo(fileId, dlg.selectedTmdbId(), id, dlg.selectedLogoPath());
			if (dlg.selectedVoteAverage() > 0) {
					m_listModel->setRatingForFile(fileId, dlg.selectedVoteAverage());
					m_jobPanel->setRatingForFile(fileId, dlg.selectedVoteAverage());
				}
				const QString origLang = McLanguageFlags::iso6392FromIso1(dlg.selectedOriginalLanguage());
				if (!origLang.isEmpty())
					DatabaseManager::instance().updateFileOriginalLanguage(fileId, origLang);
				const QString title = dlg.selectedTitle();
				if (!title.isEmpty()) {
					DatabaseManager::instance().updateDisplayTitle(fileId, title, dlg.selectedYear());
					DatabaseManager::instance().updateOriginalTitle(fileId, dlg.selectedOriginalTitle());
					m_listModel->setDisplayTitleForFile(fileId, title, dlg.selectedYear());
					m_jobPanel->setTitleForFile(fileId, title, dlg.selectedYear());
				}
				const QString mediaType = dlg.selectedMediaType();
				if (!mediaType.isEmpty() && mediaType != QLatin1String(MediaTypes::Unknown)) {
					DatabaseManager::instance().updateMediaType(fileId, mediaType);
					m_listModel->setMediaTypeForFile(fileId, mediaType);
					m_jobPanel->setMediaTypeForFile(fileId, mediaType);
				}
				m_listView->viewport()->repaint();
			}
		}
	});

	// Batch IMDb link editing: process all selected files in order.
	// Files with 1 search result auto-accept silently; ambiguous files show the
	// dialog with Skip / Cancel-all buttons so the user can exit the loop at any time.
	connect(m_jobPanel, &McJobPanel::editImdbLinksRequested,
	        this, [this](const QList<qint64>& fileIds) {
		const int total = fileIds.size();
		for (int i = 0; i < total; ++i) {
			const qint64 fileId = fileIds[i];
			const auto fileOpt = DatabaseManager::instance().fileById(fileId);
			if (!fileOpt) continue;

			QString existingId;
			QString exPoster;
			QString exFanart;
			if (const auto pr = DatabaseManager::instance().posterForFile(fileId)) {
				existingId = pr->imdbId;
				exPoster   = pr->imagePath;
				exFanart   = pr->fanartPath;
			}
			if (existingId.isEmpty())
				existingId = NfoParser::readImdbId(fileOpt->path);

			ImdbSearchDialog dlg(fileOpt->path,
			                     smartSuggestedTitle(*fileOpt),
			                     existingId,
			                     m_profile->tmdbApiKey(), this, exPoster, exFanart);
			dlg.setUnderstoodLanguages(m_profile->understoodLanguages());
			dlg.setShowLogos(m_profile->showClearLogos());
			applyExistingTmdb(dlg, fileId);
			if (existingId.isEmpty()) dlg.setAutoSelectSingle(true);
			dlg.setBatchMode(i + 1, total);

			const int result = dlg.exec();
			if (result == ImdbSearchDialog::CancelBatch) break;
			if (result != QDialog::Accepted) continue;  // Skip or user cancelled

			const QString id = dlg.selectedImdbId();
			if (!id.isEmpty()) {
				if (m_profile->writeNfoFiles()) {
					NfoMovieMeta meta;
					meta.tmdbId        = dlg.selectedTmdbId();
					meta.title         = dlg.selectedTitle();
					meta.originalTitle = dlg.selectedOriginalTitle();
					meta.year          = dlg.selectedYear();
					meta.premiered     = dlg.selectedReleaseDate();
					meta.voteAverage   = dlg.selectedVoteAverage();
					meta.voteCount     = dlg.selectedVoteCount();
					NfoParser::writeMovieNfo(fileOpt->path, id, meta);
				}
				PosterManager::instance().refresh(fileId, dlg.selectedPosterPath(), dlg.selectedImageData(), id,
				                                 dlg.selectedVoteAverage(), dlg.selectedVoteCount(),
				                                 dlg.selectedFanartPath(), dlg.selectedTmdbId());
				if (!dlg.selectedLogoPath().isEmpty())
					PosterManager::instance().setUserLogo(fileId, dlg.selectedTmdbId(), id, dlg.selectedLogoPath());
			if (dlg.selectedVoteAverage() > 0) {
					m_listModel->setRatingForFile(fileId, dlg.selectedVoteAverage());
					m_jobPanel->setRatingForFile(fileId, dlg.selectedVoteAverage());
				}
				const QString origLang = McLanguageFlags::iso6392FromIso1(dlg.selectedOriginalLanguage());
				if (!origLang.isEmpty())
					DatabaseManager::instance().updateFileOriginalLanguage(fileId, origLang);
				const QString title = dlg.selectedTitle();
				if (!title.isEmpty()) {
					DatabaseManager::instance().updateDisplayTitle(fileId, title, dlg.selectedYear());
					DatabaseManager::instance().updateOriginalTitle(fileId, dlg.selectedOriginalTitle());
					m_listModel->setDisplayTitleForFile(fileId, title, dlg.selectedYear());
					m_jobPanel->setTitleForFile(fileId, title, dlg.selectedYear());
				}
				const QString mediaType = dlg.selectedMediaType();
				if (!mediaType.isEmpty() && mediaType != QLatin1String(MediaTypes::Unknown)) {
					DatabaseManager::instance().updateMediaType(fileId, mediaType);
					m_listModel->setMediaTypeForFile(fileId, mediaType);
					m_jobPanel->setMediaTypeForFile(fileId, mediaType);
				}
			}
		}
		m_listView->viewport()->repaint();
		m_jobPanel->repaintCards();
	});

	connect(m_jobPanel, &McJobPanel::refreshPosterRequested,
	        this, [](qint64 fileId) {
		PosterManager::instance().refresh(fileId);
	});

	connect(m_jobPanel, &McJobPanel::refreshPosterBatchRequested,
	        this, [](const QList<qint64>& fileIds) {
		PosterManager::instance().refreshBatch(fileIds);
	});

	connect(m_jobPanel, &McJobPanel::downloadSubtitlesRequested,
	        this, [this](qint64 fileId) {
		const auto fileOpt = DatabaseManager::instance().fileById(fileId);
		if (!fileOpt) return;
		const FileRecord& file = *fileOpt;

		if (m_profile->openSubtitlesApiKey().isEmpty()) {
			QMessageBox::information(this, tr("Download Subtitles"),
				tr("No OpenSubtitles API key configured.\n"
				   "Go to Settings → OpenSubtitles to add your key."));
			return;
		}

		QString imdbId;
		if (const auto pr = DatabaseManager::instance().posterForFile(file.id))
			imdbId = pr->imdbId;
		if (imdbId.isEmpty())
			imdbId = NfoParser::readImdbId(file.path);
		if (imdbId.isEmpty()) {
			QMessageBox::information(this, tr("Download Subtitles"),
				tr("No IMDb ID found for \"%1\".\n"
				   "Use \"Edit Movie Metadata\" to identify the movie first.").arg(file.filename));
			return;
		}

		const auto streams  = DatabaseManager::instance().streamsForFile(file.id);
		const auto remaining = streamsRemainingForFile(fileId, streams, m_listModel);
		const QStringList missingIso6392 =
			Mc::missingSubtitleLanguages(remaining, m_profile->understoodLanguages());

		if (missingIso6392.isEmpty()) {
			QMessageBox::information(this, tr("Download Subtitles"),
				tr("All subtitle languages are already covered for \"%1\".").arg(file.filename));
			return;
		}

		const QString filePath = file.path;
		const QString movieTitle = file.displayTitle.isEmpty()
		    ? QFileInfo(filePath).completeBaseName()
		    : (file.displayYear > 0
		        ? QStringLiteral("%1 (%2)").arg(file.displayTitle).arg(file.displayYear)
		        : file.displayTitle);
		auto* dlg = new Mc::McSubtitleDownloadDialog(
			m_profile->openSubtitlesApiKey(),
			m_profile->openSubtitlesUsername(),
			m_profile->openSubtitlesPassword(),
			imdbId, missingIso6392, filePath, file.durationSec,
			m_profile->editionTokens(), m_profile->computeSubtitleMovieHash(),
			streams, movieTitle, this);
		dlg->setAttribute(Qt::WA_DeleteOnClose);
		connect(dlg, &Mc::McSubtitleDownloadDialog::downloadComplete, this,
			[this, fileId, filePath](int downloaded) {
				if (downloaded == 0) return;
				auto& db = DatabaseManager::instance();
				const auto existing = db.streamsForFile(fileId);
				QList<StreamRecord> containerStreams;
				for (const auto& s : existing)
					if (!s.isExternal) containerStreams << s;
				const auto sidecars = ScanWorker::scanSidecarSubtitles(
					filePath, ScanWorker::nextSidecarStreamIndex(containerStreams),
					m_profile->detectSidecarSubtitleLanguage());
				auto allStreams = containerStreams;
				allStreams.append(sidecars);
				db.insertStreams(fileId, allStreams);
				m_jobPanel->refresh();
				m_statusLabel->setText(
					tr("Downloaded %1 subtitle(s) for %2").arg(downloaded)
						.arg(QFileInfo(filePath).fileName()));
			});
		dlg->open();
	});

	connect(m_jobPanel, &McJobPanel::downloadSceneNfoRequested,
	        this, [this](qint64 fileId) {
		const auto fileOpt = DatabaseManager::instance().fileById(fileId);
		if (!fileOpt) return;
		const FileRecord& file = *fileOpt;

		QString imdbId;
		if (const auto pr = DatabaseManager::instance().posterForFile(file.id))
			imdbId = pr->imdbId;
		if (imdbId.isEmpty())
			imdbId = NfoParser::readImdbId(file.path);

		const QString filePath = file.path;
		const QString movieTitle = file.displayTitle.isEmpty()
		    ? QFileInfo(filePath).completeBaseName()
		    : (file.displayYear > 0
		        ? QStringLiteral("%1 (%2)").arg(file.displayTitle).arg(file.displayYear)
		        : file.displayTitle);
		auto* dlg = new Mc::McSceneNfoDownloadDialog(filePath, imdbId, movieTitle, this);
		dlg->setAttribute(Qt::WA_DeleteOnClose);
		connect(dlg, &Mc::McSceneNfoDownloadDialog::downloadSucceeded, this,
			[this, fileId, filePath](const QByteArray& rawContent) {
				auto& db = DatabaseManager::instance();
				db.updateSceneNfo(fileId, true, NfoParser::decodeSceneNfoBytes(rawContent));
				if (!m_profile->writeNfoFiles())
					NfoParser::writeSceneNfoFile(filePath, rawContent);
				m_jobPanel->refresh();
				m_statusLabel->setText(
					tr("Downloaded scene NFO for %1").arg(QFileInfo(filePath).fileName()));
			});
		dlg->open();
	});

#ifdef QT_DEBUG
	connect(m_jobPanel, &McJobPanel::debugReviewRequested,
	        this, [this](qint64 jobId) {
		m_jobQueue->debugTriggerReview(jobId);
	});
#endif

	splitter->setStretchFactor(0, 3);
	splitter->setStretchFactor(1, 1);
	splitter->setSizes({ 450, 160 });

	setCentralWidget(splitter);
	applyDarkBackgrounds();
}

void McMainWindow::applyDarkBackgrounds()
{
	// QListView's viewport defaults to a light Base on Windows until the first
	// delegate paint — fill every ancestor with the themed Window/Base colors so
	// the gap between splash.finish() and the first card paint isn't a white flash.
	const QColor win  = palette().color(QPalette::Window);
	const QColor base = palette().color(QPalette::Base);
	const QColor alt  = palette().color(QPalette::AlternateBase);

	auto fill = [](QWidget* w, const QColor& window, const QColor& baseColor,
	               const QColor& altColor) {
		if (!w) return;
		w->setAutoFillBackground(true);
		QPalette pal = w->palette();
		pal.setColor(QPalette::Window, window);
		pal.setColor(QPalette::Base, baseColor);
		pal.setColor(QPalette::AlternateBase, altColor);
		w->setPalette(pal);
	};

	fill(this, win, base, alt);
	fill(m_splitter, win, base, alt);
	fill(m_filterPanel, win, base, alt);
	fill(m_listView, win, base, alt);
	if (m_listView && m_listView->viewport())
		fill(m_listView->viewport(), base, base, alt);
	fill(m_jobPanel, win, base, alt);
	if (m_menuBar)
		fill(m_menuBar, win, base, alt);
#ifdef Q_OS_WIN
	if (m_titleBar)
		fill(m_titleBar, win, base, alt);
#endif
	if (auto* sb = statusBar())
		fill(sb, win, base, alt);
	for (auto* tb : findChildren<QToolBar*>())
		fill(tb, win, base, alt);
}

void McMainWindow::attachSplash(QSplashScreen* splash, const QIcon& appIcon)
{
	m_splash      = splash;
	m_startupIcon = appIcon;
	// Queued so this runs on the first app.exec() iteration, not during main().
	QMetaObject::invokeMethod(this, &McMainWindow::dismissSplash, Qt::QueuedConnection);
}

void McMainWindow::dismissSplash()
{
	if (m_splashDismissed)
		return;
	m_splashDismissed = true;

	if (windowState() & Qt::WindowMinimized)
		setWindowState(windowState() & ~Qt::WindowMinimized);

	// Paint the full UI while still off-screen so the first visible frame is
	// already the dark themed surface, not the Win32 default white client area.
	if (!internalWinId())
		winId();
	setNativeWindowBackground();
#ifdef Q_OS_WIN
	if (m_titleBar)
		disableSystemMaximizeAnimation();
#endif
	flushWidgetRepaints(this);
	QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
#ifdef Q_OS_WIN
	RedrawWindow(reinterpret_cast<HWND>(winId()), nullptr, nullptr,
	             RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
#endif

	setAttribute(Qt::WA_DontShowOnScreen, false);
	showNormal();
	ensureOnScreen();

	if (m_splash) {
		m_splash->hide();
		m_splash = nullptr;
	}

	raise();
	activateWindow();

	if (!m_startupIcon.isNull())
		setWindowIcon(m_startupIcon);
	if (QWindow* wh = windowHandle())
		wh->setIcon(m_startupIcon);
#ifdef Q_OS_WIN
	if (m_titleBar && !m_startupIcon.isNull())
		m_titleBar->setTitleBarWindowIcon(m_startupIcon);
#endif

	QMetaObject::invokeMethod(this, &McMainWindow::completeStartup, Qt::QueuedConnection);
}

void McMainWindow::ensureOnScreen()
{
	QScreen* screen = nullptr;
	if (QWindow* wh = windowHandle())
		screen = wh->screen();
	if (!screen)
		screen = QGuiApplication::primaryScreen();
	if (!screen)
		return;

	const QRect avail = screen->availableGeometry();
	QRect geo = frameGeometry();

	const bool offScreen = !avail.intersects(geo)
	    || geo.width() < minimumWidth() / 2
	    || geo.height() < minimumHeight() / 2;

	if (offScreen) {
		const int w = qBound(minimumWidth(), width(), avail.width() - 80);
		const int h = qBound(minimumHeight(), height(), avail.height() - 80);
		const int x = avail.x() + (avail.width() - w) / 2;
		const int y = avail.y() + (avail.height() - h) / 2;
		setGeometry(x, y, w, h);
	}
}

void McMainWindow::paintEvent(QPaintEvent* event)
{
	// Native Win32 HWND defaults to white until Qt children paint — fill immediately.
	QPainter p(this);
	p.fillRect(event->rect(), palette().color(QPalette::Window));
	QMainWindow::paintEvent(event);
}

bool McMainWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result)
{
#ifdef Q_OS_WIN
	if (eventType == "windows_generic_MSG" || eventType == "windows_dispatcher_MSG") {
		const auto* msg = static_cast<MSG*>(message);
		if (msg->message == WM_ERASEBKGND) {
			// Skip the erase entirely rather than filling the invalidated rect
			// with the theme background color: McMainWindow::paintEvent()
			// already fills that same rect with real content moments later,
			// so painting it here first just produces two visibly different
			// frames in quick succession — which read as a flash on
			// something as small as a single card's hover repaint, since
			// WM_ERASEBKGND fires for *any* invalidated region anywhere in
			// the widget tree, not just top-level resizes. Leaving the old
			// pixels in place until the real repaint lands avoids that extra
			// frame; DontShowOnScreen already keeps the window off-screen
			// for its actual first paint (see dismissSplash()), so there's
			// no bare-white-erase moment to guard against here either.
			if (result)
				*result = 1;
			return true;
		} else if (msg->message == WM_NCCALCSIZE && m_titleBar) {
			if (handleNcCalcSize(message, result))
				return true;
		} else if (msg->message == WM_NCHITTEST && m_titleBar) {
			if (handleNcHitTest(message, result))
				return true;
		} else if (msg->message == WM_NCRBUTTONUP && msg->wParam == HTCAPTION && m_titleBar) {
			// Windows won't open the system menu for a caption it doesn't
			// draw, so ask for it. This is the message the taskbar sends for
			// the same menu; it has no name in the SDK headers. Letting
			// Windows open the menu, rather than calling TrackPopupMenu()
			// here, keeps its items enabled/disabled to match the window
			// state and lets tools like AlwaysOnTop add theirs.
			constexpr UINT kPopupSystemMenu = 0x0313;
			PostMessageW(msg->hwnd, kPopupSystemMenu, 0, msg->lParam);
			if (result)
				*result = 0;
			return true;
		} else if (msg->message == WM_NCACTIVATE && m_titleBar) {
			// With the native caption removed there's no non-client area left
			// to (de)activate-paint; forcing lParam=-1 tells DefWindowProc to
			// skip that repaint. Without this, the activate/deactivate pair
			// Windows sends around a taskbar-click restore from minimized
			// shows as a double flash.
			if (result)
				*result = DefWindowProc(msg->hwnd, msg->message, msg->wParam, -1);
			return true;
		}
	}
#endif
	return QMainWindow::nativeEvent(eventType, message, result);
}

#ifdef Q_OS_WIN
bool McMainWindow::handleNcCalcSize(void* message, qintptr* result)
{
	auto* msg = static_cast<MSG*>(message);
	if (!msg->wParam)
		return false;   // rare FALSE case — let default handling deal with it

	auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(msg->lParam);
	if (IsZoomed(msg->hwnd)) {
		// Standard fix for maximized frameless windows overlapping the taskbar
		// / spilling past monitor edges: pull the reported client rect in by
		// the OS's own invisible-border thickness on all four sides.
		const UINT dpi = GetDpiForWindow(msg->hwnd);
		const int fx = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
		const int fy = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
		params->rgrc[0].left   += fx;
		params->rgrc[0].right  -= fx;
		params->rgrc[0].top    += fy;
		params->rgrc[0].bottom -= fy;
	}
	// Not maximized: shrink the client rect by 1 physical pixel on every side
	// instead of leaving it exactly equal to the window rect. A live A/B test
	// (temporarily disabling this handler entirely) traced a black flash
	// during interactive resize drags to a genuinely zero non-client area —
	// DWM has nothing left of its own to anchor live-resize double-buffering
	// to. A 1px sliver is imperceptible (still no visible native titlebar/
	// border — McTitleBar fills the rest) but gives DWM back enough real
	// non-client area to take over compositing the resize border again.
	params->rgrc[0].left   += 1;
	params->rgrc[0].top    += 1;
	params->rgrc[0].right  -= 1;
	params->rgrc[0].bottom -= 1;
	if (result)
		*result = 0;
	return true;
}

bool McMainWindow::handleNcHitTest(void* message, qintptr* result)
{
	auto* msg = static_cast<MSG*>(message);
	const int xPhys = static_cast<short>(LOWORD(msg->lParam));
	const int yPhys = static_cast<short>(HIWORD(msg->lParam));

	RECT wr;
	GetWindowRect(msg->hwnd, &wr);
	const UINT dpi = GetDpiForWindow(msg->hwnd);
	const int borderX = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
	const int borderY = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);

	const bool maximized = IsZoomed(msg->hwnd);
	const auto titleBarHit = [&]() -> LRESULT {
		const qreal dpr = windowHandle() ? windowHandle()->devicePixelRatio() : 1.0;
		const QPoint logicalGlobal = (QPointF(xPhys, yPhys) / dpr).toPoint();
		QPoint local = m_titleBar->mapFromGlobal(logicalGlobal);
		// Maximized, the bar starts just below the screen edge (see
		// handleNcCalcSize()); the edge itself should still count as the bar.
		if (maximized)
			local.setY(qMax(0, local.y()));
		if (!m_titleBar->rect().contains(local))
			return HTNOWHERE;
		return m_titleBar->isDragRegion(local) ? HTCAPTION : HTCLIENT;
	};

	if (maximized) {
		// No resize edges, but the bar still has to be a caption for dragging,
		// double-click to restore and the system menu to work.
		if (result)
			*result = titleBarHit() == HTCAPTION ? HTCAPTION : HTCLIENT;
		return true;
	}

	const bool left   = xPhys < wr.left + borderX;
	const bool right  = xPhys >= wr.right - borderX;
	const bool top    = yPhys < wr.top + borderY;
	const bool bottom = yPhys >= wr.bottom - borderY;

	// The top resize band takes priority over the titlebar's own
	// hit-testing (buttons/drag area) below — McTitleBar sits flush
	// against the very top of the window, so without this check its
	// rect swallows the whole top edge and top-edge/corner resizing is
	// never reachable at all. This matches native window behavior,
	// where the outermost strip of the caption is still a resize handle.
	if (top) {
		LRESULT hit = HTTOP;
		if (left)       hit = HTTOPLEFT;
		else if (right) hit = HTTOPRIGHT;
		if (result)
			*result = hit;
		return true;
	}

	// Buttons take priority over the remaining (non-top) resize-edge
	// bands below so clicks near them are never stolen by an edge/corner
	// resize hit-test.
	if (const LRESULT barHit = titleBarHit(); barHit != HTNOWHERE) {
		if (result)
			*result = barHit;
		return true;
	}

	LRESULT hit = HTCLIENT;
	if (bottom && left)       hit = HTBOTTOMLEFT;
	else if (bottom && right) hit = HTBOTTOMRIGHT;
	else if (left)            hit = HTLEFT;
	else if (right)           hit = HTRIGHT;
	else if (bottom)          hit = HTBOTTOM;

	if (hit != HTCLIENT) {
		if (result)
			*result = hit;
		return true;
	}

	if (result)
		*result = HTCLIENT;
	return true;
}
#endif

void McMainWindow::setNativeWindowBackground()
{
#ifdef Q_OS_WIN
	if (!internalWinId())
		return;
	const QColor bg = palette().color(QPalette::Window);
	const COLORREF cref = RGB(bg.red(), bg.green(), bg.blue());
	if (m_nativeBgBrush)
		DeleteObject(static_cast<HBRUSH>(m_nativeBgBrush));
	m_nativeBgBrush = CreateSolidBrush(cref);
	SetClassLongPtr(reinterpret_cast<HWND>(winId()), GCLP_HBRBACKGROUND,
	                reinterpret_cast<LONG_PTR>(m_nativeBgBrush));
#endif
}

#ifdef Q_OS_WIN
void McMainWindow::disableSystemMaximizeAnimation()
{
	if (!internalWinId())
		return;
	const BOOL disable = TRUE;
	DwmSetWindowAttribute(reinterpret_cast<HWND>(winId()), DWMWA_TRANSITIONS_FORCEDISABLED,
	                       &disable, sizeof(disable));
}

void McMainWindow::minimizeToTray()
{
	if (!QSystemTrayIcon::isSystemTrayAvailable()) {
		showMinimized();
		return;
	}
	if (!m_trayIcon) {
		m_trayIcon = new QSystemTrayIcon(windowIcon(), this);

		// Polled rather than hooked into every status update, so jobs, scans,
		// analyze and copies are all covered. Owned by the icon, so it only
		// runs while the app is in the tray.
		auto* toolTipTimer = new QTimer(m_trayIcon);
		connect(toolTipTimer, &QTimer::timeout, this, &McMainWindow::updateTrayToolTip);
		toolTipTimer->start(1000);

		auto* menu = new QMenu(this);
		connect(menu->addAction(tr("Show MediaCurator")), &QAction::triggered,
		        this, &McMainWindow::restoreFromTray);
		menu->addSeparator();
		// Goes through the normal close() -> closeEvent() teardown (active-job
		// confirmation, single-instance lock release, etc.) — not bypassed.
		connect(menu->addAction(tr("Exit")), &QAction::triggered, this, &QWidget::close);
		m_trayIcon->setContextMenu(menu);

		connect(m_trayIcon, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
			if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick)
				restoreFromTray();
		});
	}
	updateTrayToolTip();
	m_trayIcon->show();
	hide();   // not close() — must not go through closeEvent()
}

void McMainWindow::updateTrayToolTip()
{
	if (!m_trayIcon)
		return;

	// Windows cuts tray tooltips off at 127 characters, so titles are shortened
	// to fit and the percentage goes in front of them.
	constexpr int kMaxLength = 127;
	constexpr int kMaxJobLines = 3;
	const auto elided = [](const QString& text, int maxLength) {
		return text.size() <= maxLength ? text : text.left(maxLength - 1).trimmed() + QChar(0x2026);
	};

	QString tip = tr("MediaCurator");
	if (m_runningJobNames.isEmpty()) {
		// Scan/analyze/copy progress, or the outcome of the last operation.
		tip += QLatin1Char('\n');
		tip += elided(m_statusLabel->text(), kMaxLength - static_cast<int>(tip.size()));
	} else {
		QList<qint64> jobIds = m_runningJobNames.keys();
		std::sort(jobIds.begin(), jobIds.end());   // stable line order between updates

		QStringList details;
		if (jobIds.size() > 1)
			details << tr("%1 running").arg(jobIds.size());
		if (const int queued = DatabaseManager::instance().queuedJobCount(); queued > 0)
			details << tr("%1 queued").arg(queued);
		if (!details.isEmpty())
			tip += QStringLiteral(" — ") + details.join(QStringLiteral(", "));

		const int lines      = qMin(static_cast<int>(jobIds.size()), kMaxJobLines);
		const int lineLength = (kMaxLength - static_cast<int>(tip.size())) / lines - 1;   // -1: newline
		for (int i = 0; i < lines; ++i) {
			const int pct = m_runningJobProgress.value(jobIds[i], 0);
			const QString prefix = pct >= 100 ? tr("Finishing: ") : tr("%1%: ").arg(pct);
			tip += QLatin1Char('\n') + prefix
			       + elided(m_runningJobNames.value(jobIds[i]), lineLength - static_cast<int>(prefix.size()));
		}
	}

	if (tip != m_trayIcon->toolTip())
		m_trayIcon->setToolTip(tip);
}
#endif

void McMainWindow::restoreFromTray()
{
	showNormal();
	raise();
	activateWindow();
#ifdef Q_OS_WIN
	if (m_trayIcon) {
		m_trayIcon->hide();
		m_trayIcon->deleteLater();
		m_trayIcon = nullptr;
	}
#endif
}

void McMainWindow::completeStartup()
{
	if (m_startupCompleteDone)
		return;
	m_startupCompleteDone = true;

	updateJobPanelVisibility(/*forceShow=*/true);

	if (AppSettings::instance().value("onboarding/seenVersion", 0).toInt() < McOnboardingDialog::CurrentVersion) {
		McOnboardingDialog dlg(this);
		dlg.exec();
		AppSettings::instance().setValue("onboarding/seenVersion", McOnboardingDialog::CurrentVersion);
	}

	QTimer::singleShot(2000, this, [] { UpdateChecker::instance().check(/*silent=*/true); });

	if (HighscoreClient::instance().isEnabled())
		HighscoreClient::instance().fetchLeaderboard();

	DownloadClientRegistry::instance().reconfigureAll();
	updateDownloadQueueVisibility();

	StoragePriceService::instance().refreshIfStale();

	startBackgroundLibraryLoad();
}

void McMainWindow::startBackgroundLibraryLoad()
{
	if (m_backgroundLoadStarted || !m_loadThread)
		return;
	m_backgroundLoadStarted = true;
	m_loadThread->start();
}

void McMainWindow::setupActions()
{
	m_actScanFolder = new QAction(tr("Add Folder…"), this);
	m_actScanFolder->setShortcut(QKeySequence("Ctrl+O"));
	m_actScanFolder->setToolTip(tr("Add a folder to the library and scan it (Ctrl+O)"));
	m_actScanFolder->setIcon(svgIcon(":/icons/folder_open.svg"));
	connect(m_actScanFolder, &QAction::triggered, this, &McMainWindow::onScanFolder);

	m_actScanLibrary = new QAction(tr("Scan Library"), this);
	m_actScanLibrary->setShortcut(QKeySequence("Ctrl+Shift+O"));
	m_actScanLibrary->setToolTip(tr("Rescan all library folders (Ctrl+Shift+O)"));
	m_actScanLibrary->setIcon(svgIcon(":/icons/refresh.svg"));
	connect(m_actScanLibrary, &QAction::triggered, this, &McMainWindow::onScanLibrary);

	m_actQuickScan = new QAction(tr("Quick Scan"), this);
	m_actQuickScan->setShortcut(QKeySequence("Ctrl+Shift+Q"));
	m_actQuickScan->setToolTip(tr("Only look for newly added movie folders — skips anything already "
	                              "in the library, so it finishes much faster than Scan Library "
	                              "(Ctrl+Shift+Q)"));
	m_actQuickScan->setIcon(svgIcon(":/icons/refresh.svg"));
	connect(m_actQuickScan, &QAction::triggered, this, &McMainWindow::onQuickScan);

	m_actLibraryFolders = new QAction(tr("Manage Library Folders…"), this);
	m_actLibraryFolders->setToolTip(tr("View and remove folders from the library database"));
	m_actLibraryFolders->setIcon(svgIcon(":/icons/delete.svg"));
	connect(m_actLibraryFolders, &QAction::triggered, this, &McMainWindow::onRemoveFolder);

	m_actAnalyze = new QAction(tr("Analyze Library"), this);
	m_actAnalyze->setShortcut(QKeySequence("Ctrl+Shift+A"));
	m_actAnalyze->setToolTip(tr("Run rule engine across all files and propose jobs (Ctrl+Shift+A)"));
	m_actAnalyze->setIcon(svgIcon(":/icons/manage_search.svg"));
	connect(m_actAnalyze, &QAction::triggered, this, &McMainWindow::onAnalyzeLibrary);

	m_actQuickAnalyze = new QAction(tr("Quick Analyze"), this);
	m_actQuickAnalyze->setToolTip(tr("Only analyze files that have never been analyzed before — skips "
	                                 "anything that already has a job, so a policy change won't be "
	                                 "picked up here (use Analyze Library for that)"));
	m_actQuickAnalyze->setIcon(svgIcon(":/icons/manage_search.svg"));
	connect(m_actQuickAnalyze, &QAction::triggered, this, &McMainWindow::onQuickAnalyze);

	m_actSimulate = new QAction(tr("Simulate Policy…"), this);
	m_actSimulate->setShortcut(QKeySequence("Ctrl+Shift+W"));
	m_actSimulate->setToolTip(tr("Preview what the current policy would remove — no jobs are created (Ctrl+Shift+W)"));
	m_actSimulate->setIcon(svgIcon(":/icons/visibility.svg"));
	connect(m_actSimulate, &QAction::triggered, this, &McMainWindow::onSimulate);

	m_actSettings = new QAction(tr("Settings…"), this);
	m_actSettings->setToolTip(tr("Edit language preferences and external tool paths"));
	m_actSettings->setIcon(svgIcon(":/icons/settings.svg"));
	connect(m_actSettings, &QAction::triggered, this, &McMainWindow::onSettings);

	m_actRefresh = new QAction(tr("Refresh"), this);
	m_actRefresh->setShortcut(QKeySequence::Refresh);
	m_actRefresh->setToolTip(tr("Reload library from database (F5)"));
	m_actRefresh->setIcon(svgIcon(":/icons/refresh.svg"));
	connect(m_actRefresh, &QAction::triggered, this, &McMainWindow::onRefreshView);

	m_actToggleQueue = new QAction(tr("Job Queue"), this);
	m_actToggleQueue->setCheckable(true);
	m_actToggleQueue->setToolTip(tr("Show / hide the job queue panel"));
	m_actToggleQueue->setIcon(svgIcon(":/icons/playlist_add_check.svg"));
	connect(m_actToggleQueue, &QAction::toggled, this, [this](bool checked) {
		m_jobPanelPinned = !checked;
		AppSettings::instance().setValue("mainWindow/queueHidden", m_jobPanelPinned);
		updateJobPanelVisibility();
	});

	if (HighscoreClient::instance().isEnabled()) {
		m_actToggleHighscore = new QAction(tr("Leaderboard"), this);
		m_actToggleHighscore->setCheckable(true);
		m_actToggleHighscore->setToolTip(tr("Show / hide the leaderboard band"));
		m_actToggleHighscore->setIcon(svgIcon(":/icons/star.svg"));
		connect(m_actToggleHighscore, &QAction::toggled, this, [this](bool checked) {
			m_highscoreBandPinned = !checked;
			AppSettings::instance().setValue("mainWindow/highscoreHidden", m_highscoreBandPinned);
			updateHighscoreVisibility();
		});
	}

	m_actToggleDownloadQueue = new QAction(tr("Download Queue"), this);
	m_actToggleDownloadQueue->setCheckable(true);
	m_actToggleDownloadQueue->setToolTip(tr("Show / hide the download queue band"));
	m_actToggleDownloadQueue->setIcon(svgIcon(":/icons/add_to_queue.svg"));
	m_actToggleDownloadQueue->setVisible(false);   // shown once a download-client integration is configured
	connect(m_actToggleDownloadQueue, &QAction::toggled, this, [this](bool checked) {
		m_downloadQueueBandPinned = !checked;
		AppSettings::instance().setValue("mainWindow/downloadQueueHidden", m_downloadQueueBandPinned);
		updateDownloadQueueVisibility();
	});
}

void McMainWindow::setupTitleBar()
{
#ifdef Q_OS_WIN
	// Custom-drawn titlebar (see nativeEvent's WM_NCCALCSIZE/WM_NCHITTEST
	// handling below) so a minimize-to-tray button can sit next to the
	// normal minimize button — Qt can't inject a widget into the native
	// OS-drawn titlebar. m_menuBar is built manually here (rather than via
	// the parameterless menuBar() accessor) because QMainWindow::menuBar()
	// silently creates and re-installs a brand-new QMenuBar via
	// setMenuWidget() whenever the current menu-widget slot isn't already a
	// bare QMenuBar — which it no longer is once this container occupies it.
	m_titleBar = new McTitleBar(this);
	auto* container = new QWidget(this);
	auto* vbox = new QVBoxLayout(container);
	vbox->setContentsMargins(0, 0, 0, 0);
	vbox->setSpacing(0);
	m_menuBar = new QMenuBar(container);
	vbox->addWidget(m_titleBar);
	vbox->addWidget(m_menuBar);
	setMenuWidget(container);

	connect(m_titleBar, &McTitleBar::minimizeRequested, this, &QWidget::showMinimized);
	connect(m_titleBar, &McTitleBar::maximizeRestoreRequested, this, [this] {
		isMaximized() ? showNormal() : showMaximized();
	});
	connect(m_titleBar, &McTitleBar::closeRequested, this, &QWidget::close);
	connect(m_titleBar, &McTitleBar::minimizeToTrayRequested, this, &McMainWindow::minimizeToTray);
	m_titleBar->setTitleText(windowTitle());
#else
	m_menuBar = menuBar();   // unchanged native titlebar/menu bar elsewhere
#endif
}

void McMainWindow::setupToolBar()
{
	auto* tb = addToolBar(tr("Main"));
	tb->setObjectName("mainToolBar");   // needed for saveState/restoreState
	tb->setMovable(false);
	tb->setIconSize({ 24, 24 });
	tb->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);

	{
		const QColor h = tb->palette().color(QPalette::Highlight);
		const auto rgbaStr = [&](int alpha) {
			return QStringLiteral("rgba(%1,%2,%3,%4)").arg(h.red()).arg(h.green()).arg(h.blue()).arg(alpha);
		};
		tb->setStyleSheet(
		    "QToolButton {"
		    "  padding: 4px 8px;"
		    "  border-radius: 4px;"
		    "  border: none;"
		    "}"
		    "QToolButton:hover {"
		    "  background: rgba(128,128,128,50);"
		    "}"
		    "QToolButton:pressed {"
		    "  background: rgba(128,128,128,90);"
		    "}"
		    "QToolButton:checked { background: " + rgbaStr(140) + "; }"
		    "QToolButton:checked:hover { background: " + rgbaStr(170) + "; }");
	}

	tb->addAction(m_actScanFolder);
	tb->addSeparator();
	tb->addAction(m_actScanLibrary);
	tb->addAction(m_actQuickScan);
	tb->addSeparator();
	tb->addAction(m_actAnalyze);
	tb->addAction(m_actQuickAnalyze);
	tb->addSeparator();
	tb->addAction(m_actSimulate);
	tb->addSeparator();
	tb->addAction(m_actToggleQueue);
	if (m_actToggleHighscore)
		tb->addAction(m_actToggleHighscore);
	tb->addAction(m_actToggleDownloadQueue);
	tb->addSeparator();
	tb->addAction(m_actRefresh);

	// Settings pushed to the far right via a spacer widget
	auto* spacer = new QWidget(this);
	spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
	tb->addWidget(spacer);
	tb->addAction(m_actSettings);
}

void McMainWindow::setupMenuBar()
{
	// File menu
	QMenu* fileMenu = m_menuBar->addMenu(tr("&File"));
	fileMenu->addAction(m_actScanFolder);
	fileMenu->addSeparator();
	fileMenu->addAction(m_actScanLibrary);
	fileMenu->addAction(m_actQuickScan);
	fileMenu->addSeparator();
	fileMenu->addAction(m_actLibraryFolders);
	fileMenu->addSeparator();
	auto* quitAction = new QAction(svgIcon(":/icons/logout.svg"), tr("&Quit"), this);
	quitAction->setShortcut(QKeySequence::Quit);
	connect(quitAction, &QAction::triggered, this, &QWidget::close);
	fileMenu->addAction(quitAction);

	// View menu
	QMenu* viewMenu = m_menuBar->addMenu(tr("&View"));
	viewMenu->addAction(m_actRefresh);
	viewMenu->addSeparator();

	// Job Queue toggle — custom widget draws full-row hover + inset pill when checked,
	// matching the toolbar toggle style without native platform checkmark rendering.
	{
		const QColor h   = palette().color(QPalette::Highlight);
		const QColor hov = h.lighter(175);

		auto* wa     = new QWidgetAction(viewMenu);
		auto* toggle = new McQueueToggle(
		    svgIcon(":/icons/playlist_add_check.svg"),
		    tr("Job Queue"),
		    hov,
		    QColor(h.red(), h.green(), h.blue(), 140),
		    QColor(h.red(), h.green(), h.blue(), 180),
		    viewMenu);
		toggle->setChecked(m_actToggleQueue->isChecked());

		toggle->onToggled = [this, viewMenu](bool on) {
			m_actToggleQueue->setChecked(on);
			viewMenu->hide();
		};

		m_menuQueueBtn = toggle;
		wa->setDefaultWidget(toggle);
		viewMenu->addAction(wa);
	}

	// Leaderboard toggle — same McQueueToggle widget, reused as-is.
	if (m_actToggleHighscore) {
		const QColor h   = palette().color(QPalette::Highlight);
		const QColor hov = h.lighter(175);

		auto* wa     = new QWidgetAction(viewMenu);
		auto* toggle = new McQueueToggle(
		    svgIcon(":/icons/star.svg"),
		    tr("Leaderboard"),
		    hov,
		    QColor(h.red(), h.green(), h.blue(), 140),
		    QColor(h.red(), h.green(), h.blue(), 180),
		    viewMenu);
		toggle->setChecked(m_actToggleHighscore->isChecked());

		toggle->onToggled = [this, viewMenu](bool on) {
			m_actToggleHighscore->setChecked(on);
			viewMenu->hide();
		};

		m_menuHighscoreBtn = toggle;
		wa->setDefaultWidget(toggle);
		viewMenu->addAction(wa);
	}

	// Download queue toggle — same McQueueToggle widget, reused as-is.
	{
		const QColor h   = palette().color(QPalette::Highlight);
		const QColor hov = h.lighter(175);

		auto* wa     = new QWidgetAction(viewMenu);
		auto* toggle = new McQueueToggle(
		    svgIcon(":/icons/add_to_queue.svg"),
		    tr("Download Queue"),
		    hov,
		    QColor(h.red(), h.green(), h.blue(), 140),
		    QColor(h.red(), h.green(), h.blue(), 180),
		    viewMenu);
		toggle->setChecked(m_actToggleDownloadQueue->isChecked());

		toggle->onToggled = [this, viewMenu](bool on) {
			m_actToggleDownloadQueue->setChecked(on);
			viewMenu->hide();
		};

		m_menuDownloadQueueBtn = toggle;
		wa->setDefaultWidget(toggle);
		viewMenu->addAction(wa);
	}

	// Tools menu
	QMenu* toolsMenu = m_menuBar->addMenu(tr("&Tools"));
	toolsMenu->addAction(m_actAnalyze);
	toolsMenu->addAction(m_actQuickAnalyze);
	toolsMenu->addSeparator();
	toolsMenu->addAction(m_actSimulate);
	toolsMenu->addSeparator();
	toolsMenu->addAction(m_actSettings);
#ifdef QT_DEBUG
	toolsMenu->addSeparator();
	auto* calibAct = new QAction(tr("[Debug] Estimation Calibration Data…"), this);
	connect(calibAct, &QAction::triggered, this, [this] {
		auto* dlg = new Mc::McCalibrationDialog(this);
		dlg->exec();
	});
	toolsMenu->addAction(calibAct);
#endif

	// Help menu
	QMenu* helpMenu = m_menuBar->addMenu(tr("&Help"));
	auto* onboardingAction = new QAction(svgIcon(":/icons/chat.svg"), tr("&Getting Started…"), this);
	connect(onboardingAction, &QAction::triggered, this, [this] {
		McOnboardingDialog dlg(this);
		dlg.exec();
	});
	helpMenu->addAction(onboardingAction);
	helpMenu->addSeparator();
	auto* legendAction = new QAction(svgIcon(":/icons/legend_toggle.svg"), tr("&Legend…"), this);
	connect(legendAction, &QAction::triggered, this, [this] {
		McLegendDialog dlg(this);
		dlg.exec();
	});
	helpMenu->addAction(legendAction);
	helpMenu->addSeparator();
	m_actCheckUpdates = new QAction(svgIcon(":/icons/system_update.svg"), tr("Check for &Updates…"), this);
	connect(m_actCheckUpdates, &QAction::triggered, this, &McMainWindow::onCheckForUpdates);
	helpMenu->addAction(m_actCheckUpdates);
	helpMenu->addSeparator();
	auto* donateMenuAction = new QAction(svgIcon(":/icons/dollar.svg"), tr("&Donate…"), this);
	connect(donateMenuAction, &QAction::triggered, this, &McMainWindow::onDonate);
	helpMenu->addAction(donateMenuAction);
	helpMenu->addSeparator();
	auto* aboutAction = new QAction(tr("&About MediaCurator…"), this);
	aboutAction->setIcon(QApplication::windowIcon());
	connect(aboutAction, &QAction::triggered, this, &McMainWindow::onAbout);
	helpMenu->addAction(aboutAction);

	// Flat hover on all menus — matches the combobox dropdown hover colour.
	const QColor hov = palette().color(QPalette::Highlight).lighter(175);
	const QString baseMenuStyle = QStringLiteral(
	    "QMenu::item:selected { background: %1; }").arg(hov.name());
	fileMenu->setStyleSheet(baseMenuStyle);
	viewMenu->setStyleSheet(baseMenuStyle);
	toolsMenu->setStyleSheet(baseMenuStyle);
	helpMenu->setStyleSheet(baseMenuStyle);

	// Donate button — far right corner of the menu bar
	auto* donateBtn = new QPushButton(svgIcon(":/icons/dollar.svg"), tr("Donate"), this);
	donateBtn->setFlat(true);
	donateBtn->setToolTip(tr("Support MediaCurator"));
	connect(donateBtn, &QPushButton::clicked, this, &McMainWindow::onDonate);
	m_menuBar->setCornerWidget(donateBtn, Qt::TopRightCorner);
}

void McMainWindow::setupStatusBar()
{
	m_statusLabel = new QLabel(tr("Ready"), this);
	statusBar()->addWidget(m_statusLabel, 1);

	m_progressBar = new QProgressBar(this);
	m_progressBar->setMaximumWidth(200);
	m_progressBar->setVisible(false);
	statusBar()->addPermanentWidget(m_progressBar);

	m_btnCancelScan = new QPushButton(tr("Cancel Scan"), this);
	m_btnCancelScan->setVisible(false);
	connect(m_btnCancelScan, &QPushButton::clicked, this, [this] {
		for (auto& g : m_scanGroups)
			g.pendingRoots.clear();
		for (auto it = m_scanGroups.begin(); it != m_scanGroups.end(); ++it) {
			if (it->worker)
				it->worker->cancel();
		}
		m_btnCancelScan->setEnabled(false);
		m_btnCancelScan->setText(tr("Cancelling…"));
		m_btnCancelScan->setToolTip(
			tr("Cancellation is only checked between files, so this waits for the file"
			   " currently being probed to finish. If it stays stuck for a long time, check"
			   " the status bar for which file that is — an unresponsive network drive is"
			   " the usual cause."));
	});
	statusBar()->addPermanentWidget(m_btnCancelScan);

	m_btnCancelAnalyze = new QPushButton(tr("Cancel Analyze"), this);
	m_btnCancelAnalyze->setVisible(false);
	connect(m_btnCancelAnalyze, &QPushButton::clicked, this, [this] {
		if (m_analyzeWorker) m_analyzeWorker->cancel();
		m_btnCancelAnalyze->setEnabled(false);
		m_btnCancelAnalyze->setText(tr("Cancelling…"));
		m_btnCancelAnalyze->setToolTip(
			tr("Cancellation is only checked between files, so this waits for the file"
			   " currently being analyzed to finish. If it stays stuck for a long time,"
			   " check the status bar for which file that is — an unresponsive network"
			   " drive is the usual cause."));
	});
	statusBar()->addPermanentWidget(m_btnCancelAnalyze);

	m_btnCancelSubtitles = new QPushButton(tr("Cancel Subtitle Downloads"), this);
	m_btnCancelSubtitles->setVisible(false);
	connect(m_btnCancelSubtitles, &QPushButton::clicked, this, [this] {
		SubtitleManager::instance().cancelAll();
		m_btnCancelSubtitles->setEnabled(false);
		m_btnCancelSubtitles->setText(tr("Cancelling…"));
		m_btnCancelSubtitles->setToolTip(
			tr("Waiting for the in-flight OpenSubtitles request to finish or time out."
			   " If it stays stuck for a long time, OpenSubtitles or the network is likely"
			   " unresponsive."));
	});
	statusBar()->addPermanentWidget(m_btnCancelSubtitles);

	m_btnCancelSceneNfo = new QPushButton(tr("Cancel Scene NFO Downloads"), this);
	m_btnCancelSceneNfo->setVisible(false);
	connect(m_btnCancelSceneNfo, &QPushButton::clicked, this, [this] {
		SceneNfoManager::instance().cancelAll();
		m_btnCancelSceneNfo->setEnabled(false);
		m_btnCancelSceneNfo->setText(tr("Cancelling…"));
		m_btnCancelSceneNfo->setToolTip(
			tr("Waiting for the in-flight srrDB request to finish or time out. If it stays"
			   " stuck for a long time, srrDB or the network is likely unresponsive."));
	});
	statusBar()->addPermanentWidget(m_btnCancelSceneNfo);

	m_posterProgressBar = new QProgressBar(this);
	m_posterProgressBar->setMaximumWidth(200);
	m_posterProgressBar->setVisible(false);
	statusBar()->addPermanentWidget(m_posterProgressBar);

	m_btnCancelPosterRefresh = new QPushButton(tr("Cancel Poster Refresh"), this);
	m_btnCancelPosterRefresh->setVisible(false);
	connect(m_btnCancelPosterRefresh, &QPushButton::clicked, this, [this] {
		PosterManager::instance().cancelBatch();
		m_btnCancelPosterRefresh->setEnabled(false);
		m_btnCancelPosterRefresh->setText(tr("Cancelling…"));
		m_btnCancelPosterRefresh->setToolTip(
			tr("Waiting for the in-flight TMDB request to finish. If it stays stuck for a"
			   " long time, TMDB or the network is likely unresponsive."));
	});
	statusBar()->addPermanentWidget(m_btnCancelPosterRefresh);

	m_copyProgressBar = new QProgressBar(this);
	m_copyProgressBar->setMaximumWidth(200);
	m_copyProgressBar->setVisible(false);
	statusBar()->addPermanentWidget(m_copyProgressBar);

	m_btnCancelCopy = new QPushButton(tr("Cancel Copy"), this);
	m_btnCancelCopy->setToolTip(tr("Stops the current file, removes its partial copy, and clears the copy queue."));
	m_btnCancelCopy->setVisible(false);
	connect(m_btnCancelCopy, &QPushButton::clicked, this, [this] {
		if (m_copyWorker) m_copyWorker->cancel();
		m_btnCancelCopy->setEnabled(false);
		m_btnCancelCopy->setText(tr("Cancelling…"));
	});
	statusBar()->addPermanentWidget(m_btnCancelCopy);

	m_savedLabel = new QLabel(this);
	m_savedLabel->setVisible(false);
	statusBar()->addPermanentWidget(m_savedLabel);

	m_moneyLabel = new QLabel(this);
	m_moneyLabel->setVisible(false);
	statusBar()->addPermanentWidget(m_moneyLabel);

	// Last permanent widget added = rightmost in the status bar.
	m_driveActivityIndicator = new McDriveActivityIndicator(this);
	statusBar()->addPermanentWidget(m_driveActivityIndicator);
}

void McMainWindow::keyPressEvent(QKeyEvent* event)
{
	// On Windows, Ctrl+F4 maps to QKeySequence::Close. Route it through close()
	// so the active-job guard in closeEvent fires the same as Alt+F4/close button.
	if (event->matches(QKeySequence::Close)) {
		logRestartDebug(QStringLiteral("keyPressEvent: Ctrl+F4/Close shortcut, calling close()"));
		close();
		return;
	}
	QMainWindow::keyPressEvent(event);
}

void McMainWindow::closeEvent(QCloseEvent* event)
{
	// spontaneous()==true means Windows itself generated this (WM_CLOSE from
	// the X button, Alt+F4, taskbar, WM_QUERYENDSESSION, or another process
	// posting WM_CLOSE to our HWND). false means our own code called close()
	// (Ctrl+F4's keyPressEvent, or onUpdateInstallerReady after a download) —
	// logged here because an unattended close 6-8s after a fresh launch was
	// observed (2026-07-28) with neither of those two call sites' own debug
	// lines present, and no OS event-log trace either; see
	// project_update_installer_race memory for the investigation.
	logRestartDebug(QStringLiteral("closeEvent entered (closeHandled=%1, activeJob=%2, spontaneous=%3)")
	                    .arg(m_closeHandled ? "yes" : "no")
	                    .arg(m_jobQueue->hasActiveJob() ? "yes" : "no")
	                    .arg(event->spontaneous() ? "yes" : "no"));

	if (m_closeHandled) {
		// Windows can re-deliver WM_QUERYENDSESSION/WM_CLOSE while this window is
		// still unwinding after we already accepted the close once (a session-end
		// broadcast can arrive here too once the "Shut Down After" path issues its
		// own shutdown command). Re-running the teardown below on an already-torn-
		// down window is a use-after-free, so just accept and get out.
		event->accept();
		return;
	}

	if (m_jobQueue->hasActiveJob()) {
		QMessageBox msg(this);
		msg.setWindowTitle(tr("Job Running"));
		msg.setText(tr("A job is currently processing.\n\n"
		               "Quiting immediately will interrupt it and may leave a temporary file on disk."));
		auto* pauseBtn = msg.addButton(tr("Quit After"), QMessageBox::AcceptRole);
		auto* shutdownBtn = msg.addButton(tr("Shut Down After"), QMessageBox::ActionRole);
		auto* closeBtn = msg.addButton(tr("Quit Now"), QMessageBox::DestructiveRole);
		/*auto* cancelBtn =*/ msg.addButton(tr("Cancel"), QMessageBox::RejectRole);
		msg.setDefaultButton(pauseBtn);
		msg.exec();

		if (msg.clickedButton() == pauseBtn || msg.clickedButton() == shutdownBtn) {
			// Pause the queue so no new job starts, then close automatically
			// once the current job finishes cleanly.
			m_shutdownOnClose = (msg.clickedButton() == shutdownBtn);
			m_jobQueue->pause();
			// jobFinished fires mid-stack inside JobQueue, before it runs the
			// finished job's own post-processing (rescan, sidecar cleanup,
			// dispatchJobs). Calling close() synchronously from here would tear
			// down MainWindow's threads/managers — and fire the shutdown command
			// — while JobQueue is still using them further down its call stack.
			// Defer to the next event-loop tick instead. Guard against stacking
			// more than one of these if the dialog is triggered again before the
			// job finishes.
			if (!m_closeOnJobFinishPending) {
				m_closeOnJobFinishPending = true;
				connect(m_jobQueue, &JobQueue::jobFinished, this, [this]() {
					m_closeOnJobFinishPending = false;
					// QTimer::singleShot(0, ...) rides a coarse Windows SetTimer,
					// which Windows can throttle for a long time once the window
					// has been hidden to the tray (no taskbar presence — looks
					// fully backgrounded). QueuedConnection instead posts a plain
					// Qt event, which isn't subject to that throttling, so the
					// deferred close still fires promptly while minimized.
					QMetaObject::invokeMethod(this, &McMainWindow::close, Qt::QueuedConnection);
				}, Qt::SingleShotConnection);
			}
			logRestartDebug(QStringLiteral("closeEvent: job dialog -> deferring close until job finishes (shutdownOnClose=%1)")
			                    .arg(m_shutdownOnClose ? "yes" : "no"));
			event->ignore();
			return;
		}
		if (msg.clickedButton() != closeBtn) {
			logRestartDebug(QStringLiteral("closeEvent: job dialog -> cancelled, staying open"));
			event->ignore();
			return;
		}
		m_jobQueue->cancel();
	}

	if (m_copyThread && m_copyThread->isRunning()) {
		// Same "finish the current one" guarantee as the JobQueue "Quit After" path
		// above: the file being copied completes, the rest of the queue is dropped,
		// and the close is deferred until the thread exits. Cancel Copy still works
		// meanwhile, for quitting right away.
		m_closeOnCopyFinishPending = true;
		if (m_copyWorker) m_copyWorker->stopAfterCurrent();
		connect(m_copyThread, &QThread::finished, this, &McMainWindow::close,
		        static_cast<Qt::ConnectionType>(Qt::SingleShotConnection | Qt::UniqueConnection));
		logRestartDebug(QStringLiteral("closeEvent: copy in progress -> deferring close until current file finishes"));
		event->ignore();
		return;
	}

	// Flush a pending highscore submission now rather than let it die with the
	// debounce timer: quitting within its 5s window (e.g. right after a batch
	// finishes) used to drop that batch's savings from the leaderboard forever,
	// even though the local reclaimed-bytes counter (and statusbar) already
	// counted it. Firing the GET here, before the slower teardown steps below,
	// gives it the rest of closeEvent's wall-clock time to actually complete.
	if (m_highscoreDebounce && m_highscoreDebounce->isActive()) {
		m_highscoreDebounce->stop();
		submitHighscoreIfDue();
	}
	// submitScore() only queues the GET on QNetworkAccessManager; nothing hits
	// the wire until the event loop runs. When the close follows a job within
	// the same tick ("close/shut down after current job"), teardown + exit beat
	// it, the score never reaches dreamlo, and the next launch's recovery
	// submit stamps that day as "Last active" instead. Briefly spin a local
	// loop until the reply (or timeout) so the submit actually lands now.
	static bool s_waitingForHighscore = false;
	if (!s_waitingForHighscore && HighscoreClient::instance().isSubmitInFlight()) {
		s_waitingForHighscore = true;
		QEventLoop loop;
		QTimer timeout;
		timeout.setSingleShot(true);
		connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
		connect(&HighscoreClient::instance(), &HighscoreClient::scoreSubmitted, &loop, &QEventLoop::quit);
		timeout.start(4000);
		loop.exec(QEventLoop::ExcludeUserInputEvents);
		if (!timeout.isActive())
			qWarning() << "Highscore: close-time submit did not complete within 4s";
		logRestartDebug(QStringLiteral("closeEvent: highscore submit flush %1")
		                    .arg(timeout.isActive() ? "completed" : "timed out"));
		s_waitingForHighscore = false;
	}

	// Release the single-instance lock now, before the slow teardown below —
	// see setSingleInstanceLockReleaser() for why this can't wait until the
	// process actually exits.
	if (m_releaseSingleInstanceLock) m_releaseSingleInstanceLock();
	logRestartDebug(QStringLiteral("closeEvent: single-instance lock released, starting teardown"));

	// Stop the library loader if it is still paging through the database.
	// cancel() sets an atomic flag; the worker checks it between every file emit.
	// DB pages are fast (< 50 ms each), so 3 s is more than enough.
	if (m_loadThread && m_loadThread->isRunning()) {
		if (m_loader) m_loader->cancel();
		m_loadThread->quit();
		// Only delete the loader once its thread has really stopped. It may
		// already have deleted itself on that thread (QPointer is null then).
		if (stopThreadForClose(m_loadThread, 3000, "library loader"))
			delete m_loader.data();
		m_loader     = nullptr;
		m_loadThread = nullptr;
	}

	// Same idea for the edition backfill pass — interrupting it is always safe,
	// since progress is committed to the DB in batches as it goes (see
	// EditionBackfillWorker) and it just resumes from edition_checked=0 next launch.
	if (m_editionBackfillThread && m_editionBackfillThread->isRunning()) {
		if (m_editionBackfillWorker) m_editionBackfillWorker->cancel();
		m_editionBackfillThread->quit();
		if (stopThreadForClose(m_editionBackfillThread, 3000, "edition backfill"))
			delete m_editionBackfillWorker.data();
		m_editionBackfillWorker = nullptr;
		m_editionBackfillThread = nullptr;
	}

	// Same idea for the Dolby Vision profile backfill pass — interrupting it is
	// always safe, since progress is committed to the DB per file as it goes (see
	// DvProfileBackfillWorker) and it just resumes from dv_checked=0 next launch.
	if (m_dvBackfillThread && m_dvBackfillThread->isRunning()) {
		if (m_dvBackfillWorker) m_dvBackfillWorker->cancel();
		m_dvBackfillThread->quit();
		if (stopThreadForClose(m_dvBackfillThread, 3000, "Dolby Vision backfill"))
			delete m_dvBackfillWorker.data();
		m_dvBackfillWorker = nullptr;
		m_dvBackfillThread = nullptr;
	}

	stopAllScanWorkers(/*waitForThreads=*/true);
	logRestartDebug(QStringLiteral("closeEvent: scan workers stopped, stopping PosterManager"));

	{
		QElapsedTimer t; t.start();
		PosterManager::instance().stop();
		logRestartDebug(QStringLiteral("closeEvent: PosterManager stopped after %1 ms").arg(t.elapsed()));
	}
	{
		QElapsedTimer t; t.start();
		SubtitleManager::instance().stop();
		logRestartDebug(QStringLiteral("closeEvent: SubtitleManager stopped after %1 ms").arg(t.elapsed()));
	}
	{
		QElapsedTimer t; t.start();
		SceneNfoManager::instance().stop();
		logRestartDebug(QStringLiteral("closeEvent: SceneNfoManager stopped after %1 ms").arg(t.elapsed()));
	}

	// Any other worker thread parented to this window (analyze, simulate, deep
	// DV scan) that is still running would be deleted while running by
	// ~McMainWindow's child cleanup — the same qFatal as above.
	const QList<QThread*> childThreads = findChildren<QThread*>();
	for (QThread* t : childThreads) {
		if (t->isRunning())
			stopThreadForClose(t, 0, "background");
	}

	if (m_jobPanel->isVisible()) {
		const QList<int> sz = m_splitter->sizes();
		if (sz.size() > 1 && sz[1] > 0)
			m_savedJobPanelHeight = sz[1];
	}

	QSettings s(Mc::AppSettings::geometryFilePath(), QSettings::IniFormat);
	s.setValue("mainWindow/geometry", saveGeometry());
	s.setValue("mainWindow/state",    saveState());
	s.setValue("mainWindow/splitter", m_splitter->saveState());

	AppSettings::instance().setValue("mainWindow/jobPanelHeight", m_savedJobPanelHeight);
	AppSettings::instance().setValue("mainWindow/queueHidden",    m_jobPanelPinned);
	AppSettings::instance().setValue("mainWindow/highscoreHidden", m_highscoreBandPinned);
	AppSettings::instance().setValue("mainWindow/downloadQueueHidden", m_downloadQueueBandPinned);
	AppSettings::instance().setValue("library/sortOrder",         m_filterPanel->sortCombo()->currentData().toInt());
	DriveActivityMonitor::persist();

	// The actual OS shutdown command is issued from main(), after app.exec()
	// returns and this window has been fully destroyed — not here. Firing
	// "shutdown /t 0" from inside closeEvent starts the OS session-end sequence
	// while we're still unwinding (threads/managers still stopping above), which
	// can race our own teardown and deliver a second WM_QUERYENDSESSION into a
	// half-destroyed window. shutdownRequested() reports m_shutdownOnClose so
	// main() knows to run it once we're actually gone.
	m_closeHandled = true;
	logRestartDebug(QStringLiteral("closeEvent: teardown complete, accepting close"));
	event->accept();

	// Don't rely on Qt's automatic quitOnLastWindowClosed detection: it only
	// fires when the window was still visible at the moment its close event
	// began processing (QWindowPrivate::handleCloseEvent snapshots isVisible()
	// before dispatching to closeEvent()). minimizeToTray() hides this window
	// directly, bypassing closeEvent — so a close() delivered later while the
	// window is already hidden (e.g. the deferred close after "Quit After"
	// finishes its job, or Exit from the tray menu) is seen as "was never
	// visible" and never triggers the auto-quit. Quit explicitly instead.
	QCoreApplication::quit();
}

void McMainWindow::showEvent(QShowEvent* event)
{
	QMainWindow::showEvent(event);
	if (!m_firstShowDone)
		m_firstShowDone = true;
	else
		updateJobPanelVisibility();
}

void McMainWindow::changeEvent(QEvent* event)
{
#ifdef Q_OS_WIN
	if (event->type() == QEvent::WindowStateChange && m_titleBar)
		m_titleBar->setMaximized(isMaximized());
#endif
	QMainWindow::changeEvent(event);
}

// ── Slots ─────────────────────────────────────────────────────────────────────

void McMainWindow::onScanFolder()
{
	QStringList roots = AppSettings::instance().value("scan/roots").toStringList();
	const QString hint = roots.isEmpty() ? QString() : roots.last();

	const QString raw = QFileDialog::getExistingDirectory(
		this, tr("Add Media Folder"), hint,
		QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks
	);
	if (raw.isEmpty()) return;
	const QString folder = StorageGroupSettings::normalizedRoot(raw);

	if (!roots.contains(folder))
		roots << folder;
	AppSettings::instance().setValue("scan/roots", roots);

	if (!isScanning()) {
		m_newFilesFound.clear();
		m_removedFilesFound.clear();
		m_scannedSoFar = 0;
	}
	enqueueScanRoot(folder, /*quickScan=*/false);
}

void McMainWindow::onScanLibrary()
{
	if (isScanning()) {
		QMessageBox::information(this, tr("Scan in progress"),
			tr("A scan is already running. Please wait for it to finish."));
		return;
	}

	QStringList roots = AppSettings::instance().value("scan/roots").toStringList();

	if (roots.isEmpty()) {
		onScanFolder();
		return;
	}

	startScanRoots(roots, /*quickScan=*/false);
}

void McMainWindow::onQuickScan()
{
	if (isScanning()) {
		QMessageBox::information(this, tr("Scan in progress"),
			tr("A scan is already running. Please wait for it to finish."));
		return;
	}

	QStringList roots = AppSettings::instance().value("scan/roots").toStringList();

	if (roots.isEmpty()) {
		onScanFolder();
		return;
	}

	startScanRoots(roots, /*quickScan=*/true);
}

void McMainWindow::onRemoveFolder()
{
	McManageFoldersDialog dlg(this);

	// Route Add Folder through the existing scan infrastructure — the dialog
	// is just a view and emits a signal rather than owning its own worker.
	connect(&dlg, &McManageFoldersDialog::folderAdded, this, [this](const QString& path) {
		if (!isScanning()) {
			m_newFilesFound.clear();
			m_removedFilesFound.clear();
			m_scannedSoFar = 0;
		}
		enqueueScanRoot(path, /*quickScan=*/false);
	});

	dlg.exec();

	const bool multiGroup = StorageGroupSettings::multipleGroupsInUse();
	if (auto* d = qobject_cast<McFileCardDelegate*>(m_listView->itemDelegate()))
		d->setMultiGroupBadgeEnabled(multiGroup);
	m_jobPanel->setMultiGroupBadgeEnabled(multiGroup);
	// Folder→group reassignment may have changed which groups currently have
	// folders — refresh each panel's storage-group chip row to match live,
	// no restart required.
	m_filterPanel->refreshStorageGroups();
	m_jobPanel->refreshStorageGroups();

	if (dlg.anyRemoved() || dlg.anyAdded())
		onRefreshView();
}

bool McMainWindow::isScanning() const
{
	for (auto it = m_scanGroups.cbegin(); it != m_scanGroups.cend(); ++it) {
		if (it->thread && it->thread->isRunning())
			return true;
	}
	return false;
}

void McMainWindow::startScanRoots(const QStringList& roots, bool quickScan, bool silent)
{
	m_scanGroups.clear();
	m_newFilesFound.clear();
	m_removedFilesFound.clear();
	m_scannedSoFar = 0;
	m_updatedSoFar = 0;
	m_removedSoFar = 0;
	m_currentScanSilent = silent;

	const QHash<int, QStringList> byGroup = StorageGroupSettings::partitionRootsByGroup(roots);
	for (auto it = byGroup.cbegin(); it != byGroup.cend(); ++it) {
		if (it.value().isEmpty())
			continue;
		ScanGroupState state;
		state.quickScan = quickScan;
		state.pendingRoots = it.value();
		const QString first = state.pendingRoots.takeFirst();
		m_scanGroups.insert(it.key(), state);
		createScanWorkerForGroup(it.key(), first, quickScan);
	}
}

void McMainWindow::enqueueScanRoot(const QString& root, bool quickScan)
{
	const QString norm  = StorageGroupSettings::normalizedRoot(root);
	const int     group = StorageGroupSettings::groupForRoot(norm);

	auto it = m_scanGroups.find(group);
	if (it == m_scanGroups.end()) {
		ScanGroupState state;
		state.quickScan = quickScan;
		m_scanGroups.insert(group, state);
		createScanWorkerForGroup(group, norm, quickScan);
		return;
	}

	if (it->thread && it->thread->isRunning()) {
		it->pendingRoots << norm;
		updateScanStatusLabel();
		return;
	}

	createScanWorkerForGroup(group, norm, quickScan);
}

void McMainWindow::createScanWorkerForGroup(int groupId, const QString& folderPath, bool quickScan)
{
	const QString ffprobePath = ExternalTools::instance().ffprobePath();

	ScanGroupState& state = m_scanGroups[groupId];
	state.quickScan = quickScan;

	auto* thread = new QThread(this);
	auto* worker = new ScanWorker(ffprobePath);
	worker->setRootPath(folderPath);
	worker->setQuickScan(quickScan);
	worker->setDetectSubtitleLanguage(m_profile->detectSidecarSubtitleLanguage());
	worker->setEditionTokens(m_profile->editionTokens());
	worker->moveToThread(thread);

	state.thread = thread;
	state.worker = worker;
	state.progressCurrent = 0;
	state.currentFile.clear();

	connect(thread, &QThread::started, worker, &ScanWorker::run);
	connect(worker, &ScanWorker::finished, thread, &QThread::quit);
	connect(worker, &ScanWorker::finished, worker, &QObject::deleteLater);
	connect(thread, &QThread::finished, thread, &QObject::deleteLater);

	connect(worker, &ScanWorker::progress, this,
	        [this, groupId](int current, int total, const QString& file) {
		onScanProgressForGroup(groupId, current, total, file);
	});
	connect(worker, &ScanWorker::finished, this,
	        [this, groupId](int scanned, int added, int updated, int failed, int skipped, int removed,
	                        ScanChangeList newFiles, ScanChangeList removedFiles) {
		onScanFinishedForGroup(groupId, scanned, added, updated, failed, skipped, removed,
		                       std::move(newFiles), std::move(removedFiles));
	});
	connect(worker, &ScanWorker::fileProcessed,  m_listModel, &McFileListModel::applyFileUpdate);
	connect(worker, &ScanWorker::imdbIdFound,    m_listModel, &McFileListModel::onImdbIdSaved);
	connect(worker, &ScanWorker::fileRemoved,    m_listModel, &McFileListModel::removeEntry);
	connect(worker, &ScanWorker::posterEnqueueRequested, this,
	        [](qint64 id) { PosterManager::instance().enqueue(id); }, Qt::QueuedConnection);
	connect(worker, &ScanWorker::subtitleEnqueueRequested, this,
	        [](qint64 id) { SubtitleManager::instance().enqueue(id); }, Qt::QueuedConnection);
	connect(worker, &ScanWorker::sceneNfoEnqueueRequested, this,
	        [](qint64 id) { SceneNfoManager::instance().enqueue(id); }, Qt::QueuedConnection);
	connect(worker, &ScanWorker::posterEnqueueBatchRequested, this,
	        [](const Mc::FileIdList& ids) { PosterManager::instance().enqueueBatch(ids); },
	        Qt::QueuedConnection);
	connect(worker, &ScanWorker::subtitleEnqueueBatchRequested, this,
	        [](const Mc::FileIdList& ids) { SubtitleManager::instance().enqueueBatch(ids); },
	        Qt::QueuedConnection);
	connect(worker, &ScanWorker::sceneNfoEnqueueBatchRequested, this,
	        [](const Mc::FileIdList& ids) { SceneNfoManager::instance().enqueueBatch(ids); },
	        Qt::QueuedConnection);

	setScanningState(true, quickScan);
	thread->start();
	updateScanStatusLabel();
}

void McMainWindow::onScanProgressForGroup(int groupId, int current, int total,
                                          const QString& currentFile)
{
	auto it = m_scanGroups.find(groupId);
	if (it == m_scanGroups.end())
		return;

	it->progressCurrent = current;
	it->currentFile     = currentFile;

	const int sessionCurrent = m_scannedSoFar + current;
	m_progressBar->setMaximum(total);
	m_progressBar->setValue(current);

	if (m_scanGroups.size() == 1) {
		if (total > 0)
			m_statusLabel->setText(tr("Scanning %1/%2: %3")
			                           .arg(sessionCurrent).arg(total).arg(currentFile));
		else
			m_statusLabel->setText(tr("Scanning (%1 found): %2")
			                           .arg(sessionCurrent).arg(currentFile));
	} else {
		updateScanStatusLabel();
	}
}

void McMainWindow::updateScanStatusLabel()
{
	int activeGroups = 0;
	QStringList parts;
	for (auto it = m_scanGroups.cbegin(); it != m_scanGroups.cend(); ++it) {
		if (!it->thread || !it->thread->isRunning())
			continue;
		++activeGroups;
		const QString file = it->currentFile.isEmpty() ? tr("starting…") : it->currentFile;
		parts << tr("Storage %1: %2").arg(it.key()).arg(file);
	}

	if (activeGroups == 0) {
		m_statusLabel->setText(tr("Scanning…"));
		return;
	}
	if (activeGroups == 1 && !parts.isEmpty())
		m_statusLabel->setText(tr("Scanning — %1").arg(parts.first()));
	else
		m_statusLabel->setText(tr("Scanning %1 storage groups — %2")
		                           .arg(activeGroups).arg(parts.join(QStringLiteral("; "))));
}

void McMainWindow::onScanFinishedForGroup(int groupId, int scanned, int /*added*/, int updated,
                                          int /*failed*/, int /*skipped*/, int removed,
                                          ScanChangeList newFiles, ScanChangeList removedFiles)
{
	auto it = m_scanGroups.find(groupId);
	if (it == m_scanGroups.end())
		return;

	it->thread = nullptr;
	it->worker = nullptr;
	m_newFilesFound << newFiles;
	m_removedFilesFound << removedFiles;
	m_scannedSoFar += scanned;
	m_updatedSoFar += updated;
	m_removedSoFar += removed;

	if (!it->pendingRoots.isEmpty()) {
		const QString next = it->pendingRoots.takeFirst();
		updateScanStatusLabel();
		createScanWorkerForGroup(groupId, next, it->quickScan);
		return;
	}

	m_scanGroups.erase(it);

	if (!m_scanGroups.isEmpty()) {
		updateScanStatusLabel();
		return;
	}

	setScanningState(false);

	if (!m_currentScanSilent) {
		if (m_newFilesFound.isEmpty() && m_updatedSoFar == 0 && m_removedSoFar == 0) {
			QMessageBox::information(this, tr("Scan Complete"), tr("No changes found."));
		} else {
			auto* dlg = new McScanCompleteDialog(m_newFilesFound, m_removedFilesFound, m_updatedSoFar,
			                                     this);
			dlg->exec();
		}
	}

	// A scan only invalidates existing jobs when a known file changed or a file
	// was removed (see ScanWorker::deletePendingJobsForFile) — newly discovered
	// files have no jobs yet. Skipping this for a pure "found new files" scan
	// (the common Quick Scan case) avoids a full, unpaged reload and re-render
	// of every job card just to reflect a change that never happened.
	if (m_updatedSoFar > 0 || m_removedSoFar > 0)
		m_jobPanel->refresh();
	updateSavedLabel();

	const int libTotal = m_listModel->totalCount();
	const int shown    = m_listModel->fileCount();
	const int jobCount = DatabaseManager::instance().totalJobCount();
	AppSettings::instance().setValue("library/lastFileCount", libTotal);

	QString text = shown < libTotal
	    ? tr("%1 of %2 files in library").arg(shown).arg(libTotal)
	    : tr("%1 files in library").arg(libTotal);
	if (jobCount > 0)
		text += tr(", %1 in queue").arg(jobCount);
	m_statusLabel->setText(text);

	m_currentScanSilent = false;
	if (m_pendingAutoAnalyze) {
		m_pendingAutoAnalyze = false;
		onQuickAnalyze();
	}
}

void McMainWindow::stopAllScanWorkers(bool waitForThreads)
{
	for (auto it = m_scanGroups.begin(); it != m_scanGroups.end(); ++it) {
		it->pendingRoots.clear();
		if (it->worker)
			it->worker->cancel();
	}

	if (!waitForThreads)
		return;

	// One shared 8 s budget for all groups, not 8 s each.
	QDeadlineTimer deadline(8000);
	for (auto it = m_scanGroups.begin(); it != m_scanGroups.end(); ++it) {
		if (!it->thread || !it->thread->isRunning())
			continue;
		stopThreadForClose(it->thread, static_cast<int>(deadline.remainingTime()), "scan");
	}
	m_scanGroups.clear();
}

bool McMainWindow::stopThreadForClose(QThread* thread, int timeoutMs, const char* name)
{
	if (thread->wait(qMax(0, timeoutMs))) {
		delete thread;
		return true;
	}
	// Still running — typically blocked inside a file call or an ffprobe run
	// against a NAS that is spinning up. Do NOT terminate() or delete it:
	// Windows can't kill a thread that is inside such a call until the call
	// returns, so terminate()+wait() just times out too, and deleting a running
	// QThread is a qFatal ("Destroyed while thread is still running"). That
	// abort killed the process in the middle of closeEvent(), before main()
	// could launch a downloaded update installer. Detach the thread from this
	// window instead (so ~McMainWindow doesn't delete it as a child either)
	// and let main() end the process — see threadsAbandonedAtClose().
	logRestartDebug(QStringLiteral("closeEvent: %1 thread still running after %2 ms, abandoning it")
	                    .arg(QLatin1String(name)).arg(timeoutMs));
	thread->disconnect(this);
	thread->setParent(nullptr);
	m_threadsAbandoned = true;
	return false;
}

void McMainWindow::onRefreshView()
{
	m_listModel->reload();
	m_jobPanel->refresh();          // emits jobsChanged → updateJobPanelVisibility
	updateSavedLabel();
	updateActionStates();
	if (m_progressBar->isVisible()) return;
	const int shown    = m_listModel->fileCount();
	const int total    = m_listModel->totalCount();
	const int jobCount = DatabaseManager::instance().allJobsForPanel().size();

	QString text = shown < total
	    ? tr("%1 of %2 files").arg(shown).arg(total)
	    : tr("%1 files in library").arg(total);
	if (jobCount > 0)
		text += tr(", %1 in queue").arg(jobCount);
	m_statusLabel->setText(text);
}

void McMainWindow::startLibraryLoader()
{
	static constexpr int kFirstPageSize = 50;  // larger initial sync page for snappier perceived library load

	auto& db = DatabaseManager::instance();

	// Jobs left in 'running' state from a previous crash/force-close: mark failed
	// so the model shows them correctly and the user can retry them.
	db.recoverRunningJobs();

	// Poster/fanart paths must be in the model before the first cards paint —
	// otherwise every card flashes a grey placeholder until LibraryLoader's
	// metaReady arrives on a background thread.
	QHash<qint64, QString> posters, imdbs, fanarts;
	QHash<qint64, double> ratings;
	QHash<qint64, int> tmdbIds;
	QHash<qint64, QString> premiereDates, digitalDates, physicalDates, trailerKeys;
	db.loadPosterMeta(posters, imdbs, ratings, fanarts, tmdbIds, premiereDates, digitalDates, physicalDates, trailerKeys);
	m_listModel->initMeta(posters, imdbs, db.proposedJobFileIds(), ratings, fanarts, tmdbIds,
	                       premiereDates, digitalDates, physicalDates, trailerKeys);

	// ── First page: library + queue (synchronous, splash still visible) ───────
	// Must use the same sort order the model itself sorts by (persisted setting,
	// already applied above) — otherwise the "first page" is alphabetically-first,
	// not viewport-first, and doesn't match what the model actually shows on top.
	const auto firstFiles = db.allFilesPaged(0, kFirstPageSize, m_listModel->sortOrder());
	{
		if (!firstFiles.isEmpty()) {
			QList<qint64> ids;
			ids.reserve(firstFiles.size());
			for (const auto& f : firstFiles) ids << f.id;
			const auto streams = db.streamsForFiles(ids);
			if (m_listView)
				m_listView->setUpdatesEnabled(false);
			for (const auto& f : firstFiles)
				m_listModel->applyFileUpdate(f, streams.value(f.id));
			if (m_listView)
				m_listView->setUpdatesEnabled(true);
		}
		m_jobPanel->refreshPaged(kFirstPageSize);   // uses batch streams — fast
	}

	if (auto* cardDelegate = qobject_cast<McFileCardDelegate*>(m_listView->itemDelegate()))
		cardDelegate->prefetchVisibleArtwork();

	// Promote visible first-page items to the front of the poster/fanart queue.
	// Job queue first, then library — library ends up at the very front since each prepend wins.
	// Reverse order within each list so item[0] lands at the absolute front.
	{
		auto& pm = PosterManager::instance();
		const auto jobFileIds = m_jobPanel->visibleFileIds();
		for (int i = static_cast<int>(jobFileIds.size()) - 1; i >= 0; --i)
			pm.enqueue(jobFileIds.at(i));
		for (int i = static_cast<int>(firstFiles.size()) - 1; i >= 0; --i)
			pm.enqueue(firstFiles.at(i).id);
	}

	updateActionStates();
	updateSavedLabel();

	// Keep the splash painted while the constructor blocks the main thread.
	QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);

	// ── Loading progress bar ─────────────────────────────────────────────────
	// Query the total once — a fast COUNT(*) before the background thread starts.
	const int dbTotal = db.fileCount();

	// ── Status bar: live file count + live job count ───────────────────────
	// Both are fast COUNT(*) queries — done here after dbTotal so we share the call.
	{
		const int totalJobs = db.totalJobCount();
		QString text = tr("%1 files in library").arg(dbTotal);
		if (totalJobs > 0)
			text += tr(", %1 in queue").arg(totalJobs);
		m_statusLabel->setText(text);
	}
	if (dbTotal > kFirstPageSize) {
		m_progressBar->setRange(0, dbTotal);
		m_progressBar->setValue(kFirstPageSize);
		m_progressBar->setVisible(true);
	}

	// ── Background thread: meta + remaining files + full queue refresh ────────
	// Use the actual number of files loaded synchronously as the start offset —
	// not kFirstPageSize — so LibraryLoader's total count is correct when the
	// DB has fewer files than one full page (e.g. empty DB → offset 0, total 0).
	m_loadThread = new QThread;   // no parent — we control lifetime explicitly
	m_loader     = new LibraryLoader(qMin(kFirstPageSize, dbTotal), m_listModel->sortOrder());
	m_loader->moveToThread(m_loadThread);

	// Normal-completion cleanup: loader emits finished → thread quits → both
	// schedule their own deletion.  Null member pointers once deleted so
	// closeEvent() does not try to double-cancel.
	connect(m_loadThread, &QThread::started,         m_loader,     &LibraryLoader::run);
	connect(m_loader,     &LibraryLoader::finished,  m_loadThread, &QThread::quit);
	connect(m_loader,     &LibraryLoader::finished,  m_loader,     &QObject::deleteLater);
	connect(m_loadThread, &QThread::finished,        m_loadThread, &QObject::deleteLater);
	connect(m_loader,     &QObject::destroyed,       this, [this]{ m_loader     = nullptr; });
	connect(m_loadThread, &QObject::destroyed,       this, [this]{ m_loadThread = nullptr; });

	// Capture local aliases so the lambdas below don't capture members that
	// may be nulled out before the queued signal is delivered.
	LibraryLoader* loader = m_loader;
	connect(loader, &LibraryLoader::metaReady, this,
	        [this](const QHash<qint64, QString>& posters,
	               const QHash<qint64, QString>& imdbIds,
	               const QSet<qint64>& filesWithJobs,
	               const QHash<qint64, double>& ratings,
	               const QHash<qint64, QString>& fanartPaths,
	               const QHash<qint64, int>& tmdbIds,
	               const QHash<qint64, QString>& premiereDates,
	               const QHash<qint64, QString>& digitalDates,
	               const QHash<qint64, QString>& physicalDates,
	               const QHash<qint64, QString>& trailerKeys) {
		m_listModel->initMeta(posters, imdbIds, filesWithJobs, ratings, fanartPaths, tmdbIds,
		                       premiereDates, digitalDates, physicalDates, trailerKeys);
		if (auto* cardDelegate = qobject_cast<McFileCardDelegate*>(m_listView->itemDelegate()))
			cardDelegate->prefetchVisibleArtwork();
	});

	connect(loader, &LibraryLoader::pageReady, this,
	        [this](const QList<Mc::FileRecord>& files, const Mc::FileStreamMap& streams) {
		if (files.isEmpty()) return;
		if (m_listView)
			m_listView->setUpdatesEnabled(false);
		for (const auto& f : files)
			m_listModel->applyFileUpdate(f, streams.value(f.id));
		if (m_listView) {
			m_listView->setUpdatesEnabled(true);
			if (auto* cardDelegate = qobject_cast<McFileCardDelegate*>(m_listView->itemDelegate()))
				cardDelegate->scheduleArtworkPrefetch();
			else
				m_listView->viewport()->update();
		}
	});

	if (dbTotal > kFirstPageSize) {
		connect(loader, &LibraryLoader::pageReady, this,
		        [this](const QList<Mc::FileRecord>&, const Mc::FileStreamMap&) {
			m_progressBar->setValue(m_listModel->totalCount());
		});
	}

	connect(loader, &LibraryLoader::finished, this, [this](int total) {
		// Hide the loading bar before touching status text.
		m_progressBar->setVisible(false);
		m_progressBar->setValue(0);

		m_listModel->recomputeFolderCounts();
		m_jobPanel->refresh();
		updateJobPanelVisibility(/*forceShow=*/true);
		updateActionStates();
		updateSavedLabel();
		const int jobTotal = DatabaseManager::instance().totalJobCount();
		AppSettings::instance().setValue("library/lastFileCount", total);
		// Don't overwrite the status label if a remux job is actively running.
		if (!m_jobQueue->hasActiveJob()) {
			const int shown = m_listModel->fileCount();
			QString text = shown < total
			    ? tr("%1 of %2 files").arg(shown).arg(total)
			    : tr("%1 files in library").arg(total);
			if (jobTotal > 0)
				text += tr(", %1 in queue").arg(jobTotal);
			m_statusLabel->setText(text);
		}
	});

	// Thread start is deferred to startBackgroundLibraryLoad() after the window is shown.
}

void McMainWindow::startEditionBackfill()
{
	if (m_editionBackfillThread) return;   // already running (shouldn't happen, but be safe)

	m_editionBackfillThread = new QThread;   // no parent — lifetime controlled explicitly, same as m_loadThread
	m_editionBackfillWorker = new EditionBackfillWorker;
	m_editionBackfillWorker->setEditionTokens(m_profile->editionTokens());
	m_editionBackfillWorker->moveToThread(m_editionBackfillThread);

	connect(m_editionBackfillThread, &QThread::started, m_editionBackfillWorker, &EditionBackfillWorker::run);
	connect(m_editionBackfillWorker, &EditionBackfillWorker::finished,
	        m_editionBackfillThread, &QThread::quit);
	connect(m_editionBackfillWorker, &EditionBackfillWorker::finished, this, [this] {
		m_filterPanel->refreshEditions();
		m_jobPanel->refreshEditions();
	});
	connect(m_editionBackfillWorker, &EditionBackfillWorker::finished,
	        m_editionBackfillWorker, &QObject::deleteLater);
	connect(m_editionBackfillThread, &QThread::finished,
	        m_editionBackfillThread, &QObject::deleteLater);
	connect(m_editionBackfillWorker, &QObject::destroyed, this, [this] { m_editionBackfillWorker = nullptr; });
	connect(m_editionBackfillThread, &QObject::destroyed, this, [this] { m_editionBackfillThread = nullptr; });

	// Refresh just this one card (throttled automatically if the library happens to
	// be in "Group by Movie" — see McFileListModel::scheduleGroupRebuild()).
	connect(m_editionBackfillWorker, &EditionBackfillWorker::fileEditionFound, this,
	        [this](qint64 fileId, const QString&) { m_listModel->reloadFile(fileId); });

	m_editionBackfillThread->start();
}

void McMainWindow::startDvProfileBackfill()
{
	if (m_dvBackfillThread) return;   // already running (shouldn't happen, but be safe)

	m_dvBackfillThread = new QThread;   // no parent — lifetime controlled explicitly, same as m_loadThread
	m_dvBackfillWorker = new DvProfileBackfillWorker(ExternalTools::instance().ffprobePath());
	m_dvBackfillWorker->setDetectSidecarSubtitleLanguage(m_profile->detectSidecarSubtitleLanguage());
	m_dvBackfillWorker->setLibraryRoots(AppSettings::instance().value("scan/roots").toStringList());
	m_dvBackfillWorker->moveToThread(m_dvBackfillThread);

	connect(m_dvBackfillThread, &QThread::started, m_dvBackfillWorker, &DvProfileBackfillWorker::run);
	connect(m_dvBackfillWorker, &DvProfileBackfillWorker::finished,
	        m_dvBackfillThread, &QThread::quit);
	connect(m_dvBackfillWorker, &DvProfileBackfillWorker::finished,
	        m_dvBackfillWorker, &QObject::deleteLater);
	connect(m_dvBackfillThread, &QThread::finished,
	        m_dvBackfillThread, &QObject::deleteLater);
	connect(m_dvBackfillWorker, &QObject::destroyed, this, [this] { m_dvBackfillWorker = nullptr; });
	connect(m_dvBackfillThread, &QObject::destroyed, this, [this] { m_dvBackfillThread = nullptr; });

	// Refresh just this one card (throttled automatically if the library happens to
	// be in "Group by Movie" — see McFileListModel::scheduleGroupRebuild()).
	connect(m_dvBackfillWorker, &DvProfileBackfillWorker::fileDolbyVisionFound, this,
	        [this](qint64 fileId) { m_listModel->reloadFile(fileId); });
	connect(m_dvBackfillWorker, &DvProfileBackfillWorker::fileRemoved,
	        m_listModel, &McFileListModel::removeEntry);

	// This can run for a long time over a NAS-hosted library with nothing else
	// to show for it — unlike EditionBackfillWorker (pure filename regex, done
	// near-instantly), so it gets actual status-bar visibility. Throttled to
	// every 25 files (plus always the first/last) to avoid spamming the shared
	// status label, which other background activity also writes to.
	connect(m_dvBackfillWorker, &DvProfileBackfillWorker::progress, this,
	        [this](int current, int total) {
		if (current == 1 || current == total || current % 25 == 0)
			m_statusLabel->setText(
				tr("Checking Dolby Vision info: %1/%2 files…").arg(current).arg(total));
	});
	connect(m_dvBackfillWorker, &DvProfileBackfillWorker::finished, this,
	        [this](int processed) {
		if (processed > 0)
			m_statusLabel->setText(
				tr("Dolby Vision backfill complete (%1 file(s) checked)").arg(processed));
	});

	m_dvBackfillThread->start();
}

bool McMainWindow::analyzeSingleFile(qint64 fileId)
{
	auto& db = DatabaseManager::instance();

	const auto fileOpt = db.fileById(fileId);
	if (!fileOpt) return false;

	FileRecord f = *fileOpt;
	if (f.ignored) return false;
	const auto streams = db.streamsForFile(f.id);

	if (f.originalLanguage.isEmpty()) {
		const QString lang = OriginalLanguageDetector::detect(f, streams);
		if (!lang.isEmpty()) {
			db.updateFileOriginalLanguage(f.id, lang);
			f.originalLanguage = lang;
		}
	}

	RuleEngine   engine(m_profile);
	ActionEngine actions(ExternalTools::instance().mkvmergePath());

	FileDecision decision = engine.evaluateFile(f, streams);

	// Apply any manual badge overrides the user toggled in the file card.
	const QSet<int> forcedRemovals = m_listModel->forcedRemovalsFor(f.id);
	for (auto& td : decision.tracks) {
		if (forcedRemovals.contains(td.stream.streamIndex)
		        && td.decision == Decision::Keep) {
			td.decision      = Decision::Remove;
			td.reason        = tr("Manually marked for removal");
			td.userOverride  = true;
			td.desiredIsOriginal.reset(); // being removed — no flag left on it to fix
		}
	}

	// A file with no internal tracks to remove may still need a remux just to
	// absorb an external (sidecar) subtitle into the container — mkvpropedit
	// can't add tracks, so this is the only way that ever happens.
	QList<StreamRecord> unmuxedSidecars;
	if (m_profile->mergeSidecarSubtitles()) {
		for (const StreamRecord& s : streams)
			if (s.isExternal && !s.externalPath.isEmpty()) unmuxedSidecars << s;
	}

	// hasFlagFixes: a kept audio or subtitle track's container Original flag
	// disagrees with file.originalLanguage (see RuleEngine::evaluateFile) — proposed
	// even when there's nothing to remove, so a flag-only correction still reaches
	// the queue.
	const bool hasFlagFixes = decision.hasFlagFixes();
	const bool needsRemux   = decision.removalCount() > 0 || !unmuxedSidecars.isEmpty();
	if (!needsRemux && !hasFlagFixes) return false;

	int audioRemoved = 0, subRemoved = 0;
	for (const auto& td : decision.tracks) {
		if (td.decision != Decision::Remove) continue;
		if (td.stream.codecType == "audio")    ++audioRemoved;
		if (td.stream.codecType == "subtitle") ++subRemoved;
	}

	if (m_profile->skipSubtitleOnlyJobs() && audioRemoved == 0 && !hasFlagFixes) return false;

	QString inheritedFlagChanges;
	if (const auto existingJob = db.activeJobForFile(f.id)) {
		if (existingJob->jobType != QLatin1String("tag_edit")) return false;
		inheritedFlagChanges = existingJob->flagChangesJson;
		db.deleteJob(existingJob->id);
	}

	QStringList parts;
	if (audioRemoved > 0) parts << tr("%1 audio").arg(audioRemoved);
	if (subRemoved   > 0) parts << tr("%1 subtitle").arg(subRemoved);
	QString summary;
	if (needsRemux) {
		summary = parts.isEmpty()
			? (unmuxedSidecars.size() == 1
			       ? tr("Mux in external subtitle")
			       : tr("Mux in %1 external subtitles").arg(unmuxedSidecars.size()))
			: tr("Remove ") + parts.join(", ");
		if (hasFlagFixes) summary += tr(" + fix Original flag");
	} else {
		summary = tr("Fix Original flag");
	}

	// Build human-readable description of removed tracks
	QStringList descLines;
	for (const auto& td : decision.tracks) {
		if (td.decision != Decision::Remove) continue;
		const StreamRecord& s = td.stream;
		QString line = QStringLiteral("  [%1] %2").arg(s.codecType.toUpper(), s.codecName);
		if (!s.language.isEmpty() && s.language != "und")
			line += QStringLiteral(" (%1)").arg(s.language);
		if (!s.title.isEmpty())
			line += QStringLiteral(" \"%1\"").arg(s.title);
		if (!td.reason.isEmpty())
			line += QStringLiteral(" — %1").arg(td.reason);
		descLines << line;
	}
	for (const StreamRecord& s : unmuxedSidecars) {
		QString line = QStringLiteral("  [SUBTITLE] %1").arg(s.codecName);
		if (!s.language.isEmpty() && s.language != QLatin1String("und"))
			line += QStringLiteral(" (%1)").arg(s.language);
		line += tr(" — external, will be muxed in");
		descLines << line;
	}
	const QString descriptionText = descLines.join('\n');

	// Flag corrections this proposal wants, independent of track removal — merged
	// with any flag edits inherited from a pre-existing job below.
	QJsonArray flagFixArr;
	for (const auto& td : decision.tracks) {
		if (!td.desiredIsOriginal.has_value()) continue;
		QJsonObject o;
		o["streamIndex"] = td.stream.streamIndex;
		o["flag"]        = QStringLiteral("original");
		o["value"]       = *td.desiredIsOriginal;
		flagFixArr.append(o);
	}
	const QString flagFixJson = flagFixArr.isEmpty()
	    ? QString()
	    : QString::fromUtf8(QJsonDocument(flagFixArr).toJson(QJsonDocument::Compact));

	JobRecord job;
	job.fileId          = f.id;
	job.status          = "proposed";
	job.summary         = summary;
	job.descriptionText = descriptionText;
	// Inherited (already user-edited) entries win over an auto-detected fix for
	// the same track — a deliberate in-panel edit is more authoritative.
	job.flagChangesJson = ActionEngine::mergeFlagChanges(flagFixJson, inheritedFlagChanges);

	if (needsRemux) {
		const QString     outputPath = f.path + ".tmp";
		const QStringList args       = actions.buildCommand(decision, outputPath);
		QJsonArray        arr;
		for (const QString& a : args) arr.append(a);

		const qint64 estimatedSavings = decision.estimatedSavingBytes();

		job.jobType             = "remux";
		job.commandArgsJson     = QJsonDocument(arr).toJson(QJsonDocument::Compact);
		job.savedBytes          = estimatedSavings;
		job.estimatedSavedBytes = estimatedSavings;
		job.streamEstimatesJson = decision.streamEstimatesJson();
	} else {
		// Flag-only fix — no container tracks change, so no mkvmerge run is needed.
		job.jobType         = "tag_edit";
		job.commandArgsJson = QStringLiteral("[]");
	}
	// originalStreamsJson and sidecarDeletionsJson are (re)computed from live data
	// right before the job actually runs (JobQueue::startJob) — a proposed job can
	// sit in the queue long enough for the on-disk sidecar layout to change, so a
	// snapshot frozen at proposal time would go stale.
	return db.insertJob(job) > 0;
}

void McMainWindow::setSubtitleLanguage(const FileRecord& file, const StreamRecord& stream,
                                        const QString& langCode)
{
	auto& db = DatabaseManager::instance();

	if (stream.isExternal) {
		if (stream.externalPath.isEmpty()) return;
		const QString videoBaseName = QFileInfo(file.path).completeBaseName();
		const QString newPath = ActionEngine::insertLanguageIntoSidecarPath(
			stream.externalPath, videoBaseName, langCode);
		DriveActivityMonitor::touchPath(stream.externalPath, QStringLiteral("Renaming sidecar subtitle (language)"));
		if (!QFile::rename(stream.externalPath, newPath)) {
			m_statusLabel->setText(tr("Failed to rename %1")
				.arg(QFileInfo(stream.externalPath).fileName()));
			return;
		}
		// Patch just this one stream row directly rather than doing a full ffprobe
		// rescan — a rescan unconditionally deletes any proposed/queued job for this
		// file (JobQueue::rescanFile), which would destroy the very job we might be
		// trying to update via syncExternalStreamLanguage below.
		db.updateStreamExternalInfo(file.id, stream.streamIndex, langCode, newPath);
		m_listModel->reloadFile(file.id);
		if (auto* d = qobject_cast<McFileCardDelegate*>(m_listView->itemDelegate()))
			d->invalidateSizeCacheFor(file.id);
		m_jobPanel->syncExternalStreamLanguage(file.id, stream.streamIndex, langCode, newPath);
		m_statusLabel->setText(tr("Set subtitle language to %1 for %2")
			.arg(McLanguageFlags::displayName(langCode), file.filename));
		return;
	}

	// Embedded track: apply immediately (mkvpropedit + DB), then re-analyze — the
	// user isn't watching a proposed job's decisions the way they are in the Queue.
	const qint64 fileId      = file.id;
	const QString filename   = file.filename;
	const int    streamIndex = stream.streamIndex;
	TrackFlagService::instance().apply(fileId, streamIndex, QStringLiteral("language"), langCode,
		[this, fileId, filename, langCode](bool ok) {
			if (!ok) {
				m_statusLabel->setText(tr("Failed to set subtitle language for %1").arg(filename));
				return;
			}
			m_listModel->reloadFile(fileId);
			const bool created = analyzeSingleFile(fileId);
			const bool hasExistingJob =
				DatabaseManager::instance().activeJobForFile(fileId).has_value();
			if (created || hasExistingJob) {
				m_jobPanel->refresh();
				m_listModel->refreshJobFilter();
			}
			if (created) {
				updateJobPanelVisibility(/*forceShow=*/true);
				m_jobPanel->scrollToFileJob(fileId);
			}
			m_statusLabel->setText(tr("Set subtitle language to %1 for %2")
				.arg(McLanguageFlags::displayName(langCode), filename));
		});
}

void McMainWindow::startDeepDolbyVisionScan(qint64 fileId, const QString& filePath,
                                             int streamIndex, int videoOrdinal)
{
	if (m_deepDvScanThread) {
		m_statusLabel->setText(tr("A Dolby Vision deep scan is already running"));
		return;
	}

	auto& tools = ExternalTools::instance();
	m_deepDvScanThread = new QThread(this);
	m_deepDvScanWorker = new DeepDvScanWorker(fileId, filePath, streamIndex, videoOrdinal,
	                                          tools.mkvmergePath(), tools.mkvextractPath(),
	                                          tools.doviToolPath());
	m_deepDvScanWorker->moveToThread(m_deepDvScanThread);

	m_deepDvScanDialog = new QProgressDialog(
		tr("Extracting and analyzing %1…").arg(QFileInfo(filePath).fileName()),
		tr("Cancel"), 0, 0, this);
	m_deepDvScanDialog->setWindowModality(Qt::WindowModal);
	m_deepDvScanDialog->setMinimumDuration(0);
	connect(m_deepDvScanDialog, &QProgressDialog::canceled, this, [this] {
		if (m_deepDvScanWorker) m_deepDvScanWorker->cancel();
	});

	connect(m_deepDvScanThread, &QThread::started, m_deepDvScanWorker, &DeepDvScanWorker::run);
	connect(m_deepDvScanWorker, &DeepDvScanWorker::finished, m_deepDvScanThread, &QThread::quit);
	// Same worker/thread teardown ordering as AnalyzeWorker/SimulateWorker: delete
	// from QThread::finished (main thread), not a direct self-deleteLater connection
	// on the worker (which would run on the worker thread, before the queued
	// DeepDvScanWorker::finished handler below has had a chance to run).
	connect(m_deepDvScanThread, &QThread::finished, this, [this] {
		if (m_deepDvScanWorker) {
			m_deepDvScanWorker->deleteLater();
			m_deepDvScanWorker = nullptr;
		}
		m_deepDvScanThread->deleteLater();
		m_deepDvScanThread = nullptr;
	});

	connect(m_deepDvScanWorker, &DeepDvScanWorker::finished, this,
		[this](qint64 fid, int sIdx, const QString& elType, const QString& errorMessage) {
			if (m_deepDvScanDialog) {
				m_deepDvScanDialog->close();
				m_deepDvScanDialog->deleteLater();
				m_deepDvScanDialog = nullptr;
			}
			if (elType.isEmpty()) {
				m_statusLabel->setText(errorMessage.isEmpty()
					? tr("Deep scan failed")
					: tr("Deep scan failed: %1").arg(errorMessage));
				return;
			}
			DatabaseManager::instance().updateDolbyVisionElType(
				fid, sIdx, elType, QDateTime::currentSecsSinceEpoch());
			m_listModel->reloadFile(fid);
			m_statusLabel->setText(tr("Deep scan complete: %1").arg(elType));
		});

	m_deepDvScanThread->start();
}

void McMainWindow::onAnalyzeLibrary()
{
	if (m_analyzeThread) return;   // already running

	auto& db = DatabaseManager::instance();
	QList<FileRecord> files;
	for (const auto& f : db.allFiles())
		if (!f.ignored) files << f;
	if (files.isEmpty()) {
		m_statusLabel->setText(tr("No files in library to analyze."));
		return;
	}

	// Pre-fetch forced removals from the UI model — must happen on the main thread
	QHash<qint64, QSet<int>> forcedRemovals;
	for (const auto& file : files) {
		const auto fr = m_listModel->forcedRemovalsFor(file.id);
		if (!fr.isEmpty())
			forcedRemovals.insert(file.id, fr);
	}

	m_analyzeJobCount = 0;
	m_progressBar->setMaximum(files.size());
	m_progressBar->setValue(0);
	m_progressBar->setVisible(true);
	m_actScanFolder->setEnabled(false);
	m_actAnalyze->setEnabled(false);
	m_actQuickAnalyze->setEnabled(false);
	m_btnCancelAnalyze->setEnabled(true);
	m_btnCancelAnalyze->setText(tr("Cancel Analyze"));
	m_btnCancelAnalyze->setToolTip(QString());
	m_btnCancelAnalyze->setVisible(true);

	m_analyzeThread = new QThread(this);
	m_analyzeWorker = new AnalyzeWorker(files, m_profile,
	                                    ExternalTools::instance().mkvmergePath(),
	                                    std::move(forcedRemovals));
	m_analyzeWorker->moveToThread(m_analyzeThread);

	connect(m_analyzeThread, &QThread::started,                m_analyzeWorker, &AnalyzeWorker::run);
	connect(m_analyzeWorker, &AnalyzeWorker::finished, m_analyzeThread,         &QThread::quit);
	// Worker deleted from QThread::finished, NOT via self-deleteLater on
	// AnalyzeWorker::finished — that would be a direct connection on the worker
	// thread, freeing the object before the queued onAnalyzeFinished (or a Cancel
	// click dereferencing m_analyzeWorker) runs on the main thread. Same pattern
	// as SimulateWorker in onSimulate().
	connect(m_analyzeThread, &QThread::finished, this, [this] {
		if (m_analyzeWorker) {
			m_analyzeWorker->deleteLater();
			m_analyzeWorker = nullptr;
		}
		m_analyzeThread->deleteLater();
		m_analyzeThread = nullptr;
	});

	connect(m_analyzeWorker, &AnalyzeWorker::progress,   this, &McMainWindow::onAnalyzeProgress);
	connect(m_analyzeWorker, &AnalyzeWorker::jobProposed, this, &McMainWindow::onAnalyzeJobProposed);
	connect(m_analyzeWorker, &AnalyzeWorker::finished,    this, &McMainWindow::onAnalyzeFinished);

	m_analyzeThread->start();
}

void McMainWindow::onQuickAnalyze()
{
	if (m_analyzeThread) return;   // already running

	auto& db = DatabaseManager::instance();
	QList<FileRecord> files;
	for (const auto& f : db.filesWithoutAnyJob())
		if (!f.ignored) files << f;
	if (files.isEmpty()) {
		m_statusLabel->setText(tr("No unanalyzed files found — everything already has a job."));
		return;
	}

	// Pre-fetch forced removals from the UI model — must happen on the main thread
	QHash<qint64, QSet<int>> forcedRemovals;
	for (const auto& file : files) {
		const auto fr = m_listModel->forcedRemovalsFor(file.id);
		if (!fr.isEmpty())
			forcedRemovals.insert(file.id, fr);
	}

	m_analyzeJobCount = 0;
	m_progressBar->setMaximum(files.size());
	m_progressBar->setValue(0);
	m_progressBar->setVisible(true);
	m_actScanFolder->setEnabled(false);
	m_actAnalyze->setEnabled(false);
	m_actQuickAnalyze->setEnabled(false);
	m_btnCancelAnalyze->setEnabled(true);
	m_btnCancelAnalyze->setText(tr("Cancel Quick Analyze"));
	m_btnCancelAnalyze->setVisible(true);

	m_analyzeThread = new QThread(this);
	m_analyzeWorker = new AnalyzeWorker(files, m_profile,
	                                    ExternalTools::instance().mkvmergePath(),
	                                    std::move(forcedRemovals));
	m_analyzeWorker->moveToThread(m_analyzeThread);

	connect(m_analyzeThread, &QThread::started,                m_analyzeWorker, &AnalyzeWorker::run);
	connect(m_analyzeWorker, &AnalyzeWorker::finished, m_analyzeThread,         &QThread::quit);
	// See onAnalyzeLibrary(): worker cleanup belongs to QThread::finished.
	connect(m_analyzeThread, &QThread::finished, this, [this] {
		if (m_analyzeWorker) {
			m_analyzeWorker->deleteLater();
			m_analyzeWorker = nullptr;
		}
		m_analyzeThread->deleteLater();
		m_analyzeThread = nullptr;
	});

	connect(m_analyzeWorker, &AnalyzeWorker::progress,   this, &McMainWindow::onAnalyzeProgress);
	connect(m_analyzeWorker, &AnalyzeWorker::jobProposed, this, &McMainWindow::onAnalyzeJobProposed);
	connect(m_analyzeWorker, &AnalyzeWorker::finished,    this, &McMainWindow::onAnalyzeFinished);

	m_analyzeThread->start();
}

void McMainWindow::onAnalyzeProgress(int current, int total, const QString& filename)
{
	m_progressBar->setValue(current);
	m_statusLabel->setText(tr("Analyzing %1/%2: %3").arg(current).arg(total).arg(filename));
}

void McMainWindow::onAnalyzeJobProposed(qint64 /*fileId*/)
{
	const bool isFirst = (m_analyzeJobCount == 0);
	++m_analyzeJobCount;
	if (isFirst) {
		// Show the queue immediately on the first hit rather than waiting for
		// the debounce timer or the end of analysis.
		m_jobPanel->refresh();
		m_listModel->refreshJobFilter();
		updateJobPanelVisibility(/*forceShow=*/true);
	}
	// Debounce: collapse subsequent bursts into one refresh 300 ms after the last.
	m_analyzeRefreshTimer->start();
}

void McMainWindow::onAnalyzeFinished(int /*analyzed*/, int created)
{
	// m_analyzeWorker is intentionally not nulled here — QThread::finished owns cleanup.
	m_progressBar->setVisible(false);
	m_btnCancelAnalyze->setVisible(false);
	m_actScanFolder->setEnabled(true);
	updateActionStates();

	m_jobPanel->refresh();
	m_listModel->refreshJobFilter();
	updateSavedLabel();
	if (created > 0)
		updateJobPanelVisibility(/*forceShow=*/true);
	m_statusLabel->setText(tr("Analyze complete — %1 job(s) proposed").arg(created));
}

void McMainWindow::onCopyCheckedFilesToFolder()
{
	if (m_closeOnCopyFinishPending) return;   // the app is quitting

	const QList<qint64> ids = m_listModel->checkedFileIds();
	if (ids.isEmpty()) return;

	auto& db = DatabaseManager::instance();
	QList<FileRecord> files;
	for (qint64 id : ids)
		if (const auto f = db.fileById(id)) files << *f;
	if (files.isEmpty()) return;

	const QString dir = QFileDialog::getExistingDirectory(
		this, tr("Copy Files To Folder"), m_lastCopyDestDir,
		QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
	if (dir.isEmpty()) return;   // cancelled — leave the checkboxes as-is
	m_lastCopyDestDir = dir;

	// Deselect as soon as the files are queued, so the next selection starts empty
	// and nothing gets queued twice.
	m_listModel->clearChecked();

	QList<CopyToFolderWorker::Item> items;
	for (const FileRecord& f : files)
		items << CopyToFolderWorker::Item{f.path, dir, f.sizeBytes};

	if (m_copyWorker && m_copyWorker->enqueue(items)) return;
	m_copyBacklog << items;
	// Otherwise the old worker is winding down, and its QThread::finished handler
	// starts the next one.
	if (!m_copyThread) startCopyWorker();
}

void McMainWindow::startCopyWorker()
{
	m_copyProgressBar->setMaximum(1000);
	m_copyProgressBar->setValue(0);
	m_copyProgressBar->setVisible(true);
	m_btnCancelCopy->setEnabled(true);
	m_btnCancelCopy->setText(tr("Cancel Copy"));
	m_btnCancelCopy->setVisible(true);

	m_copyThread = new QThread(this);
	m_copyWorker = new CopyToFolderWorker(std::exchange(m_copyBacklog, {}));
	m_copyWorker->moveToThread(m_copyThread);

	connect(m_copyThread, &QThread::started, m_copyWorker, &CopyToFolderWorker::run);
	connect(m_copyWorker, &CopyToFolderWorker::finished, m_copyThread, &QThread::quit);
	// See onAnalyzeLibrary(): worker cleanup belongs to QThread::finished, not a
	// direct self-deleteLater on CopyToFolderWorker::finished.
	connect(m_copyThread, &QThread::finished, this, [this] {
		if (m_copyWorker) {
			m_copyWorker->deleteLater();
			m_copyWorker = nullptr;
		}
		m_copyThread->deleteLater();
		m_copyThread = nullptr;
		if (m_closeOnCopyFinishPending)
			m_copyBacklog.clear();
		else if (!m_copyBacklog.isEmpty())
			startCopyWorker();
		m_closeOnCopyFinishPending = false;
	});

	connect(m_copyWorker, &CopyToFolderWorker::progress, this, &McMainWindow::onCopyProgress);
	connect(m_copyWorker, &CopyToFolderWorker::finished, this, &McMainWindow::onCopyFinished);

	m_copyThread->start();
}

void McMainWindow::onCopyProgress(int current, int total, const QString& filename, int filePercent, int permille)
{
	m_copyProgressBar->setValue(permille);
	m_statusLabel->setText(tr("Copying %1/%2 (%3%): %4")
	    .arg(QString::number(current), QString::number(total), QString::number(filePercent), filename));
}

void McMainWindow::onCopyFinished(int copied, const QStringList& failures, int notCopied)
{
	// m_copyWorker is intentionally not nulled here — QThread::finished owns cleanup.
	m_copyProgressBar->setVisible(false);
	m_btnCancelCopy->setVisible(false);

	QString status = tr("Copied %1 file(s) to folder").arg(copied);
	if (!failures.isEmpty()) status += tr(" — %1 failed").arg(failures.size());
	if (notCopied > 0)       status += tr(" — %1 cancelled").arg(notCopied);
	m_statusLabel->setText(status);

	if (failures.isEmpty() || m_closeOnCopyFinishPending) return;

	// Non-modal: the copy runs in the background, so its report must not interrupt.
	constexpr int kMaxListed = 10;
	QString details = failures.mid(0, kMaxListed).join(QLatin1Char('\n'));
	if (failures.size() > kMaxListed)
		details += tr("\n…and %1 more").arg(failures.size() - kMaxListed);
	auto* box = new QMessageBox(QMessageBox::Warning, tr("Copy to Folder"),
	                            tr("%1 file(s) could not be copied.").arg(failures.size()),
	                            QMessageBox::Ok, this);
	box->setTextFormat(Qt::PlainText);
	box->setInformativeText(details);
	if (failures.size() > kMaxListed)
		box->setDetailedText(failures.join(QLatin1Char('\n')));
	box->setAttribute(Qt::WA_DeleteOnClose);
	box->setWindowModality(Qt::NonModal);
	box->show();
}

void McMainWindow::onSimulate()
{
	if (m_simulateThread || m_analyzeThread) return;

	QList<FileRecord> files;
	for (const auto& f : DatabaseManager::instance().allFiles())
		if (!f.ignored) files << f;
	if (files.isEmpty()) return;

	m_actAnalyze->setEnabled(false);
	m_actSimulate->setEnabled(false);

	m_whatIfDialog = new McWhatIfDialog(files.size(), this);
	m_whatIfDialog->setWindowModality(Qt::ApplicationModal);

	m_simulateThread = new QThread(this);
	m_simulateWorker = new SimulateWorker(files, m_profile);
	m_simulateWorker->moveToThread(m_simulateThread);

	connect(m_simulateThread, &QThread::started,         m_simulateWorker, &SimulateWorker::run);
	connect(m_simulateWorker, &SimulateWorker::finished, m_simulateThread, &QThread::quit);
	// Worker is deleted here, NOT from SimulateWorker::finished. Connecting deleteLater()
	// to finished() is a direct connection (same thread), so the object is freed on the
	// worker thread before the queued onSimulateFinished slot on the main thread runs and
	// reads decisions() — use-after-free. QThread::finished fires only after the thread
	// has fully exited, by which point onSimulateFinished has already been delivered.
	connect(m_simulateThread, &QThread::finished, this, [this] {
		if (m_simulateWorker) {
			m_simulateWorker->deleteLater();
			m_simulateWorker = nullptr;
		}
		m_simulateThread->deleteLater();
		m_simulateThread = nullptr;
	});

	connect(m_simulateWorker, &SimulateWorker::progress, m_whatIfDialog, &McWhatIfDialog::onProgress);
	connect(m_simulateWorker, &SimulateWorker::finished, this, &McMainWindow::onSimulateFinished);

	// If the user closes the dialog (Cancel / Escape / X), cancel the worker and
	// null the pointer immediately — onSimulateFinished may still fire from the
	// queued signal if the worker had already emitted finished() before the dialog
	// was closed, and a stale pointer would crash.
	connect(m_whatIfDialog, &QDialog::rejected, this, [this] {
		m_whatIfDialog = nullptr;
		if (m_simulateWorker) m_simulateWorker->cancel();
	});

	// "Analyze Library" button in results
	connect(m_whatIfDialog, &McWhatIfDialog::analyzeRequested, this, &McMainWindow::onAnalyzeLibrary);

	m_simulateThread->start();
	m_whatIfDialog->show();
}

void McMainWindow::onSimulateFinished(int /*analyzed*/, int /*filesAffected*/)
{
	// Copy decisions before anything can free the worker (QThread::finished fires later).
	const auto decisions = m_simulateWorker ? m_simulateWorker->decisions() : QList<FileDecision>{};
	if (m_whatIfDialog && !m_whatIfDialog->isHidden())
		m_whatIfDialog->onFinished(decisions);
	// m_simulateWorker is intentionally not nulled here — QThread::finished owns cleanup.
	m_whatIfDialog = nullptr;
	updateActionStates();
}

void McMainWindow::setScanningState(bool scanning, bool quickScan)
{
	m_progressBar->setVisible(scanning);
	m_btnCancelScan->setVisible(scanning);
	if (scanning) {
		m_btnCancelScan->setEnabled(true);
		m_btnCancelScan->setText(quickScan ? tr("Cancel Quick Scan") : tr("Cancel Scan"));
		m_btnCancelScan->setToolTip(QString());
	} else {
		m_progressBar->setValue(0);
	}
	// Disable scan/analyze actions while scanning; restore proper conditional state when done
	m_actScanFolder->setEnabled(!scanning);
	m_actLibraryFolders->setEnabled(!scanning);
	if (scanning) {
		m_actScanLibrary->setEnabled(false);
		m_actQuickScan->setEnabled(false);
		m_actAnalyze->setEnabled(false);
		m_actQuickAnalyze->setEnabled(false);
		m_actSimulate->setEnabled(false);
	} else {
		updateActionStates();
	}
}

void McMainWindow::updateSavedLabel()
{
	auto&      settings       = AppSettings::instance();
	const bool includeManual  = settings.value(
	    QStringLiteral("settings/includeManualDeletesInTotals"), true).toBool();

	qint64 total = settings.reclaimedBytes();
	if (includeManual)
		total += settings.manualDeletedBytes();

	QString text;
	if (total > 0) {
		const double gb = total / 1073741824.0;
		if (gb >= 1024.0)
			text = tr("Reclaimed: %1 TB").arg(gb / 1024.0, 0, 'f', 2);
		else
			text = gb >= 1.0
			    ? tr("Reclaimed: %1 GB").arg(gb, 0, 'f', 2)
			    : tr("Reclaimed: %1 MB").arg(total / 1048576.0, 0, 'f', 1);
	} else {
		text = tr("Reclaimed: None");
	}
	m_savedLabel->setText(text);
	m_savedLabel->setToolTip(includeManual
	    ? tr("Includes files manually deleted from within the app (e.g. duplicates), not just "
	         "mkvmerge track removal. The leaderboard is unaffected by this — it only ever "
	         "counts mkvmerge track removal.")
	    : QString());
	m_savedLabel->setVisible(true);

	auto&        priceService = StoragePriceService::instance();
	qint64       cents        = priceService.moneySavedCentsUsd();
	if (includeManual)
		cents += priceService.manualMoneySavedCentsUsd();
	const double dollars = cents / 100.0;
	m_moneyLabel->setText(tr("Money Saved: $%1").arg(dollars, 0, 'f', 2));

	const QDateTime updated       = priceService.sourceUpdatedAt();
	const QString   sourceClause  = priceService.hasLivePrice()
	    ? tr("live average SATA HDD pricing (source: DatacenterDisk.com, updated %1)")
	          .arg(updated.isValid()
	                   ? QLocale().toString(updated.toLocalTime(), QLocale::ShortFormat)
	                   : tr("recently"))
	    : tr("a fallback storage-price estimate — live pricing from DatacenterDisk.com hasn't "
	         "been fetched yet");
	m_moneyLabel->setToolTip(includeManual
	    ? tr("Estimated from %1, including files manually deleted from within the app. The "
	         "leaderboard is unaffected by this — it only ever counts mkvmerge track removal.")
	          .arg(sourceClause)
	    : tr("Estimated from %1.").arg(sourceClause));
	m_moneyLabel->setVisible(true);
}

void McMainWindow::updateRemuxStatusBar()
{
	const int n = m_runningJobNames.size();
	if (n == 0) {
		m_progressBar->setVisible(false);
		return;
	}

	m_progressBar->setVisible(true);

	int finishing = 0;
	int progressSum = 0;
	int progressCount = 0;
	for (auto it = m_runningJobNames.cbegin(); it != m_runningJobNames.cend(); ++it) {
		const int pct = m_runningJobProgress.value(it.key(), 0);
		if (pct >= 100)
			++finishing;
		else {
			progressSum += pct;
			++progressCount;
		}
	}

	if (n == 1) {
		const auto it = m_runningJobNames.cbegin();
		const qint64 jobId = it.key();
		const QString name = it.value();
		const int pct = m_runningJobProgress.value(jobId, 0);
		if (pct >= 100) {
			m_progressBar->setRange(0, 0);
			m_statusLabel->setText(tr("Finishing '%1'").arg(name));
#ifdef Q_OS_WIN
			if (m_taskbar)
				m_taskbar->SetProgressState(reinterpret_cast<HWND>(winId()), TBPF_INDETERMINATE);
#endif
		} else {
			m_progressBar->setRange(0, 100);
			m_progressBar->setValue(pct);
			m_statusLabel->setText(tr("Processing '%1'").arg(name));
#ifdef Q_OS_WIN
			setTaskbarProgress(pct);
#endif
		}
		return;
	}

	if (finishing == n) {
		m_progressBar->setRange(0, 0);
		m_statusLabel->setText(tr("Finishing %1 jobs").arg(n));
#ifdef Q_OS_WIN
		if (m_taskbar)
			m_taskbar->SetProgressState(reinterpret_cast<HWND>(winId()), TBPF_INDETERMINATE);
#endif
		return;
	}

	const int avgPct = progressCount > 0 ? progressSum / progressCount : 0;
	m_progressBar->setRange(0, 100);
	m_progressBar->setValue(avgPct);
#ifdef Q_OS_WIN
	setTaskbarProgress(avgPct);
#endif

	m_statusLabel->setText(tr("Processing %1 jobs").arg(n));
}

void McMainWindow::updateActionStates()
{
	const bool hasRoots = !AppSettings::instance().value("scan/roots").toStringList().isEmpty();
	const bool hasFiles = m_listModel->totalCount() > 0;
	m_actScanLibrary->setEnabled(hasRoots);
	m_actQuickScan->setEnabled(hasRoots);
	m_actAnalyze->setEnabled(hasFiles);
	m_actQuickAnalyze->setEnabled(hasFiles);
	m_actSimulate->setEnabled(hasFiles);
}

bool McMainWindow::revealFileInLibrary(qint64 fileId)
{
	int row = m_listModel->rowForFile(fileId);
	if (row < 0) {
		bool ignored = false;
		if (m_listModel->hasFile(fileId, &ignored)) {
			m_filterPanel->clearFilters(ignored);
			row = m_listModel->rowForFile(fileId);
		}
	}
	if (row < 0) return false;
	const QModelIndex idx = m_listModel->index(row);
	m_listView->selectionModel()->setCurrentIndex(idx, QItemSelectionModel::ClearAndSelect);
	m_listView->scrollTo(idx, QAbstractItemView::PositionAtCenter);
	m_listView->setFocus(Qt::OtherFocusReason);
	return true;
}

void McMainWindow::updateJobPanelVisibility(bool forceShow)
{
	const bool hasJobs = !DatabaseManager::instance().allJobsForPanel().isEmpty();

	if (forceShow && hasJobs) {
		m_jobPanelPinned = false;
		AppSettings::instance().setValue("mainWindow/queueHidden", false);
	}

	const bool shouldShow = hasJobs && !m_jobPanelPinned;

	if (m_actToggleQueue) {
		QSignalBlocker blocker(m_actToggleQueue);
		m_actToggleQueue->setChecked(shouldShow);
		m_actToggleQueue->setEnabled(hasJobs);
	}
	if (m_menuQueueBtn) {
		auto* toggle = static_cast<McQueueToggle*>(m_menuQueueBtn);
		toggle->setChecked(shouldShow);
		toggle->setEnabled(hasJobs);
	}

	if (shouldShow) {
		const int total = m_splitter->height();
		if (total <= 0) return;   // window not yet laid out — retry on next visibility sync

		const bool wasHidden = !m_jobPanel->isVisible();
		m_jobPanel->setVisible(true);
		if (wasHidden) {
			if (m_splitterRestored) {
				// restoreState already captured the correct sizes — don't overwrite.
				m_splitterRestored = false;
			} else {
				const int bottom = m_savedJobPanelHeight > 0
				                 ? m_savedJobPanelHeight
				                 : qMax(160, total / 4);
				m_splitter->setSizes({ total - bottom, bottom });
			}
		}
	} else if (!shouldShow && m_jobPanel->isVisible()) {
		const QList<int> sz = m_splitter->sizes();
		if (sz.size() > 1 && sz[1] > 0)
			m_savedJobPanelHeight = sz[1];
		m_jobPanel->setVisible(false);
	}
}

qint64 McMainWindow::currentReclaimedMb() const
{
	return AppSettings::instance().reclaimedBytes() / (1024 * 1024);
}

QString McMainWindow::promptForHighscoreName(qint64 mb)
{
	bool ok = false;
	QString name = QInputDialog::getText(this, tr("Join the Leaderboard"),
	    tr("You've reclaimed %1 MB so far!\n"
	       "Enter a name to appear on MediaCurator's public leaderboard:").arg(mb),
	    QLineEdit::Normal, QString(), &ok).trimmed();
	if (!ok || name.isEmpty()) {
		AppSettings::instance().setValue("highscore/optedOut", true);
		return QString();
	}
	name.truncate(20);
	AppSettings::instance().setValue("highscore/playerName", name);
	AppSettings::instance().setValue("highscore/optedOut", false);
	return name;
}

void McMainWindow::submitHighscoreIfDue()
{
	qint64 mb = currentReclaimedMb();
	if (mb < 1)
		return;

	QString name = AppSettings::instance().value("highscore/playerName").toString();
	if (name.isEmpty()) {
		if (AppSettings::instance().value("highscore/optedOut", false).toBool())
			return;   // declined previously; only asks again via the leaderboard dialog's Join button
		name = promptForHighscoreName(mb);
		if (name.isEmpty())
			return;
	}

	// Clamp against this player's last dreamlo-posted score (cached from the
	// most recent fetch) — generous enough that a legitimate one-time bulk
	// cleanup still climbs the board, but bounds how far a tampered local
	// counter can jump the shared leaderboard in a single submission. No
	// previous entry (first-ever submission) means nothing to clamp against.
	// Tune upward as real usage data comes in from larger libraries.
	constexpr qint64 kMaxHighscoreJumpMb = 500LL * 1024;   // 500 GB/submission
	for (const HighscoreEntry& e : m_lastHighscoreEntries) {
		if (e.name.compare(name, Qt::CaseInsensitive) == 0) {
			if (mb > e.score + kMaxHighscoreJumpMb) {
				qWarning() << "Highscore: clamping implausible jump from" << e.score
				           << "to" << mb << "MB for" << name;
				mb = e.score + kMaxHighscoreJumpMb;
			}
			break;
		}
	}

	HighscoreClient::instance().submitScore(name, mb);
}

void McMainWindow::onHighscoreLeaderboardReady(QList<HighscoreEntry> entries)
{
	if (entries.isEmpty() && !m_lastHighscoreEntries.isEmpty()) {
		// The board only ever grows (entries are added via submitScore(), never
		// removed), so a real leaderboard never goes from non-empty to empty
		// between fetches. dreamlo occasionally returns a transient empty/
		// malformed body (rate limiting, eventual-consistency lag right after a
		// write) — treat that as a bad response rather than clobbering good
		// cached data and hiding the band.
		qWarning() << "HighscoreClient: ignoring empty leaderboard response, keeping cached entries";
		return;
	}

	m_lastHighscoreEntries = entries;   // already sorted by HighscoreClient

	// Recovery floor: if our local counter reads 0 but we've clearly submitted
	// under this name before (a name is only ever saved once a real score has
	// been submitted), the local integrity check most likely reset it as a
	// false positive — restore from the last value dreamlo has on record
	// rather than leaving a real user's history erased.
	const QString name = AppSettings::instance().value("highscore/playerName").toString();
	if (!name.isEmpty() && AppSettings::instance().reclaimedBytes() == 0) {
		for (const HighscoreEntry& e : entries) {
			if (e.name.compare(name, Qt::CaseInsensitive) == 0 && e.score > 0) {
				AppSettings::instance().restoreReclaimedBytes(e.score * 1024LL * 1024LL);
				break;
			}
		}
	}

	// Startup recovery (see constructor): submit only if the local counter is
	// ahead of what dreamlo actually holds for this player. An identical score
	// is a no-op re-submit that would just bump our "Last active" date.
	if (m_highscoreStartupCheckPending) {
		m_highscoreStartupCheckPending = false;
		qint64 serverMb = -1;
		for (const HighscoreEntry& e : entries) {
			if (e.name.compare(name, Qt::CaseInsensitive) == 0) {
				serverMb = e.score;
				break;
			}
		}
		if (currentReclaimedMb() > serverMb)
			QTimer::singleShot(0, this, &McMainWindow::submitHighscoreIfDue);
	}

	if (m_highscoreBand)
		m_highscoreBand->setEntries(entries.mid(0, 5));
	if (m_highscoreDialog)
		m_highscoreDialog->setEntries(entries);
	updateHighscoreVisibility();
}

void McMainWindow::updateHighscoreVisibility()
{
	if (!HighscoreClient::instance().isEnabled())
		return;   // UI was never created

	const bool hasData    = !m_lastHighscoreEntries.isEmpty();
	const bool shouldShow = hasData && !m_highscoreBandPinned;

	if (m_actToggleHighscore) {
		QSignalBlocker blocker(m_actToggleHighscore);
		m_actToggleHighscore->setChecked(shouldShow);
		m_actToggleHighscore->setEnabled(true);
	}
	if (m_menuHighscoreBtn) {
		auto* toggle = static_cast<McQueueToggle*>(m_menuHighscoreBtn);
		toggle->setChecked(shouldShow);
		toggle->setEnabled(true);
	}
	if (m_highscoreBand)
		m_highscoreBand->setVisible(shouldShow);
}

void McMainWindow::onDownloadQueueChanged()
{
	const QList<DownloadQueueItem> items = DownloadClientRegistry::instance().allQueueItems();
	if (m_downloadQueueBand)
		m_downloadQueueBand->setItems(items);
	if (m_downloadQueueDialog)
		m_downloadQueueDialog->setItems(items);
	updateDownloadQueueVisibility();

	// Best-effort proxy for "the download client's drive is being written to"
	// — provider status strings (NZBGet/SABnzbd) aren't normalized enough to
	// reliably detect "actively downloading" vs. queued/paused, so any
	// non-empty queue counts. 0 (the default) means "not tracked", e.g. a
	// temp/cache drive outside every storage group.
	const int downloadingGroup = DownloadIntegrationSettings::downloadingStorageGroup();
	if (downloadingGroup > 0 && !items.isEmpty())
		DriveActivityMonitor::touch(downloadingGroup, QStringLiteral("Download client queue is active (%1 item(s))").arg(items.size()));
}

void McMainWindow::updateDownloadQueueVisibility()
{
	const bool configured = DownloadClientRegistry::instance().anyConfigured();
	// Always toggleable once a download client is configured — an empty queue
	// shows an explicit "No active downloads" state (see McDownloadQueueBand)
	// rather than disabling the button, which read as "broken" when nothing
	// was queued.
	const bool shouldShow = configured && !m_downloadQueueBandPinned;

	if (m_actToggleDownloadQueue) {
		QSignalBlocker blocker(m_actToggleDownloadQueue);
		m_actToggleDownloadQueue->setVisible(configured);
		m_actToggleDownloadQueue->setChecked(shouldShow);
		m_actToggleDownloadQueue->setEnabled(configured);
	}
	if (m_menuDownloadQueueBtn) {
		auto* toggle = static_cast<McQueueToggle*>(m_menuDownloadQueueBtn);
		toggle->setVisible(configured);
		toggle->setChecked(shouldShow);
		toggle->setEnabled(configured);
	}
	if (m_downloadQueueBand)
		m_downloadQueueBand->setVisible(shouldShow);
}

void McMainWindow::onDownloadsCompleted(QStringList /*names*/, QString /*providerId*/)
{
	// Independent of autoQuickScan below — this just reflects that the
	// completed download's own post-processing already sorted the file onto
	// a real storage drive, which the status-bar indicator should show even
	// if auto-scanning is off. 0 (the default) means "not tracked", e.g. a
	// download client whose temp/cache drive isn't part of any storage group.
	const int finishedGroup = DownloadIntegrationSettings::downloadFinishedStorageGroup();
	if (finishedGroup > 0)
		DriveActivityMonitor::touch(finishedGroup, QStringLiteral("Download completed and moved to storage"));

	// Shared across every provider — see DownloadIntegrationSettings' class
	// comment for why this isn't looked up per-providerId.
	if (!DownloadIntegrationSettings::autoQuickScanOnComplete())
		return;
	if (isScanning())
		return;   // skip silently — no modal, unlike the manual Quick Scan path

	const QStringList roots = AppSettings::instance().value("scan/roots").toStringList();
	if (roots.isEmpty())
		return;   // nothing configured to scan yet

	m_pendingAutoAnalyze = DownloadIntegrationSettings::autoQuickAnalyzeOnComplete();
	startScanRoots(roots, /*quickScan=*/true, /*silent=*/true);
}

void McMainWindow::launchInDefaultPlayer(const QString& rawPath)
{
	// Delegates to the OS shell (ShellExecute / LSOpenURLsWithRole / xdg-open),
	// which resolves the file's registered default app by extension — whatever
	// the user has set as their system default player, not a specific hardcoded app.
	DriveActivityMonitor::touchPath(rawPath, QStringLiteral("Opening in default player"));
	QDesktopServices::openUrl(QUrl::fromLocalFile(rawPath));
}

void McMainWindow::onSettings()
{
	McSettingsDialog dlg(m_profile, this);

	// Applies to both the library cards and the job queue cards (separate
	// delegate instance) — used both for the live drag preview below and to
	// restore/commit the value once the dialog closes.
	auto applyFanartOpacity = [this](double opacity) {
		if (auto* d = qobject_cast<McFileCardDelegate*>(m_listView->itemDelegate()))
			d->setFanartOpacity(opacity);
		m_jobPanel->setFanartOpacity(opacity);
	};
	connect(&dlg, &McSettingsDialog::fanartOpacityChanged, this, applyFanartOpacity);

	dlg.exec();

	// Not part of UserProfile — re-read regardless of Accepted/Rejected since
	// AppSettings has no change signal to drive this automatically. On Accept
	// this matches what was just live-previewed; on Cancel it reverts the
	// preview back to whatever was saved before the dialog opened.
	applyFanartOpacity(AppSettings::instance().value("library/fanartOpacity", 5).toInt() / 100.0);
	updateSavedLabel();
	updateDownloadQueueVisibility();
}

void McMainWindow::onAbout()
{
	auto* dlg = new QDialog(this);
	dlg->setWindowTitle(tr("About MediaCurator"));
	dlg->setAttribute(Qt::WA_DeleteOnClose);
	dlg->setFixedWidth(480);

	auto* mainLayout = new QVBoxLayout(dlg);
	mainLayout->setSpacing(0);
	mainLayout->setContentsMargins(0, 0, 0, 0);

	// ── Cinematic banner ──────────────────────────────────────────────────────
	constexpr int BW = 480, BH = 170;
	constexpr int BSTRIP = 16;

	QPixmap banner(BW, BH);
	banner.fill(QColor(0x0d, 0x0e, 0x1a));
	{
		QPainter bp(&banner);
		bp.setRenderHint(QPainter::Antialiasing);
		bp.setRenderHint(QPainter::SmoothPixmapTransform);

		// 1. Base gradient
		{
			QLinearGradient bg(0, 0, 0, BH);
			bg.setColorAt(0.0, QColor(0x16, 0x18, 0x2e));
			bg.setColorAt(0.5, QColor(0x0f, 0x10, 0x20));
			bg.setColorAt(1.0, QColor(0x08, 0x09, 0x13));
			bp.fillRect(0, 0, BW, BH, bg);
		}

		// 2. Poster mosaic (same as splash — graceful no-op when cache is empty)
		{
			const QString posterDir = QStandardPaths::writableLocation(
				QStandardPaths::AppDataLocation) + "/posters";
			const QStringList files = QDir(posterDir).entryList({"*.jpg"}, QDir::Files);

			if (!files.isEmpty()) {
				constexpr int PW = 52, PH = 78, STEP = PW + 4;
				const int cols = BW / STEP + 2;
				const int needed = cols * 2;

				QList<QPixmap> pool;
				pool.reserve(needed);
				for (int i = 0; pool.size() < needed && i < needed * 2; ++i) {
					QPixmap pm(posterDir + "/" + files[i % files.size()]);
					if (!pm.isNull())
						pool.append(pm.scaled(PW, PH, Qt::IgnoreAspectRatio,
						                      Qt::SmoothTransformation));
				}

				if (!pool.isEmpty()) {
					const struct { int y; int xOff; } rows[2] = {
						{ -6,       0 },
						{ 88,  -STEP / 2 },
					};
					bp.setOpacity(0.15);
					int pi = 0;
					for (const auto& row : rows)
						for (int c = 0; c < cols; ++c, ++pi)
							bp.drawPixmap(row.xOff + c * STEP, row.y, pool[pi % pool.size()]);
					bp.setOpacity(1.0);
				}
			}
		}

		// 3. Dark overlay
		{
			QLinearGradient ov(0, 0, 0, BH);
			ov.setColorAt(0.0, QColor(0x0d, 0x0e, 0x1a, 205));
			ov.setColorAt(0.5, QColor(0x0d, 0x0e, 0x1a, 155));
			ov.setColorAt(1.0, QColor(0x0d, 0x0e, 0x1a, 205));
			bp.fillRect(0, 0, BW, BH, ov);
		}

		// 4. Radial vignette
		{
			QRadialGradient vig(BW / 2.0, BH / 2.0, BW * 0.65);
			vig.setColorAt(0.25, QColor(0, 0, 0,   0));
			vig.setColorAt(1.00, QColor(0, 0, 0, 200));
			bp.fillRect(0, 0, BW, BH, vig);
		}

		// 5. Film strips
		{
			const QColor stripBg(0x06, 0x06, 0x0f, 235);
			const QColor holeCol(0x1c, 0x1e, 0x34);   // visibly lighter than strip
			const QColor edgeCol(0x2a, 0x2a, 0x46, 160);
			constexpr int HOLE_W = 8, HOLE_H = 12, HOLE_R = 2, HOLE_STEP = 26;

			for (int side = 0; side < 2; ++side) {
				const int sx = (side == 0) ? 0 : BW - BSTRIP;
				bp.setPen(Qt::NoPen);
				bp.setBrush(stripBg);
				bp.drawRect(sx, 0, BSTRIP, BH);

				bp.setPen(QPen(edgeCol, 1));
				const int ex = (side == 0) ? BSTRIP : BW - BSTRIP - 1;
				bp.drawLine(ex, 0, ex, BH);

				bp.setPen(Qt::NoPen);
				bp.setBrush(holeCol);
				const int hx = sx + (BSTRIP - HOLE_W) / 2;
				for (int y = 1; y + HOLE_H <= BH; y += HOLE_STEP)
					bp.drawRoundedRect(hx, y, HOLE_W, HOLE_H, HOLE_R, HOLE_R);
			}
		}

		// 6. Film grain (stable seed)
		{
			QRandomGenerator rng(0x4d43'5241u);
			for (int i = 0; i < 2500; ++i)
				bp.setPen(QColor(255, 255, 255, rng.bounded(4, 12))),
				bp.drawPoint(rng.bounded(BW), rng.bounded(BH));
		}

		// 7. App icon with glow
		{
			constexpr int SZ = 56, IY = 12;
			const int IX = (BW - SZ) / 2;

			QRadialGradient glow(BW / 2.0, IY + SZ / 2.0, SZ * 0.9);
			glow.setColorAt(0.0, QColor(0x4a, 0x68, 0xd8, 55));
			glow.setColorAt(1.0, QColor(0, 0, 0, 0));
			bp.fillRect(IX - SZ / 2, IY - SZ / 2, SZ * 2, SZ * 2, glow);

			QSvgRenderer icon(QStringLiteral(":/icons/app_icon.svg"));
			icon.render(&bp, QRectF(IX, IY, SZ, SZ));
		}

		// 8. Title + accent line
		{
			bp.setFont(QFont("Segoe UI", 22, QFont::Light));
			bp.setPen(QColor(0xe8, 0xe8, 0xff));
			bp.drawText(QRect(BSTRIP, 78, BW - BSTRIP * 2, 36),
			            Qt::AlignHCenter | Qt::AlignVCenter, "MediaCurator");

			// Sample of the Job Queue card's live size bar: green (mkvmerge progress,
			// complete) fills the full width, blue (output bytes vs. original size)
			// sits on top and stops short by the saved fraction, exposing a green sliver.
			constexpr int LW = 190, LH = 3;
			const int lx = (BW - LW) / 2;
			constexpr int ly = 118;
			constexpr double kSavedFraction = 0.10;
			bp.fillRect(lx, ly, LW, LH, QColor(0x30, 0x30, 0x40));
			bp.fillRect(lx, ly, LW, LH, QColor(0x5a, 0xe8, 0x5a));
			bp.fillRect(lx, ly, qRound(LW * (1.0 - kSavedFraction)), LH, QColor(0x64, 0xb4, 0xf0));
		}

		// 9. Version + brand
		{
			bp.setFont(QFont("Segoe UI", 9));
			bp.setPen(QColor(0x72, 0x72, 0xa8));
			bp.drawText(QRect(BSTRIP, 124, BW - BSTRIP * 2, 22),
			            Qt::AlignHCenter | Qt::AlignVCenter,
			            QString("v%1  ·  Bleze Software")
			                .arg(QCoreApplication::applicationVersion()));
		}

		bp.end();
	}

	auto* bannerLabel = new QLabel(dlg);
	bannerLabel->setPixmap(banner);
	bannerLabel->setFixedSize(BW, BH);
	mainLayout->addWidget(bannerLabel);

	// ── Info section ──────────────────────────────────────────────────────────
	auto* infoLayout = new QVBoxLayout;
	infoLayout->setContentsMargins(20, 16, 20, 8);
	infoLayout->setSpacing(6);

	auto* descLabel = new QLabel(
		tr("Scan your video library with ffprobe, apply smart policy rules to identify "
		   "redundant audio and subtitle tracks, then use MKVToolNix to losslessly "
		   "strip them — no re-encoding, no quality loss."), dlg);
	descLabel->setWordWrap(true);
	infoLayout->addWidget(descLabel);

	infoLayout->addSpacing(6);

	auto makeRow = [&](const QString& key, const QString& val) {
		auto* lbl = new QLabel(
			QString("<span style='color:#8888aa;'>%1</span>  %2").arg(key, val), dlg);
		lbl->setTextFormat(Qt::RichText);
		infoLayout->addWidget(lbl);
		return lbl;
	};
	// "Built with" versions come from the actual library/header, not a hand-maintained
	// string: Qt via qVersion() (runtime), nlohmann/json via the vendored header's own
	// NLOHMANN_JSON_VERSION_* macros (third_party/nlohmann/json.hpp), so both track
	// whatever's actually linked/vendored without needing to be updated here by hand.
	const QString nlohmannVersion = QString("%1.%2.%3")
		.arg(NLOHMANN_JSON_VERSION_MAJOR).arg(NLOHMANN_JSON_VERSION_MINOR).arg(NLOHMANN_JSON_VERSION_PATCH);

	// ffprobe/mkvmerge versions are queried from the bundled binaries themselves
	// (ExternalTools::ffprobeVersion()/mkvmergeVersion() run `-version`/`--version`),
	// so this always reflects whatever's actually in tools/<platform>/.
	const QString ffprobeVer  = ExternalTools::instance().ffprobeVersion();
	const QString mkvmergeVer = ExternalTools::instance().mkvmergeVersion();
	const QString doviToolVer = ExternalTools::instance().doviToolVersion();

	makeRow(tr("Author:"),  tr("Jacob Pedersen — Bleze Software"));
	makeRow(tr("License:"), tr("Apache 2.0 — open source, free to use and modify"));
	makeRow(tr("Built with:"),
		QString("Qt %1  ·  SQLite  ·  nlohmann/json %2").arg(qVersion(), nlohmannVersion));
	makeRow(tr("Bundled tools:"),
		QString("ffprobe %1 (LGPL)  ·  mkvmerge %2 (GPL, MKVToolNix)")
			.arg(ffprobeVer.isEmpty()  ? tr("(not found)") : ffprobeVer,
			     mkvmergeVer.isEmpty() ? tr("(not found)") : mkvmergeVer));
	makeRow(tr("Deep scan tool:"),
		QString("dovi_tool %1 (MIT)")
			.arg(doviToolVer.isEmpty() ? tr("(not found)") : doviToolVer));

	auto* githubLabel = makeRow(tr("GitHub:"),
		QStringLiteral("<a href=\"https://github.com/bleze/MediaCurator\">"
		               "github.com/bleze/MediaCurator</a>"));
	githubLabel->setOpenExternalLinks(true);

	mainLayout->addLayout(infoLayout);

	// ── Close button ──────────────────────────────────────────────────────────
	auto* btnBox = new QDialogButtonBox(QDialogButtonBox::Close, dlg);
	connect(btnBox, &QDialogButtonBox::rejected, dlg, &QDialog::reject);
	auto* btnLayout = new QHBoxLayout;
	btnLayout->setContentsMargins(16, 4, 16, 14);
	btnLayout->addStretch();
	btnLayout->addWidget(btnBox);
	mainLayout->addLayout(btnLayout);

	btnBox->button(QDialogButtonBox::Close)->setFocus();
	dlg->exec();
}

void McMainWindow::onDonate()
{
	McDonateDialog dlg(QStringLiteral("MediaCurator"),
	                   tr("If MediaCurator saves you money on storage or just makes managing "
	                      "your media library less painful, consider saying thanks or supporting "
	                      "continued development."),
	                   this, svgIcon(":/icons/copy.svg"), svgIcon(":/icons/link.svg"));
	dlg.exec();
}

void McMainWindow::onCheckForUpdates()
{
	m_actCheckUpdates->setEnabled(false);
	UpdateChecker::instance().check(/*silent=*/false);
}

void McMainWindow::onUpdateAvailable(QString version, QString htmlUrl, QString releaseNotes,
                                      QString installerUrl, bool /*silent*/)
{
	m_actCheckUpdates->setEnabled(true);

	QMessageBox box(this);
	box.setIcon(QMessageBox::Information);
	box.setWindowTitle(tr("Update Available"));
	box.setText(tr("MediaCurator %1 is available (you have %2).")
	                .arg(version, QCoreApplication::applicationVersion()));
	if (!releaseNotes.isEmpty())
		box.setDetailedText(releaseNotes);
	QAbstractButton* updateBtn = nullptr;
	if (!installerUrl.isEmpty())
		updateBtn = box.addButton(tr("Update Now"), QMessageBox::AcceptRole);
	auto* viewBtn = box.addButton(tr("View Release"), QMessageBox::ActionRole);
	auto* skipBtn = box.addButton(tr("Skip This Version"), QMessageBox::DestructiveRole);
	box.addButton(tr("Remind Me Later"), QMessageBox::RejectRole);
	box.exec();

	if (updateBtn && box.clickedButton() == updateBtn) {
		m_updateProgressDlg = new QProgressDialog(
		    tr("Downloading MediaCurator %1…").arg(version),
		    tr("Cancel"), 0, 100, this);
		m_updateProgressDlg->setWindowModality(Qt::WindowModal);
		m_updateProgressDlg->setMinimumDuration(0);
		m_updateProgressDlg->setAutoClose(false);
		m_updateProgressDlg->setAutoReset(false);
		connect(m_updateProgressDlg, &QProgressDialog::canceled, this, [] {
			UpdateChecker::instance().cancelDownload();
		});
		m_updateProgressDlg->show();
		UpdateChecker::instance().downloadAndInstall(installerUrl);
	} else if (box.clickedButton() == viewBtn) {
		QDesktopServices::openUrl(QUrl(htmlUrl));
	} else if (box.clickedButton() == skipBtn) {
		UpdateChecker::instance().skipVersion(version);
	}
}

void McMainWindow::onUpdateDownloadProgress(qint64 received, qint64 total)
{
	if (!m_updateProgressDlg) return;
	if (total > 0) {
		m_updateProgressDlg->setMaximum(static_cast<int>(total / 1024));
		m_updateProgressDlg->setValue(static_cast<int>(received / 1024));
	}
}

void McMainWindow::onUpdateDownloadFailed(QString error)
{
	if (m_updateProgressDlg) {
		m_updateProgressDlg->close();
		m_updateProgressDlg->deleteLater();
		m_updateProgressDlg = nullptr;
	}
	QMessageBox::warning(this, tr("Update Failed"), error);
}

void McMainWindow::onUpdateInstallerReady(QString path)
{
	logRestartDebug(QStringLiteral("installer downloaded, deferring launch until teardown completes — calling close() now (activeJob=%1)")
	                    .arg(m_jobQueue->hasActiveJob() ? "yes" : "no"));
	if (m_updateProgressDlg) {
		m_updateProgressDlg->close();
		m_updateProgressDlg->deleteLater();
		m_updateProgressDlg = nullptr;
	}
	// Stash the path rather than launching now — this process still has the
	// .exe/DLLs open, and the elevated installer's uninstall-before-install
	// step would race those locks the moment it starts. main() calls
	// UpdateChecker::launchInstaller() with this path only after app.exec()
	// returns and this window is fully destroyed (see pendingInstallerPath()).
	m_pendingInstallerPath = path;
	close();
}

void McMainWindow::onUpdateUpToDate(bool silent)
{
	m_actCheckUpdates->setEnabled(true);
	if (silent) return;
	QMessageBox::information(this, tr("Check for Updates"),
		tr("You're running the latest version (%1).").arg(QCoreApplication::applicationVersion()));
}

void McMainWindow::onUpdateCheckFailed(QString error, bool silent)
{
	m_actCheckUpdates->setEnabled(true);
	if (silent) return;
	QMessageBox::warning(this, tr("Check for Updates"),
		tr("Could not check for updates:\n%1").arg(error));
}

void McMainWindow::onShowPreview(qint64 fileId)
{
	auto& db = DatabaseManager::instance();

	const auto fileOpt = db.fileById(fileId);
	if (!fileOpt) return;

	const auto streams = db.streamsForFile(fileId);

	FileRecord f = *fileOpt;
	if (f.originalLanguage.isEmpty()) {
		const QString lang = OriginalLanguageDetector::detect(f, streams);
		if (!lang.isEmpty()) {
			db.updateFileOriginalLanguage(f.id, lang);
			f.originalLanguage = lang;
		}
	}

	RuleEngine engine(m_profile);
	const FileDecision decision = engine.evaluateFile(f, streams);

	QString flagChangesJson;
	if (const auto job = db.activeJobForFile(fileId))
		flagChangesJson = job->flagChangesJson;

	McPreviewDialog dlg(decision, flagChangesJson, this);
	dlg.exec();
}

// ── Windows taskbar progress ──────────────────────────────────────────────────

#ifdef Q_OS_WIN
void McMainWindow::setTaskbarProgress(int value, int total)
{
	if (!m_taskbar) {
		if (FAILED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
		                             IID_ITaskbarList3,
		                             reinterpret_cast<void**>(&m_taskbar)))) {
			m_taskbar = nullptr;
			return;
		}
		m_taskbar->HrInit();
	}
	const HWND hwnd = reinterpret_cast<HWND>(winId());
	m_taskbar->SetProgressState(hwnd, TBPF_NORMAL);
	m_taskbar->SetProgressValue(hwnd, static_cast<ULONGLONG>(value),
	                                   static_cast<ULONGLONG>(total));
}

void McMainWindow::clearTaskbarProgress()
{
	if (!m_taskbar) return;
	m_taskbar->SetProgressState(reinterpret_cast<HWND>(winId()), TBPF_NOPROGRESS);
}
#endif

} // namespace Mc
