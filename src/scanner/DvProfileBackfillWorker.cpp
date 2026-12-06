#include "scanner/DvProfileBackfillWorker.h"
#include "scanner/FfprobeScanner.h"
#include "scanner/ScanWorker.h"

#include <QDir>
#include <QFileInfo>

namespace Mc {

namespace {
// True only when the file's library root is reachable but the file itself isn't
// there, i.e. it was deleted or moved outside the app. A sleeping/offline NAS
// fails the root check too, and a file under no configured root can't be proven
// gone either way. The root is re-checked after the file check so a NAS dropping
// in between can't make a present file look missing.
bool isGoneFromReachableRoot(const QString& filePath, const QStringList& roots)
{
	const QString path = QDir::cleanPath(filePath);
	for (const QString& r : roots) {
		const QString root = QDir::cleanPath(r);
		if (root.isEmpty()) continue;
		const QString prefix = root.endsWith(QLatin1Char('/')) ? root : root + QLatin1Char('/');
		if (!path.startsWith(prefix, Qt::CaseInsensitive)) continue;
		const auto rootReachable = [&root] { return QFileInfo(root).isDir(); };
		return rootReachable() && !QFileInfo::exists(path) && rootReachable();
	}
	return false;
}
}

DvProfileBackfillWorker::DvProfileBackfillWorker(QString ffprobePath, QObject* parent)
	: QObject(parent), m_ffprobePath(std::move(ffprobePath))
{}

void DvProfileBackfillWorker::run()
{
	auto& db = DatabaseManager::instance();
	const auto pending = db.filesNeedingDvCheck();

	const FfprobeScanner scanner(m_ffprobePath);
	int processed = 0;
	const int total = pending.size();

	for (const FileRecord& f : pending) {
		// Checked per file (cheap relative to the ffprobe call itself) rather than
		// only between batches, so a cancel requested mid-run doesn't have to wait
		// for a whole batch to finish first.
		if (m_cancelled.load(std::memory_order_relaxed)) break;

		const auto result = scanner.scanFile(f.path);
		if (result.success) {
			// Combine with sidecar subtitles same as a normal scan (ScanWorker) —
			// insertStreams() replaces every stream row for this file, and ffprobe
			// alone never sees external sidecar files.
			const auto sidecars = ScanWorker::scanSidecarSubtitles(
				f.path, ScanWorker::nextSidecarStreamIndex(result.streams),
				m_detectSidecarSubtitleLanguage);
			auto allStreams = result.streams;
			allStreams.append(sidecars);
			db.insertStreams(f.id, allStreams);
			db.markDvChecked(f.id);

			for (const StreamRecord& s : result.streams) {
				if (s.hdrFormat == QLatin1String("DolbyVision")) {
					emit fileDolbyVisionFound(f.id);
					break;
				}
			}
		} else if (isGoneFromReachableRoot(f.path, m_libraryRoots)) {
			// Deleted or moved outside MediaCurator — drop the stale row (as a full
			// scan would) instead of re-probing a file that no longer exists on
			// every launch, waking the drive each time.
			if (db.deleteFile(f.id))
				emit fileRemoved(f.id);
		}
		// Any other failure (e.g. a NAS-hosted file temporarily unreachable) leaves
		// dv_checked=0 so this file is retried on a later launch instead of being
		// silently skipped forever.
		++processed;
		emit progress(processed, total);
	}

	emit finished(processed);
}

} // namespace Mc
