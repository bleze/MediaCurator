#include "scanner/ScanWorker.h"
#include "core/DatabaseManager.h"
#include "core/DriveActivityMonitor.h"
#include "core/StorageGroupSettings.h"
#include "scanner/NfoParser.h"
#include "scanner/SubtitleLanguageDetector.h"
#include "scanner/EditionDetector.h"
#include "engine/ActionEngine.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QDebug>
#include <QRegularExpression>
#include <QSet>

#include <functional>

#ifdef Q_OS_WIN
#include <windows.h>
static FILETIME toFileTime(const QDateTime& dt)
{
	const qint64 ns100 = (dt.toMSecsSinceEpoch() + Q_INT64_C(11644473600000)) * 10000;
	FILETIME ft;
	ft.dwLowDateTime  = static_cast<DWORD>(ns100 & 0xFFFFFFFF);
	ft.dwHighDateTime = static_cast<DWORD>((ns100 >> 32) & 0xFFFFFFFF);
	return ft;
}
// Restore a renamed sidecar subtitle's own creation/modified timestamps. Mirrors
// preserveTimestamps() in RemuxJob.cpp/JobQueue.cpp.
static void preserveTimestamps(const QString& target, const QDateTime& origCreated, const QDateTime& origModified)
{
	HANDLE h = CreateFileW(reinterpret_cast<const wchar_t*>(target.utf16()),
	                       FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING,
	                       FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) return;
	FILETIME ftCreated  = origCreated.isValid()  ? toFileTime(origCreated)  : FILETIME{};
	FILETIME ftModified = origModified.isValid() ? toFileTime(origModified) : FILETIME{};
	SetFileTime(h,
	            origCreated.isValid()  ? &ftCreated  : nullptr,
	            nullptr,
	            origModified.isValid() ? &ftModified : nullptr);
	CloseHandle(h);
}
// Restore the folder's own timestamps after a sidecar rename touches its directory
// entry, so a language-detection rename doesn't bubble the movie's folder up as
// "newest" in media libraries that sort by Date Modified. Mirrors preserveDirTimestamps()
// in OpenSubtitlesClient.cpp, needs FILE_FLAG_BACKUP_SEMANTICS to open a directory handle.
static void preserveDirTimestamps(const QString& dirPath, const QDateTime& origCreated, const QDateTime& origModified)
{
	HANDLE h = CreateFileW(reinterpret_cast<const wchar_t*>(dirPath.utf16()),
	                       FILE_WRITE_ATTRIBUTES,
	                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
	                       nullptr, OPEN_EXISTING,
	                       FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (h == INVALID_HANDLE_VALUE) return;
	FILETIME ftCreated  = origCreated.isValid()  ? toFileTime(origCreated)  : FILETIME{};
	FILETIME ftModified = origModified.isValid() ? toFileTime(origModified) : FILETIME{};
	SetFileTime(h,
	            origCreated.isValid()  ? &ftCreated  : nullptr,
	            nullptr,
	            origModified.isValid() ? &ftModified : nullptr);
	CloseHandle(h);
}
#endif

namespace Mc {

const QStringList& ScanWorker::videoExtensions()
{
	static const QStringList exts = {
		"mkv", "mka", "mks",       // Matroska
		"mp4", "m4v", "m4a",       // MP4
		"avi",                      // AVI
		"wmv", "wma", "asf",       // Windows Media
		"m2ts", "ts", "m2t",       // MPEG transport stream
		"vob",                      // DVD
		"ogm", "ogg", "ogv",       // Ogg
		"flv",                      // Flash
		"mov", "qt",               // QuickTime
		"webm",                     // WebM
		"divx",                     // DivX
		"iso",                      // Blu-ray / DVD disc image
	};
	return exts;
}

// Subtitle file extensions → codec name for StreamRecord
static const QHash<QString, QString>& subtitleExtToCodec()
{
	static const QHash<QString, QString> m = {
		{"srt",  "subrip"},
		{"ass",  "ass"},
		{"ssa",  "ass"},
		{"vtt",  "webvtt"},
		{"sub",  "dvd_subtitle"},
	};
	return m;
}

// Language token → ISO 639-2 code (covers ISO 639-1 two-letter codes and common full names)
static const QHash<QString, QString>& subtitleLangMap()
{
	static const QHash<QString, QString> m = {
		// ISO 639-1
		{"en","eng"},{"da","dan"},{"de","deu"},{"fr","fra"},{"es","spa"},
		{"it","ita"},{"nl","nld"},{"sv","swe"},{"nb","nor"},{"nn","nor"},
		{"fi","fin"},{"pl","pol"},{"pt","por"},{"ru","rus"},{"zh","zho"},
		{"ja","jpn"},{"ko","kor"},{"ar","ara"},{"cs","ces"},{"sk","slk"},
		{"hu","hun"},{"ro","ron"},{"el","ell"},{"tr","tur"},{"he","heb"},
		{"uk","ukr"},{"hr","hrv"},{"sr","srp"},{"bg","bul"},{"lt","lit"},
		{"lv","lav"},{"et","est"},{"sl","slv"},{"is","isl"},{"ca","cat"},
		{"hi","hin"},{"th","tha"},{"vi","vie"},{"id","ind"},{"ms","msa"},
		// Full names
		{"english","eng"},{"danish","dan"},{"german","deu"},{"french","fra"},
		{"spanish","spa"},{"italian","ita"},{"dutch","nld"},{"swedish","swe"},
		{"norwegian","nor"},{"finnish","fin"},{"polish","pol"},{"portuguese","por"},
		{"russian","rus"},{"chinese","zho"},{"japanese","jpn"},{"korean","kor"},
		{"arabic","ara"},{"czech","ces"},{"slovak","slk"},{"hungarian","hun"},
		{"romanian","ron"},{"greek","ell"},{"turkish","tur"},{"hebrew","heb"},
		{"ukrainian","ukr"},{"croatian","hrv"},{"serbian","srp"},{"bulgarian","bul"},
	};
	return m;
}

// Reads up to this many raw bytes of a sidecar subtitle file to sample for
// language detection — enough dialogue for CLD2 to be confident without
// reading pathologically large files in full.
static constexpr qint64 kSubtitleSampleReadCap = 200 * 1024;

// Strips subtitle-format markup/timing so only dialogue prose remains, for
// feeding to SubtitleLanguageDetector. Returns empty for formats with no
// text to extract (image-based .sub/VobSub, per subtitleExtToCodec() above)
// or files that fail to open.
//
// Read as UTF-8 unconditionally, matching NfoParser's convention elsewhere —
// older rips in other codepages (e.g. Windows-1252) will feed CLD2 a partially
// garbled sample, but the detector's own confidence threshold is what catches
// that: a corrupted sample just fails to reach kMinConfidencePercent and gets
// skipped rather than misdetected.
static QString extractSubtitleSampleText(const QFileInfo& fi)
{
	const QString ext = fi.suffix().toLower();
	if (ext != QLatin1String("srt") && ext != QLatin1String("ass") &&
	    ext != QLatin1String("ssa") && ext != QLatin1String("vtt"))
		return {};

	QFile f(fi.absoluteFilePath());
	if (!f.open(QIODevice::ReadOnly))
		return {};
	const QString content = QString::fromUtf8(f.read(kSubtitleSampleReadCap));

	static const QRegularExpression tagRe(QStringLiteral("<[^>]*>|\\{[^}]*\\}"));
	static const QRegularExpression digitsOnlyRe(QStringLiteral("^\\d+$"));
	const bool isAss = (ext == QLatin1String("ass") || ext == QLatin1String("ssa"));

	QString sample;
	sample.reserve(4096);
	for (const QString& rawLine : content.split(QLatin1Char('\n'))) {
		QString line = rawLine.trimmed();
		if (line.isEmpty())
			continue;

		if (isAss) {
			if (!line.startsWith(QLatin1String("Dialogue:")))
				continue;
			// "Dialogue: Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text"
			int commas = 0, textStart = -1;
			for (int i = 0; i < line.size(); ++i) {
				if (line[i] == QLatin1Char(',') && ++commas == 9) { textStart = i + 1; break; }
			}
			if (textStart < 0)
				continue;
			line = line.mid(textStart);
			line.replace(QLatin1String("\\N"), QLatin1String(" "));
			line.replace(QLatin1String("\\n"), QLatin1String(" "));
		} else {
			if (line.contains(QLatin1String("-->")) || line == QLatin1String("WEBVTT") ||
			    digitsOnlyRe.match(line).hasMatch())
				continue;
		}

		line.remove(tagRe);
		if (line.isEmpty())
			continue;

		sample += line;
		sample += QLatin1Char(' ');
		if (sample.size() >= 4000)
			break; // plenty for a confident read; avoid scanning huge files fully
	}
	return sample;
}

int ScanWorker::nextSidecarStreamIndex(const QList<StreamRecord>& containerStreams)
{
	int maxIdx = -1;
	for (const StreamRecord& s : containerStreams) {
		if (!s.isExternal && s.streamIndex > maxIdx)
			maxIdx = s.streamIndex;
	}
	return maxIdx + 1;
}

static bool externalSidecarsEqual(const QList<StreamRecord>& a, const QList<StreamRecord>& b)
{
	auto fingerprint = [](const QList<StreamRecord>& streams) {
		QStringList parts;
		for (const StreamRecord& s : streams) {
			if (!s.isExternal) continue;
			parts << QStringLiteral("%1|%2|%3")
			             .arg(s.externalPath, s.language)
			             .arg(s.isForced ? 1 : 0);
		}
		parts.sort();
		return parts;
	};
	return fingerprint(a) == fingerprint(b);
}

bool ScanWorker::refreshSidecarStreamsIfChanged(DatabaseManager& db, qint64 fileId,
                                                const QString& videoPath, bool detectLanguage)
{
	const auto existing = db.streamsForFile(fileId);
	QList<StreamRecord> container;
	QList<StreamRecord> oldExternal;
	container.reserve(existing.size());
	for (const StreamRecord& s : existing) {
		if (s.isExternal)
			oldExternal << s;
		else
			container << s;
	}

	const auto newSidecars = scanSidecarSubtitles(videoPath, nextSidecarStreamIndex(container), detectLanguage);
	if (externalSidecarsEqual(oldExternal, newSidecars))
		return false;

	auto allStreams = container;
	allStreams.append(newSidecars);
	return db.insertStreams(fileId, allStreams);
}

QList<StreamRecord> ScanWorker::scanSidecarSubtitles(const QString& videoPath, int startIndex,
                                                      bool detectLanguage)
{
	const QFileInfo videoFi(videoPath);
	const QString dir      = videoFi.absolutePath();
	const QString baseName = videoFi.completeBaseName();  // filename without last extension
	DriveActivityMonitor::touchPath(videoPath, QStringLiteral("Scanning sidecar subtitles"));

	const QStringList nameFilters = {"*.srt","*.ass","*.ssa","*.vtt","*.sub"};
	const QFileInfoList candidates = QDir(dir).entryInfoList(nameFilters, QDir::Files);

	static const QRegularExpression separatorRe(QStringLiteral("[._\\-]"));
	// Disambiguates multiple sidecars of the same language that can't share a filename,
	// e.g. "movie.en2.srt" / "movie.en3.srt" alongside "movie.en.srt".
	static const QRegularExpression trailingDigitsRe(QStringLiteral("^([a-z]+)([0-9]+)$"));

	// Captured lazily on the first rename below — a language-detection rename touches
	// the directory entry, which bumps the folder's Date Modified on Windows and makes
	// the movie look "new" in library views that sort by it.
	QDateTime dirOrigCreated, dirOrigModified;
	bool anyRenamed = false;

	QList<StreamRecord> result;
	int idx = startIndex;

	for (const QFileInfo& fi : candidates) {
		const QString subBase = fi.completeBaseName();
		// Must start with the video's complete base name (case-insensitive)
		if (!subBase.startsWith(baseName, Qt::CaseInsensitive)) continue;
		const QString remainder = subBase.mid(baseName.length()); // "" | ".en" | "-en" | ".en.forced" …

		QString lang;
		QString dupSuffix; // trailing digit stripped off the language token, e.g. "2" for "en2"
		bool isForced     = false;
		bool isSDH        = false;
		bool unknownToken = false;

		static const QRegularExpression iso3Re(QStringLiteral("^[a-z]{3}$"));

		if (!remainder.isEmpty()) {
			// Strip leading separator, then split further parts
			QString rest = remainder;
			if (!rest.isEmpty() && (rest[0] == '.' || rest[0] == '-' || rest[0] == '_'))
				rest = rest.mid(1);
			const QStringList parts = rest.split(separatorRe, Qt::SkipEmptyParts);
			for (const QString& part : parts) {
				QString lower = part.toLower();
				if (lower == QLatin1String("forced"))                         { isForced = true; continue; }
				if (lower == QLatin1String("default"))                        continue;
				if (lower == QLatin1String("sdh") || lower == QLatin1String("hi") || lower == QLatin1String("cc")) { isSDH = true; continue; }
				if (lang.isEmpty()) {
					QString suffix;
					const auto digitsMatch = trailingDigitsRe.match(lower);
					if (digitsMatch.hasMatch()) {
						lower  = digitsMatch.captured(1);
						suffix = digitsMatch.captured(2);
					}
					const QString mapped = subtitleLangMap().value(lower);
					if (!mapped.isEmpty()) {
						lang      = mapped;
						dupSuffix = suffix;
						continue;
					}
					if (iso3Re.match(lower).hasMatch()) {
						lang      = lower;  // assume it's already ISO 639-2
						dupSuffix = suffix;
						continue;
					}
				}
				// Kodi's convention: the remainder holds only flag/language tokens.
				// Anything else means this file belongs to a different, prefix-sharing
				// video — "Rocky II.en.srt" must not attach to "Rocky.mkv".
				unknownToken = true;
				break;
			}
		}
		if (unknownToken) continue;

		QString finalPath = fi.absoluteFilePath();

		// Filename carried no language token — read the dialogue itself and, only on
		// a high-confidence read, rename the file so the language is never re-guessed
		// (subsequent scans will then parse it straight from the filename above).
		if (lang.isEmpty() && detectLanguage) {
			const QString sample = extractSubtitleSampleText(fi);
			if (const auto detected = SubtitleLanguageDetector::detect(sample)) {
				const QString lower  = detected->code.toLower();
				const QString mapped = subtitleLangMap().value(lower);
				const QString code639_2 = !mapped.isEmpty() ? mapped
				                         : (lower.length() == 3 ? lower : QString());
				if (!code639_2.isEmpty()) {
					const QString newPath = ActionEngine::insertLanguageIntoSidecarPath(
						finalPath, baseName, code639_2);
					if (QFile::exists(newPath)) {
						qWarning() << "Detected language for" << fi.fileName()
						           << "but" << QFileInfo(newPath).fileName()
						           << "already exists — leaving unlabeled";
					} else {
#ifdef Q_OS_WIN
						if (!anyRenamed) {
							dirOrigCreated  = QFileInfo(dir).birthTime();
							dirOrigModified = QFileInfo(dir).lastModified();
						}
						const QDateTime fileOrigCreated  = fi.birthTime();
						const QDateTime fileOrigModified = fi.lastModified();
#endif
						if (QFile::rename(finalPath, newPath)) {
							qDebug() << "Detected" << code639_2 << "(" << detected->confidencePercent
							         << "% confidence ) for" << fi.fileName()
							         << "-> renamed to" << QFileInfo(newPath).fileName();
							lang       = code639_2;
							finalPath  = newPath;
							anyRenamed = true;
#ifdef Q_OS_WIN
							preserveTimestamps(newPath, fileOrigCreated, fileOrigModified);
#endif
						}
					}
				}
			}
		}

		StreamRecord s;
		s.streamIndex       = idx++;
		s.codecType         = QStringLiteral("subtitle");
		s.codecName         = subtitleExtToCodec().value(fi.suffix().toLower());
		s.language          = lang;
		if (!dupSuffix.isEmpty())
			s.title = QStringLiteral("#%1").arg(dupSuffix);
		s.trackType         = QStringLiteral("main");
		s.isForced          = isForced;
		s.isHearingImpaired = isSDH;
		s.isExternal        = true;
		s.externalPath      = finalPath;
		result.append(s);
	}

#ifdef Q_OS_WIN
	if (anyRenamed)
		preserveDirTimestamps(dir, dirOrigCreated, dirOrigModified);
#endif

	return result;
}

ScanWorker::ScanWorker(const QString& ffprobePath, QObject* parent)
	: QObject(parent)
	, m_ffprobePath(ffprobePath)
{}

namespace {
// First video track, or a default-constructed (empty codecType) StreamRecord if none —
// callers treat an empty codecType as "no video track to badge."
StreamRecord firstVideoStream(const QList<StreamRecord>& streams)
{
	for (const auto& s : streams) {
		if (s.codecType == QLatin1String("video"))
			return s;
	}
	return {};
}

// Comparison key for folder paths. Lower-cased because Windows (and default macOS)
// file systems are case-insensitive; on a case-sensitive one this only errs on the
// safe side — two folders differing just by case are never pruned for each other.
QString dirKey(const QString& path)
{
	return QDir::cleanPath(path).toLower();
}

// Parent folder key of a dirKey(), keeping a drive root's trailing slash ("d:/").
QString parentDirKey(const QString& key)
{
	const int slash = key.lastIndexOf(QLatin1Char('/'));
	if (slash < 0) return {};
	QString parent = key.left(slash);
	if (parent.isEmpty() || parent.endsWith(QLatin1Char(':')))
		parent += QLatin1Char('/');
	return parent;
}
}

void ScanWorker::run()
{
	if (m_rootPath.isEmpty()) {
		emit error("No scan path set");
		emit finished(0, 0, 0, 0, 0, 0, {}, {});
		return;
	}

	const int storageGroup = StorageGroupSettings::groupForRoot(m_rootPath);
	DriveActivityMonitor::touch(storageGroup, m_quickScan ? QStringLiteral("Quick scan started") : QStringLiteral("Full scan started"), m_rootPath);

	// An unreachable root (NAS asleep/offline, drive unplugged) lists as empty,
	// which the prune passes below can't tell apart from "everything was deleted":
	// a full scan would drop every library row under it.
	if (!QFileInfo(m_rootPath).isDir()) {
		qWarning() << "ScanWorker: root not reachable, skipping scan:" << m_rootPath;
		emit error(QStringLiteral("Folder not reachable: ") + m_rootPath);
		emit finished(0, 0, 0, 0, 0, 0, {}, {});
		return;
	}

	auto& db = DatabaseManager::instance();
	const qint64 scanRunId = db.beginScanRun(m_rootPath);
	FfprobeScanner scanner(m_ffprobePath);
	const QStringList& exts = videoExtensions();

	int added = 0, updated = 0, failed = 0, skipped = 0, removed = 0, index = 0;
	QSet<QString> foundPaths;
	ScanChangeList newFiles;
	ScanChangeList removedFiles;

	// Drops the library row of a file that's no longer on disk (shared by every prune pass).
	auto removeRow = [&](const FileRecord& dbFile) {
		const StreamRecord videoStream = firstVideoStream(db.streamsForFile(dbFile.id));
		db.deleteFile(dbFile.id);
		emit fileRemoved(dbFile.id);
		removedFiles << ScanChangeEntry{ dbFile.id, dbFile.path, dbFile.sizeBytes,
		                                dbFile.mediaType, videoStream, dbFile.edition };
		++removed;
	};

	QElapsedTimer progressTimer;
	progressTimer.start();

	// Progress is throttled to at most one signal per 100 ms so the main thread
	// isn't flooded with cross-thread events on large libraries.

	// Files living directly inside these folder names are skipped — they are bonus
	// content sub-folders, not independent library items.
	static const QStringList kExtrasFolders = {
	    "extras", "featurettes", "behind the scenes", "deleted scenes",
	    "interviews", "scenes", "trailers", "shorts", "specials", "sample"
	};

	// Scans one candidate video file: skips it unchanged if the DB copy still matches
	// mtime/size, otherwise (re-)runs ffprobe and (up)inserts it. Shared by the full
	// walk and the quick-scan walk below.
	auto processCandidate = [&](const QString& path) {
		const QFileInfo fi(path);
		foundPaths.insert(path);
		++index;
		if (progressTimer.elapsed() >= 100) {
			emit progress(index, 0, fi.fileName());
			progressTimer.restart();
		}

		auto existing = db.fileByPath(path);
		if (existing.has_value()) {
			// Ignored files stay in the library DB (foundPaths already recorded this
			// path, so a full scan won't prune the row) but are not probed, not
			// refreshed, and not handed to the poster/subtitle/scene-NFO queues.
			// A later unignore picks up mtime/size changes on the next scan.
			if (existing->ignored) {
				++skipped;
				return;
			}
			const qint64 curMtime = fi.lastModified().toMSecsSinceEpoch();
			const qint64 curSize  = fi.size();
			if (existing->mtimeMs == curMtime && existing->sizeBytes == curSize) {
				++skipped;
				// Backfilling edition for files that predate edition detection is
				// EditionBackfillWorker's job (driven by the edition_checked flag, so
				// it covers the whole library exactly once regardless of whether/when
				// each file gets rescanned) — not repeated here on every skip.
				const bool streamsChanged = refreshSidecarStreamsIfChanged(db, existing->id, path, m_detectSubtitleLanguage);
				// The video itself is untouched, but an .nfo can be dropped into the
				// folder well after the fact — checked here too (not just below in the
				// changed-file branch) so it's picked up on the very next scan instead
				// of requiring the file to be removed and re-added. nullopt (the .nfo
				// exists but couldn't be read this pass — locked, or a network hiccup
				// on a NAS-hosted library) leaves the existing DB value untouched
				// rather than risking a flaky read clearing a badge that was correct a
				// moment ago. A confirmed false (.nfo genuinely gone, or no longer
				// qualifies) clears the cached text along with the flag — updateSceneNfo
				// ignores the text argument whenever hasArt is false.
				//
				// Written on every confirmed result, not just when the flag changes —
				// the flag can already be correct (true→true) while the text column is
				// still empty (e.g. the very first scan after this cache was added), and
				// gating on "changed" would leave it empty forever since the flag never
				// flips again to re-trigger the write.
				const auto scan            = NfoParser::scanSceneNfo(path);
				const bool sceneNfo        = scan.hasArt.value_or(existing->hasSceneNfo);
				const bool sceneNfoChanged = scan.hasArt.has_value() && sceneNfo != existing->hasSceneNfo;
				if (scan.hasArt.has_value()) db.updateSceneNfo(existing->id, sceneNfo, scan.text);
				if (streamsChanged || sceneNfoChanged) {
					FileRecord refreshed = *existing;
					refreshed.hasSceneNfo = sceneNfo;
					emit fileProcessed(refreshed, db.streamsForFile(existing->id));
				}
				// Enqueue even for unchanged files so PosterManager can backfill
				// any missing display_title or rating without re-running ffprobe.
				emit posterEnqueueRequested(existing->id);
				emit subtitleEnqueueRequested(existing->id);
				emit sceneNfoEnqueueRequested(existing->id);
				return;
			}
		}

		const bool existed = existing.has_value();

		const auto result = scanner.scanFile(path, scanRunId);
		if (!result.success) {
			qWarning() << "ScanWorker: scan failed for" << path << "—" << result.errorMessage;
			++failed;
			return;
		}

		const auto fileId = db.upsertFile(result.file);
		if (!fileId) {
			qWarning() << "ScanWorker: DB upsert failed for" << path;
			++failed;
			return;
		}

		// Combine container streams with any sidecar subtitle files found alongside
		const auto sidecars  = scanSidecarSubtitles(path, nextSidecarStreamIndex(result.streams), m_detectSubtitleLanguage);
		auto allStreams       = result.streams;
		allStreams.append(sidecars);
		if (!db.insertStreams(*fileId, allStreams)) {
			// Rare, but if it happens the file row exists with no streams — the card
			// looks right this session (fileProcessed below carries the in-memory
			// data) yet comes back empty after restart. One immediate retry covers
			// transient contention from concurrent scan/poster/subtitle writers.
			qWarning() << "ScanWorker: insertStreams failed for" << path << "— retrying once";
			if (!db.insertStreams(*fileId, allStreams))
				qCritical() << "ScanWorker: insertStreams failed twice for" << path
				            << "— tracks will be missing until the next rescan";
		}

		// Like media_type, edition is heuristically filled once and never re-touched
		// afterward, so a manual correction (once that UI exists) survives — only
		// (re-)detect when the DB's current value is still blank, whether this file
		// is brand new or an existing one whose content just changed. Written via
		// updateEdition() even when nothing was detected, since that call also marks
		// the file as edition_checked so EditionBackfillWorker doesn't redo this.
		// Tracked in a local rather than left on result.file (ffprobe's own output
		// never carries edition at all) so both the ScanChangeEntry below and the
		// fileProcessed emit further down can carry the real value straight to the
		// live UI — without this, a freshly scanned or freshly re-detected file
		// shows no edition badge/column until the app is restarted and reloads the
		// row from the DB.
		QString editionValue = existing ? existing->edition : QString();
		if (!existing || existing->edition.isEmpty()) {
			editionValue = EditionDetector::detect(result.file, m_editionTokens);
			db.updateEdition(*fileId, editionValue);
		}

		if (existed) {
			++updated;
			// File changed on disk — any pending remux job was built against the old
			// stream layout and would cause a track-mismatch error if run now.
			db.deletePendingJobsForFile(*fileId);
		} else {
			++added;
			newFiles << ScanChangeEntry{ *fileId, path, result.file.sizeBytes,
			                             result.file.mediaType, firstVideoStream(allStreams),
			                             editionValue };
		}

		// Resolve IMDb ID: embedded container tag takes priority, then .nfo sidecar.
		// Store immediately so the poster worker can begin TMDB lookup without delay.
		const QString imdbId = result.file.embeddedImdbId.isEmpty()
		    ? NfoParser::readImdbId(path)
		    : result.file.embeddedImdbId;
		if (!imdbId.isEmpty()) {
			db.updateImdbId(*fileId, imdbId);
			emit imdbIdFound(*fileId, imdbId);
		}

		// Re-checked every scan, unlike edition above — an NFO can be dropped into
		// the folder well after the file itself was first scanned, and there's no
		// user override here to protect against overwriting. nullopt (couldn't
		// read the .nfo this pass — see scanSceneNfo) falls back to whatever
		// was already on record rather than clobbering a confirmed true with a
		// transient failure; for a brand-new file there's nothing to fall back
		// to, so it just starts out false and gets picked up next scan. The DB
		// write itself is also skipped on nullopt — scan.text is empty in that
		// case, and writing it through would silently blank out a previously-
		// cached good copy even though sceneNfo's fallback kept the flag correct.
		const auto scan = NfoParser::scanSceneNfo(path);
		const bool sceneNfo = scan.hasArt.value_or(existing ? existing->hasSceneNfo : false);
		if (scan.hasArt.has_value() || !existing)
			db.updateSceneNfo(*fileId, sceneNfo, scan.text);

		// Emit the data we already have in memory — no DB round-trip needed on the UI side.
		FileRecord fileWithId = result.file;
		fileWithId.id          = *fileId;
		fileWithId.edition     = editionValue;
		fileWithId.hasSceneNfo = sceneNfo;
		emit fileProcessed(fileWithId, allStreams);

		// Kick off poster lookup in parallel with the next FFprobe call.
		emit posterEnqueueRequested(*fileId);
		emit subtitleEnqueueRequested(*fileId);
		emit sceneNfoEnqueueRequested(*fileId);
	};

	if (m_quickScan) {
		// Skip any folder that already contains at least one known file entirely —
		// don't even list its contents. Only folders with no known files (i.e. newly
		// added movies) get walked, which is what makes this fast: no per-file mtime/
		// size round-trips across the existing library, just directory listings down
		// to the first already-known folder in each branch.
		//
		// Exception: a known folder whose own mtime has moved past its recorded
		// baseline (dir_scan_state, refreshed at the end of every scan and
		// immediately after MediaCurator itself writes a sidecar .nfo/.srt into a
		// folder — see DatabaseManager::touchDirBaseline()) gets walked anyway —
		// that signals a directory-entry change (a file added, removed, or
		// renamed) since the baseline was last set, e.g. a file replaced under a
		// different filename. This is still just one stat() per known folder
		// (already paid for by the parent's own directory listing, not an extra
		// one), so the fast path — the overwhelming majority of known folders,
		// unchanged — is untouched. It does NOT catch a same-filename in-place
		// content overwrite — NTFS generally doesn't bump a directory's own mtime
		// for that, only for filename/entry changes — that narrower case needs a
		// real per-file mtime check and is a known limitation, not something
		// this covers. A folder with no baseline yet (first quick scan after
		// upgrading to this feature) is conservatively treated as changed, once,
		// to establish one.
		const QHash<QString, qint64> knownDirBaseline = db.allDirBaselineMtimes();
		const auto knownFiles = db.filesUnderPath(m_rootPath);
		QSet<QString> knownDirs;
		for (const auto& f : knownFiles)
			knownDirs.insert(QFileInfo(f.path).absolutePath());

		// Already-known files are never touched by the walk below, so backfill
		// managers here for files that may still need work under this root.
		{
			const QList<qint64> needingPosters = db.fileIdsNeedingPosters();
			const QSet<qint64> needsPoster(needingPosters.begin(), needingPosters.end());
			const QHash<qint64, QString> imdbIds = db.allKnownImdbIds();
			QList<qint64> posterIds, subtitleIds;
			posterIds.reserve(knownFiles.size());
			subtitleIds.reserve(knownFiles.size());
			for (const auto& f : knownFiles) {
				if (f.ignored) continue;
				if (needsPoster.contains(f.id))
					posterIds << f.id;
				if (!imdbIds.value(f.id).isEmpty())
					subtitleIds << f.id;
			}
			if (!posterIds.isEmpty())
				emit posterEnqueueBatchRequested(posterIds);
			if (!subtitleIds.isEmpty())
				emit subtitleEnqueueBatchRequested(subtitleIds);
			// Same id list as subtitles (files with a known IMDb id) — eligibility
			// (no local scene NFO already, cooldown) is filtered downstream in
			// SceneNfoManager, same as subtitle coverage is filtered in SubtitleManager.
			if (!subtitleIds.isEmpty())
				emit sceneNfoEnqueueBatchRequested(subtitleIds);
		}

		QSet<QString> visitedDirs;
		QSet<QString> changedKnownDirs;   // known dirs re-walked this run — see prune below
		// dirKey(folder) -> dirKey of each subfolder its listing contained this run —
		// see the vanished-folder prune below.
		QHash<QString, QSet<QString>> listedSubdirs;
		const auto dirFilters = QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks;
		std::function<void(const QString&)> walkNewFolders = [&](const QString& dir) {
			if (m_cancelled.loadRelaxed()) return;
			const QString normDir = QDir::cleanPath(dir);
			if (visitedDirs.contains(normDir)) return;
			visitedDirs.insert(normDir);
			DriveActivityMonitor::touch(storageGroup, QStringLiteral("Quick scan: listing new/changed folder"), normDir);
			const QFileInfoList entries = QDir(normDir).entryInfoList(dirFilters);
			// An empty listing only counts if the folder still exists — a failed
			// read (e.g. the NAS dropping mid-walk) lists empty too.
			if (!entries.isEmpty() || QDir(normDir).exists()) {
				QSet<QString> subdirs;
				for (const QFileInfo& fi : entries) {
					if (fi.isDir())
						subdirs.insert(dirKey(fi.absoluteFilePath()));
				}
				listedSubdirs.insert(dirKey(normDir), subdirs);
			}
			for (const QFileInfo& fi : entries) {
				if (m_cancelled.loadRelaxed()) return;
				if (fi.isDir()) {
					const QString subDir = fi.absoluteFilePath();
					if (knownDirs.contains(subDir)) {
						const auto baselineIt = knownDirBaseline.constFind(QDir::cleanPath(subDir));
						const bool hasBaseline = baselineIt != knownDirBaseline.constEnd();
						if (hasBaseline && fi.lastModified().toMSecsSinceEpoch() <= *baselineIt)
							continue;   // unchanged since baseline — fast path, skip entirely
						changedKnownDirs.insert(QDir::cleanPath(subDir));
					}
					walkNewFolders(subDir);
				} else if (exts.contains(fi.suffix().toLower())
				           && !kExtrasFolders.contains(fi.dir().dirName().toLower())) {
					processCandidate(fi.absoluteFilePath());
				}
			}
		};
		walkNewFolders(m_rootPath);

		// A changed known folder may have lost a file (e.g. replaced under a new
		// filename) — prune stale DB rows for files directly inside it that weren't
		// found this walk. Scoped to direct children only, not the whole subtree:
		// an unchanged nested subfolder was deliberately not re-walked above (its
		// mtime didn't move), so its files must not be treated as "missing" just
		// because this run never visited it.
		// Both loops must be skipped on cancel (same guard as the full-scan prune
		// below): a partially-walked folder's unvisited files aren't in foundPaths,
		// so pruning would delete rows for files still on disk — and re-stamping
		// the baseline would then hide the folder from every future quick scan.
		if (!m_cancelled.loadRelaxed()) {
			for (const QString& dir : changedKnownDirs) {
				for (const auto& dbFile : db.filesUnderPath(dir)) {
					if (QDir::cleanPath(QFileInfo(dbFile.path).absolutePath()) != dir) continue;
					if (foundPaths.contains(dbFile.path)) continue;
					removeRow(dbFile);
				}
			}

			// A known folder deleted (or renamed) outside the app never shows up in
			// any listing, so neither the walk nor the prune above reaches it — its
			// rows, and anything queued against them (e.g. the Dolby Vision recheck
			// at startup), used to linger until a full scan. Removing a folder bumps
			// its parent's mtime, so the parent was re-listed this run: a known folder
			// missing from its nearest listed ancestor's listing is gone. Each such
			// (rare) candidate is confirmed with one stat() before pruning, since the
			// listing leaves out symlinks.
			const QString rootKey = dirKey(m_rootPath);
			for (const QString& dir : knownDirs) {
				const QString key = dirKey(dir);
				QString child = key;
				bool missing = false;
				while (child.size() > rootKey.size()) {
					const QString parent = parentDirKey(child);
					if (parent.isEmpty() || parent == child) break;
					const auto it = listedSubdirs.constFind(parent);
					if (it != listedSubdirs.constEnd()) {
						missing = !it->contains(child);
						break;
					}
					child = parent;
				}
				if (!missing || QFileInfo::exists(dir)) continue;
				for (const auto& dbFile : db.filesUnderPath(dir)) {
					if (dirKey(QFileInfo(dbFile.path).absolutePath()) == key)
						removeRow(dbFile);
				}
			}

			// Re-stamp the baseline for every folder actually listed this run (both
			// newly-discovered and re-walked-because-changed) to its current mtime, so
			// the next quick scan's comparison starts from a fresh, accurate point.
			// Folders that stayed on the fast (skip-without-listing) path never had
			// their baseline invalidated, so they're deliberately left untouched here.
			for (const QString& dir : visitedDirs)
				db.touchDirBaseline(dir);
		}
	} else {
		// Discover and scan in a single pass — no pre-collection phase.
		// FollowSymlinks is intentionally omitted to avoid infinite loops on cyclic junctions.
		QDirIterator it(m_rootPath, QDirIterator::Subdirectories);
		while (it.hasNext()) {
			const QString path = it.next();
			if (m_cancelled.loadRelaxed()) break;
			DriveActivityMonitor::touch(storageGroup, QStringLiteral("Full scan: walking folders"), path);

			const QFileInfo fi(path);
			if (!fi.isFile()) continue;
			if (!exts.contains(fi.suffix().toLower())) continue;

			// Skip files that live directly inside a known extras sub-folder.
			if (kExtrasFolders.contains(fi.dir().dirName().toLower())) continue;

			processCandidate(path);
		}
	}

	// Prune DB entries for files that no longer exist under this root.
	// Only run on a complete, non-quick scan: quick scans deliberately skip
	// unchanged known folders, so anything not in foundPaths there would be wrongly
	// treated as deleted. (Changed known folders were already scoped-pruned above.)
	if (!m_cancelled.loadRelaxed() && !m_quickScan) {
		const auto dbFiles = db.filesUnderPath(m_rootPath);
		for (const auto& dbFile : dbFiles) {
			if (!foundPaths.contains(dbFile.path))
				removeRow(dbFile);
		}

		// A full scan visits everything, so it's the definitive moment to
		// (re-)establish Quick Scan's per-folder baselines — including for
		// folders that predate this feature and never had one.
		QSet<QString> scannedDirs;
		for (const QString& p : foundPaths)
			scannedDirs.insert(QFileInfo(p).absolutePath());
		for (const QString& dir : scannedDirs)
			db.touchDirBaseline(dir);
	}

	db.endScanRun(scanRunId, added, updated, removed);
	emit finished(index, added, updated, failed, skipped, removed, newFiles, removedFiles);
}

} // namespace Mc
