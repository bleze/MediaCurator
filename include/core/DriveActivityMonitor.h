#pragma once
#include <QElapsedTimer>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QString>

#include "core/StorageGroupSettings.h"

namespace Mc {

/**
 * DriveActivityMonitor — broadcasts "a storage group's drive was just touched"
 * for the status-bar drive-activity indicator (McDriveActivityIndicator).
 *
 * touch()/touchPath() are safe to call from any thread (scan/poster/job worker
 * threads all touch disk), including at high frequency — an internal debounce
 * drops calls that arrive within kMinIntervalMs of the group's last accepted one, so a
 * tight ScanWorker loop doesn't spam signal emissions. Qt's automatic queued
 * connection handles the cross-thread delivery to the GUI-thread indicator.
 */
class DriveActivityMonitor : public QObject {
	Q_OBJECT
public:
	static DriveActivityMonitor& instance();

	// Records disk activity for a known storage group (1..StorageGroupSettings::MaxGroup).
	// reason is a short human-readable cause ("Library scan", "Poster lookup")
	// shown in the indicator's tooltip; path is the file/folder involved, if any.
	static void touch(int group, const QString& reason, const QString& path = {});
	// Convenience for call sites that only have a path — resolves the group via
	// StorageGroupSettings::driveGroupForPath(); a no-op for paths on no library drive.
	static void touchPath(const QString& filePath, const QString& reason);

	struct LastActivity {
		int     group   = 0;  // 0 = none this run and nothing ever persisted
		qint64  epochMs = 0;
		QString reason;
		QString path;
	};

	// In-memory: whatever touch() last recorded this run (0/0 if none yet).
	static LastActivity current();
	// Most recent first; consecutive touches with the same group+reason are
	// merged into one entry (time/path refreshed), capped at kMaxRecent.
	static QList<LastActivity> recent();
	// Writes current() to AppSettings — call once at shutdown (McMainWindow::
	// closeEvent) so the indicator can resume mid-fade across a restart instead
	// of resetting to idle. A no-op if nothing was touched this run, so a
	// session with zero disk activity doesn't clobber a still-relevant
	// timestamp left by the previous one.
	static void persist();
	// Reads back whatever persist() last wrote — call once when the indicator
	// widget is constructed.
	static LastActivity loadPersisted();

signals:
	// Always delivered on the thread this object lives in (the GUI thread —
	// it's constructed the first time instance() runs, expected to be early
	// in main() before any worker thread exists).
	void activity(int group);

private:
	DriveActivityMonitor() = default;

	QMutex        m_mutex;
	// Per group, so one group's steady touches can't swallow another group's.
	QElapsedTimer m_lastAccepted[StorageGroupSettings::MaxGroup + 1];
	LastActivity  m_current;
	QList<LastActivity> m_recent;
	static constexpr qint64 kMinIntervalMs = 250;
	static constexpr int    kMaxRecent     = 6;
};

} // namespace Mc
