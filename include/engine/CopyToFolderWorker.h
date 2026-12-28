#pragma once

#include <QAtomicInt>
#include <QElapsedTimer>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QStringList>

namespace Mc {

// Copies queued files one at a time on a background thread — unlike Windows
// Explorer's multi-file copy (which parallelizes across files and can thrash a
// spinning/NAS drive), this deliberately serializes so only one file is ever being
// read/written at once. More files can be appended while it runs, each with its own
// destination folder. See McMainWindow::onCopyCheckedFilesToFolder.
class CopyToFolderWorker : public QObject
{
	Q_OBJECT
public:
	struct Item {
		QString path;
		QString destDir;
		qint64  sizeBytes = 0;   // from the DB; only used to weigh the overall progress
	};

	explicit CopyToFolderWorker(const QList<Item>& items, QObject* parent = nullptr);

	// Thread-safe. Items already waiting for (or being copied to) the same folder are
	// dropped. Returns false, taking nothing, once the worker has stopped accepting
	// work (queue ran dry or was cancelled) — the caller must start a new worker.
	[[nodiscard]] bool enqueue(const QList<Item>& items);

	// Aborts the current file (its partial copy is removed) and drops the rest.
	void cancel();
	// Lets the current file finish, then drops the rest.
	void stopAfterCurrent();

public slots:
	void run();

signals:
	// permille covers the whole queue by size; filePercent only the current file.
	void progress(int current, int total, const QString& filename, int filePercent, int permille);
	// failures: one "filename — reason" line per file. notCopied: files dropped by a
	// cancel/stop, including the one aborted midway.
	void finished(int copied, const QStringList& failures, int notCopied);

private:
	enum class Result { Copied, Failed, Cancelled };

	void    appendLocked(const QList<Item>& items);
	Result  copyOne(const Item& item, QString* error);
	// Reports progress and keeps the drive indicator lit, at most every 200 ms.
	// Returns false when the copy must be aborted.
	bool    tick(const Item& item, const QString& destPath, qint64 done, qint64 size);
	void    emitProgress(const Item& item, qint64 done, qint64 size);

	QMutex        m_mutex;            // guards everything down to m_closed
	QList<Item>   m_items;            // every item of this run, in order
	int           m_current    = -1;  // index into m_items
	qint64        m_totalBytes = 0;
	bool          m_closed     = false;

	qint64        m_doneBytes  = 0;   // worker thread only: planned size of handled items
	QElapsedTimer m_lastTick;         // worker thread only
	QAtomicInt    m_cancelled{0};
};

} // namespace Mc
