#include "engine/CopyToFolderWorker.h"
#include "core/DriveActivityMonitor.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutexLocker>

#include <functional>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace Mc {

namespace {

enum class CopyStatus { Ok, Failed, Aborted };

// Called with (bytes copied, file size); returns false to abort.
using TickFn = std::function<bool(qint64, qint64)>;

#ifdef Q_OS_WIN
// Extended-length form, so paths over MAX_PATH work like they do with QFile.
std::wstring extendedPath(const QString& path)
{
	const QString native = QDir::toNativeSeparators(QDir::cleanPath(path));
	if (native.startsWith(QLatin1String("\\\\?\\")))
		return native.toStdWString();
	if (native.startsWith(QLatin1String("\\\\")))
		return (QStringLiteral("\\\\?\\UNC\\") + native.mid(2)).toStdWString();
	return (QStringLiteral("\\\\?\\") + native).toStdWString();
}

DWORD CALLBACK copyProgress(LARGE_INTEGER size, LARGE_INTEGER done, LARGE_INTEGER, LARGE_INTEGER,
                            DWORD, DWORD, HANDLE, HANDLE, LPVOID data)
{
	const auto& tick = *static_cast<const TickFn*>(data);
	return tick(done.QuadPart, size.QuadPart) ? PROGRESS_CONTINUE : PROGRESS_CANCEL;
}

// CopyFileEx is what QFile::copy uses underneath (CopyFile): it keeps timestamps and
// lets a NAS copy server-side when both paths are on it.
CopyStatus copyContents(const QString& src, const QString& dest, const TickFn& tick, QString* error)
{
	if (CopyFileExW(extendedPath(src).c_str(), extendedPath(dest).c_str(), copyProgress,
	                const_cast<TickFn*>(&tick), nullptr, 0))
		return CopyStatus::Ok;
	const DWORD code = GetLastError();
	if (code == ERROR_REQUEST_ABORTED)
		return CopyStatus::Aborted;
	*error = qt_error_string(static_cast<int>(code)).trimmed();
	return CopyStatus::Failed;
}
#else
CopyStatus copyContents(const QString& src, const QString& dest, const TickFn& tick, QString* error)
{
	QFile in(src);
	QFile out(dest);
	if (!in.open(QIODevice::ReadOnly)) {
		*error = in.errorString();
		return CopyStatus::Failed;
	}
	if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		*error = out.errorString();
		return CopyStatus::Failed;
	}
	const qint64 size = in.size();
	qint64 done = 0;
	QByteArray buffer(4 * 1024 * 1024, Qt::Uninitialized);
	while (done < size) {
		if (!tick(done, size))
			return CopyStatus::Aborted;
		const qint64 n = in.read(buffer.data(), buffer.size());
		if (n <= 0) {
			*error = n < 0 ? in.errorString() : CopyToFolderWorker::tr("the source file ended early");
			return CopyStatus::Failed;
		}
		if (out.write(buffer.constData(), n) != n) {
			*error = out.errorString();
			return CopyStatus::Failed;
		}
		done += n;
	}
	if (!out.flush()) {
		*error = out.errorString();
		return CopyStatus::Failed;
	}
	out.setFileTime(in.fileTime(QFileDevice::FileModificationTime), QFileDevice::FileModificationTime);
	out.setPermissions(in.permissions());
	return CopyStatus::Ok;
}
#endif

QString destPathFor(const CopyToFolderWorker::Item& item)
{
	return QDir::cleanPath(item.destDir + QLatin1Char('/') + QFileInfo(item.path).fileName());
}

} // namespace

CopyToFolderWorker::CopyToFolderWorker(const QList<Item>& items, QObject* parent)
	: QObject(parent)
{
	appendLocked(items);
}

void CopyToFolderWorker::appendLocked(const QList<Item>& items)
{
	for (const Item& item : items) {
		bool alreadyQueued = false;
		for (int i = qMax(0, m_current); i < m_items.size() && !alreadyQueued; ++i)
			alreadyQueued = m_items[i].path == item.path && m_items[i].destDir == item.destDir;
		if (alreadyQueued) continue;
		m_items << item;
		m_totalBytes += item.sizeBytes;
	}
}

bool CopyToFolderWorker::enqueue(const QList<Item>& items)
{
	QMutexLocker lock(&m_mutex);
	if (m_closed) return false;
	appendLocked(items);
	return true;
}

void CopyToFolderWorker::cancel()
{
	m_cancelled.storeRelaxed(1);
	stopAfterCurrent();
}

void CopyToFolderWorker::stopAfterCurrent()
{
	QMutexLocker lock(&m_mutex);
	m_closed = true;
}

void CopyToFolderWorker::run()
{
	int copied = 0;
	QStringList failures;

	for (;;) {
		Item item;
		{
			QMutexLocker lock(&m_mutex);
			if (m_closed || m_current + 1 >= m_items.size()) {
				m_closed = true;
				break;
			}
			item = m_items.at(++m_current);
		}

		QString error;
		const Result result = copyOne(item, &error);
		if (result == Result::Cancelled) break;
		if (result == Result::Copied)
			++copied;
		else
			failures << tr("%1 — %2").arg(QFileInfo(item.path).fileName(), error);
		m_doneBytes += item.sizeBytes;
	}

	// m_closed is set, so m_items can no longer change.
	emit finished(copied, failures, static_cast<int>(m_items.size() - copied - failures.size()));
}

CopyToFolderWorker::Result CopyToFolderWorker::copyOne(const Item& item, QString* error)
{
	const QString destPath = destPathFor(item);
	const auto touchBoth = [&] {
		DriveActivityMonitor::touchPath(item.path, QStringLiteral("Copy to folder: reading"));
		DriveActivityMonitor::touchPath(destPath, QStringLiteral("Copy to folder: writing"));
	};
	emitProgress(item, 0, item.sizeBytes);
	touchBoth();
	m_lastTick.start();

	// Never overwrite a same-named file already at the destination.
	if (QFile::exists(destPath)) {
		*error = tr("already exists in %1").arg(QDir::toNativeSeparators(item.destDir));
		return Result::Failed;
	}

	// Copied under a temporary name, so a crash or lost connection can't leave a
	// partial file that looks like a finished movie.
	const QString partPath = destPath + QStringLiteral(".mccopy.part");
	const CopyStatus status = copyContents(item.path, partPath,
		[&](qint64 done, qint64 size) { return tick(item, destPath, done, size); }, error);

	Result result = Result::Failed;
	if (status == CopyStatus::Ok) {
		QFile part(partPath);
		if (part.rename(destPath))   // refuses to overwrite
			result = Result::Copied;
		else
			*error = part.errorString();
	} else if (status == CopyStatus::Aborted) {
		result = Result::Cancelled;
	}
	if (result != Result::Copied)
		QFile::remove(partPath);

	// Re-touch so the indicator's fade starts when the drive went idle.
	touchBoth();
	return result;
}

bool CopyToFolderWorker::tick(const Item& item, const QString& destPath, qint64 done, qint64 size)
{
	if (m_cancelled.loadRelaxed()) return false;
	if (m_lastTick.elapsed() >= 200) {
		m_lastTick.restart();
		DriveActivityMonitor::touchPath(item.path, QStringLiteral("Copy to folder: reading"));
		DriveActivityMonitor::touchPath(destPath, QStringLiteral("Copy to folder: writing"));
		emitProgress(item, done, size);
	}
	return true;
}

void CopyToFolderWorker::emitProgress(const Item& item, qint64 done, qint64 size)
{
	int current = 0, total = 0;
	qint64 totalBytes = 0;
	{
		QMutexLocker lock(&m_mutex);
		current    = m_current + 1;
		total      = static_cast<int>(m_items.size());
		totalBytes = m_totalBytes;
	}
	const double fraction = size > 0 ? qBound(0.0, double(done) / double(size), 1.0) : 0.0;
	const double overall  = totalBytes > 0
		? (double(m_doneBytes) + fraction * double(item.sizeBytes)) / double(totalBytes) : 0.0;
	emit progress(current, total, QFileInfo(item.path).fileName(),
	              static_cast<int>(fraction * 100), static_cast<int>(qBound(0.0, overall, 1.0) * 1000));
}

} // namespace Mc
