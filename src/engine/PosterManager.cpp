#include "engine/PosterManager.h"
#include "core/AppSettings.h"
#include "core/DatabaseManager.h"
#include "core/DriveActivityMonitor.h"
#include "scanner/NfoParser.h"
#include "scanner/ScanWorker.h"
#include "ui/McLanguageFlags.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QUrl>
#include <utility>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QImage>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QScreen>
#include <QSet>
#include <QStandardPaths>
#include <QMutex>
#include <QTextStream>
#include <QThread>
#include <QDebug>
#include <QUrlQuery>
#include <atomic>
#include <climits>

namespace {

// Poster cards render at a fixed 100 logical px wide (McCardDelegate::kPosterW)
// regardless of DPI scaling, so the physical pixels actually needed scale with
// devicePixelRatio() alone — e.g. 300 at 300% scaling. Picks the smallest TMDB
// poster tier within 10% of that (w92 already looks fine at 100% scaling even
// though 92 < 100 — no need to bump every default-DPI user to a bigger download
// over a practically invisible shortfall), falling back to "original" if even
// TMDB's largest poster tier undershoots it.
QString tmdbPosterSizeForDpr(qreal dpr)
{
	constexpr int   kCardPosterWidth = 100;
	constexpr float kTolerance       = 0.9f;
	const int       neededPx         = qRound(kCardPosterWidth * dpr * kTolerance);
	for (const auto& [px, tag] : {std::pair{92, "w92"}, {154, "w154"}, {185, "w185"},
	                               {342, "w342"}, {500, "w500"}, {780, "w780"}}) {
		if (neededPx <= px)
			return QLatin1String(tag);
	}
	return QStringLiteral("original");
}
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
} // namespace

#include <optional>

namespace Mc {

// Consecutive failed-resolve attempts (each spaced out by the retry cooldown) a
// 'no_poster' file gets before processFile() gives up permanently and marks it
// 'unresolvable'. Content that will never get an imdb_id (trailers, behind-the-
// scenes clips under an "Extras" folder, etc.) used to retry forever, re-running
// the folder-scan path below every time the cooldown lapsed.
static constexpr int kMaxPosterResolveAttempts = 2;

// Verify cached poster/fanart files still exist; reset DB rows for missing files.
static void resetMissingPosterMediaInDb()
{
	{
		const QHash<qint64, QString> paths = DatabaseManager::instance().allDonePosterPaths();
		QSet<QString> checked;
		for (const QString& path : paths) {
			if (path.isEmpty() || checked.contains(path)) continue;
			checked.insert(path);
			if (!QFile::exists(path))
				DatabaseManager::instance().clearPosterPath(path);
		}
	}
	{
		const QHash<qint64, QString> paths = DatabaseManager::instance().allDoneFanartPaths();
		QSet<QString> checked;
		for (const QString& path : paths) {
			if (path.isEmpty() || checked.contains(path)) continue;
			checked.insert(path);
			if (!QFile::exists(path))
				DatabaseManager::instance().clearFanartPath(path);
		}
	}
}

// ── Original-title preference ─────────────────────────────────────────────────

// UserProfile::understoodLanguages(), in priority order, converted to the
// ISO 639-1 codes TMDB uses. Unmapped/duplicate codes are dropped.
static QStringList iso1Languages(const QStringList& iso6392Codes)
{
	QStringList out;
	for (const QString& code : iso6392Codes) {
		const QString iso1 = McLanguageFlags::toIso1(code);
		if (!iso1.isEmpty() && !out.contains(iso1))
			out << iso1;
	}
	return out;
}

// Mirrors UserProfile::showClearLogos(). Process-wide rather than per-worker so
// PosterWorkQueue::loadPendingFromDb() can see it too.
static std::atomic<bool> s_clearLogosEnabled{false};

// Language order for picking a clear logo — follows the card title's rule: the
// original language first when it's understood (the card shows the original
// title then), then the understood languages in order, then English. Textless
// ("null") logos rank after all of these.
static QStringList logoLanguagePreference(const QString& originalLanguageIso1,
                                          const QStringList& understoodLanguages)
{
	const QStringList preferred = iso1Languages(understoodLanguages);
	QStringList out;
	if (!originalLanguageIso1.isEmpty() && preferred.contains(originalLanguageIso1))
		out << originalLanguageIso1;
	for (const QString& l : preferred)
		if (!out.contains(l)) out << l;
	if (!out.contains(QStringLiteral("en")))
		out << QStringLiteral("en");
	return out;
}

// TMDB logo file paths, best first: language rank, then PNG over SVG, then votes.
static QStringList rankedLogoPaths(const QJsonArray& logos, const QStringList& langs)
{
	struct Cand { QString path; int langRank; bool png; double vote; };
	QList<Cand> cands;
	for (const QJsonValue& v : logos) {
		const QJsonObject o = v.toObject();
		const QString path = o[QStringLiteral("file_path")].toString();
		if (path.isEmpty()) continue;
		const QJsonValue langVal = o[QStringLiteral("iso_639_1")];
		const int idx  = langVal.isNull() ? -1 : langs.indexOf(langVal.toString());
		const int rank = idx >= 0 ? idx : (langVal.isNull() ? langs.size() : INT_MAX);
		if (rank == INT_MAX) continue;   // a language the user didn't ask for
		cands.append({ path, rank, path.endsWith(QLatin1String(".png"), Qt::CaseInsensitive),
		               o[QStringLiteral("vote_average")].toDouble() });
	}
	std::stable_sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
		if (a.langRank != b.langRank) return a.langRank < b.langRank;
		if (a.png != b.png) return a.png;
		return a.vote > b.vote;
	});
	QStringList out;
	for (const Cand& c : cands) out << c.path;
	return out;
}

// True when an already-titled file still needs a TMDB round-trip to show its
// original title: its original language is understood, and the title on record
// isn't known to be the original one.
static bool needsOriginalTitleFetch(const QString& originalLanguage, const QString& originalTitle,
                                    const QString& displayTitle, const QStringList& understoodLanguages)
{
	const QString iso1 = McLanguageFlags::toIso1(originalLanguage);
	const QStringList preferred = iso1Languages(understoodLanguages);
	if (iso1.isEmpty() || !preferred.contains(iso1))
		return false;
	if (!originalTitle.isEmpty())
		return originalTitle != displayTitle;
	// Original title never fetched. An English original with English as the top
	// understood language already shows it (both the unlocalized TMDB title and
	// the language=en one are the original), so skip the bulk of a typical library.
	return !(iso1 == QLatin1String("en") && preferred.first() == QLatin1String("en"));
}

// ── Shared work queue (all poster workers pull from this) ───────────────────────

class PosterWorkQueue : public QObject
{
	Q_OBJECT
public:
	explicit PosterWorkQueue(QObject* parent = nullptr) : QObject(parent) {}

	void enqueueFile(qint64 fileId)
	{
		if (fileId == -1) {
			loadPendingFromDb();
			emit workAvailable();
			return;
		}
		if (fileId <= 0) return;
		{
			QMutexLocker lock(&m_mutex);
			m_queue.removeOne(fileId);
			m_queue.prepend(fileId);
		}
		emit workAvailable();
	}

	void enqueueBatch(const QList<qint64>& fileIds)
	{
		if (fileIds.isEmpty()) return;
		{
			QMutexLocker lock(&m_mutex);
			for (qint64 id : fileIds) {
				if (id > 0 && !m_queue.contains(id))
					m_queue.append(id);
			}
		}
		emit workAvailable();
	}

	void loadPendingFromDb()
	{
		QMutexLocker lock(&m_mutex);
		for (qint64 id : DatabaseManager::instance().fileIdsNeedingPosters(
		         s_clearLogosEnabled.load(std::memory_order_relaxed))) {
			if (!m_queue.contains(id))
				m_queue.append(id);
		}
	}

	[[nodiscard]] std::optional<qint64> takeNext()
	{
		QMutexLocker lock(&m_mutex);
		if (m_queue.isEmpty())
			return std::nullopt;
		return m_queue.takeFirst();
	}

	[[nodiscard]] bool isEmpty() const
	{
		QMutexLocker lock(&m_mutex);
		return m_queue.isEmpty();
	}

	// Drops every id still waiting in the queue (a file already taken by a worker
	// is unaffected — it finishes normally).
	void removeIds(const QSet<qint64>& ids)
	{
		if (ids.isEmpty()) return;
		QMutexLocker lock(&m_mutex);
		for (int i = m_queue.size() - 1; i >= 0; --i)
			if (ids.contains(m_queue[i])) m_queue.removeAt(i);
	}

signals:
	void workAvailable();

private:
	mutable QMutex m_mutex;
	QList<qint64>  m_queue;
};

// ── PosterWorker ──────────────────────────────────────────────────────────────

class PosterWorker : public QObject
{
	Q_OBJECT
public:
	explicit PosterWorker(PosterWorkQueue* queue, const QString& tmdbApiKey,
	                      bool writeNfoFiles, const QStringList& understoodLanguages,
	                      int retryCooldownDays, const QString& posterTmdbSize,
	                      QObject* parent = nullptr)
	    : QObject(parent)
	    , m_queue(queue)
	    , m_tmdbApiKey(tmdbApiKey)
	    , m_writeNfoFiles(writeNfoFiles)
	    , m_understoodLanguages(understoodLanguages)
	    , m_retryCooldownDays(retryCooldownDays)
	    , m_posterTmdbSize(posterTmdbSize)
	{
		const QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
		m_cacheDir  = dataDir + "/posters";
		m_fanartDir = dataDir + "/fanart";
		m_logoDir   = dataDir + "/logos";
		QDir().mkpath(m_cacheDir);
		QDir().mkpath(m_fanartDir);
		QDir().mkpath(m_logoDir);
	}

public slots:
	void startProcessing()
	{
		m_nam = new QNetworkAccessManager(this);
		connect(m_queue, &PosterWorkQueue::workAvailable,
		        this, &PosterWorker::tryProcessNext, Qt::QueuedConnection);
		tryProcessNext();
	}

	void stop()
	{
		m_stopping = true;
		if (m_currentReply) {
			// We're currently nested inside fetchHttp()'s QEventLoop (that's the
			// only place m_currentReply is non-null). abort() synchronously emits
			// finished(), which is connected to that loop's quit() — so it unwinds
			// on its own. tryProcessNext() calls thread()->quit() once control is
			// back on the real event loop; doing it here instead would just quit
			// the nested loop again (QThread::quit()/exit() only affects whichever
			// loop is currently innermost), leaving the real loop running forever
			// — the root cause of the old shutdown race.
			m_currentReply->abort();
			m_currentReply = nullptr;
		} else if (!m_processing) {
			// Idle — not nested inside any loop — safe to quit the real event
			// loop directly.
			QThread::currentThread()->quit();
		}
	}

	void setTmdbApiKey(const QString& key) { m_tmdbApiKey = key; }
	void setWriteNfoFiles(bool enabled) { m_writeNfoFiles = enabled; }
	void setUnderstoodLanguages(QStringList languages) { m_understoodLanguages = std::move(languages); }
	void setRetryCooldownDays(int days) { m_retryCooldownDays = qMax(0, days); }

signals:
	void posterReady(qint64 fileId, QString imagePath);
	void fanartReady(qint64 fileId, QString fanartPath, QImage image);
	void tmdbDataReady(qint64 fileId, QString title, int year, double rating, QString mediaType);
	void imdbIdSaved(qint64 fileId, QString imdbId);
	void tmdbIdSaved(qint64 fileId, int tmdbId);
	// Fired whenever release dates (premiere/digital/physical) are resolved and
	// persisted — lets the UI update without waiting for a restart. Any of the
	// three may be empty (unknown).
	void releaseDatesReady(qint64 fileId, QString premiereDate, QString digitalDate, QString physicalDate);
	// Fired whenever a TMDB trailer (YouTube key) is resolved and persisted.
	void trailerReady(qint64 fileId, QString trailerKey);
	// Fired after a collection lookup; collectionId 0 = not part of a collection.
	void collectionReady(qint64 fileId, int collectionId, QString collectionName);
	// Fired after a clear logo lookup; empty path = TMDB has no usable logo.
	void logoReady(qint64 fileId, QString logoPath);
	// Fired once per file after processFile() returns, regardless of outcome —
	// drives PosterManager's batch-refresh progress tracking.
	void fileProcessed(qint64 fileId);

private slots:
	void tryProcessNext()
	{
		// A reentrant call while m_processing is true means we're nested inside
		// fetchHttp()'s event loop for the file currently being processed (e.g. a
		// workAvailable signal for newly-enqueued work delivered while that nested
		// loop is pumping this thread's queue) — never safe to quit from here.
		if (m_processing)
			return;

		if (m_stopping) {
			QThread::currentThread()->quit();
			return;
		}

		const auto fileId = m_queue->takeNext();
		if (!fileId)
			return;

		m_processing = true;
		processFile(*fileId);
		m_processing = false;
		emit fileProcessed(*fileId);

		if (m_stopping)
			QThread::currentThread()->quit();
		else
			QMetaObject::invokeMethod(this, &PosterWorker::tryProcessNext, Qt::QueuedConnection);
	}

private:
	void processFile(qint64 fileId)
	{
		const auto fileOpt = DatabaseManager::instance().fileById(fileId);
		if (!fileOpt || fileOpt->ignored) return;

		const QString filePath = fileOpt->path;
		const QString baseStem = QFileInfo(filePath).completeBaseName();

		const auto existing = DatabaseManager::instance().posterForFile(fileId);

		// Helper: persist TMDB data from a TmdbInfo result, writing .nfo for durability.
		// Also emits tmdbDataReady so the UI updates immediately without a DB round-trip.
		auto applyTmdbInfo = [&](const TmdbInfo& info, const QString& resolvedImdbId) {
			// Only auto-fill category when unset — never clobber a user override
			// (Set Category menu). Dialog accepts always write via McMainWindow.
			QString appliedMediaType;
			if (!info.mediaType.isEmpty()
			    && info.mediaType != QLatin1String(MediaTypes::Unknown)
			    && (fileOpt->mediaType.isEmpty()
			        || fileOpt->mediaType == QLatin1String(MediaTypes::Unknown))) {
				DatabaseManager::instance().updateMediaType(fileId, info.mediaType);
				appliedMediaType = info.mediaType;
			}
			// Unlike mediaType/displayTitle above, this always overwrites rather than
			// only filling when empty: originalLanguage is near-always already set by
			// OriginalLanguageDetector's scan-time heuristic (first audio track's
			// language, wrong for dubs) by the time this async TMDB fetch completes, so
			// a fill-only rule would never actually correct a wrong value. TMDB's own
			// original_language is the authoritative source here.
			if (!info.originalLanguage.isEmpty()) {
				DatabaseManager::instance().updateFileOriginalLanguage(
				    fileId, McLanguageFlags::iso6392FromIso1(info.originalLanguage));
			}
			if (!info.originalTitle.isEmpty())
				DatabaseManager::instance().updateOriginalTitle(fileId, info.originalTitle);
			// Fill-only, except that an original title in an understood language
			// replaces whatever (localized) title is already on record.
			QString shownTitle = fileOpt->displayTitle;
			int     shownYear  = fileOpt->displayYear;
			if (!info.title.isEmpty()
			    && (shownTitle.isEmpty() || (info.titleIsOriginal && shownTitle != info.title))) {
				DatabaseManager::instance().updateDisplayTitle(fileId, info.title, info.year);
				shownTitle = info.title;
				shownYear  = info.year;
			}
			if (!info.title.isEmpty() || !appliedMediaType.isEmpty()) {
				emit tmdbDataReady(fileId, info.title.isEmpty() ? QString() : shownTitle,
				                   shownYear, info.voteAverage, appliedMediaType);
			}
			// Write .nfo so imdbId (plus whatever TMDB metadata we have) survives
			// future DB deletions — opt-in, and only if MediaCurator hasn't already
			// written one for this file (nfo_written in poster_cache). This used to
			// check QFile::exists() on the file's own folder instead, which meant a
			// NAS stat for every already-"done" file on every single launch; the DB
			// flag makes that a pure in-memory check from here on. A .nfo deleted
			// out from under us stays un-rewritten until the user forces a re-save
			// via the Identify Movie dialog, which writes unconditionally.
			// TV still gets a movie-style NFO for now (IMDb/title tags); full tvshow
			// NFO support can land later.
			if (m_writeNfoFiles && !resolvedImdbId.isEmpty()
			    && !(existing && existing->nfoWritten)) {
				NfoMovieMeta meta;
				meta.tmdbId        = info.tmdbId;
				meta.title         = info.title;
				meta.originalTitle = info.originalTitle;
				meta.year          = info.year;
				meta.premiered     = info.releaseDate;
				meta.voteAverage   = info.voteAverage;
				meta.voteCount     = info.voteCount;
				NfoParser::writeMovieNfo(filePath, resolvedImdbId, meta);
				DatabaseManager::instance().markNfoWritten(fileId);
			}
			// Newly-discovered imdbId (title-search recovery) needs to reach the live
			// UI models too -- upsertPosterRecord() alone only updates the DB.
			if (!resolvedImdbId.isEmpty())
				emit imdbIdSaved(fileId, resolvedImdbId);
			// tmdbId isn't always set on the PosterRecord the caller upserts (several
			// branches only touch rating/title), so persist it here unconditionally
			// instead of relying on that upsert to carry it.
			if (info.tmdbId > 0) {
				DatabaseManager::instance().updateTmdbId(fileId, info.tmdbId);
				emit tmdbIdSaved(fileId, info.tmdbId);
			}
			// Release dates (premiere/digital/physical) — movies only, one extra
			// TMDB call, skipped once any of the three is already on record for
			// this file (a movie with a genuinely empty date keeps retrying on
			// every launch, same tolerance as the rating/title backfill above).
			if (!info.isTv && info.tmdbId > 0) {
				const bool needsDates = !existing || (existing->premiereDate.isEmpty()
				                                    && existing->digitalDate.isEmpty()
				                                    && existing->physicalDate.isEmpty());
				if (needsDates) {
					const ReleaseDates rd = fetchReleaseDates(info.tmdbId);
					if (!rd.premiereDate.isEmpty() || !rd.digitalDate.isEmpty() || !rd.physicalDate.isEmpty()) {
						DatabaseManager::instance().updateReleaseDates(
						    fileId, rd.premiereDate, rd.digitalDate, rd.physicalDate);
						emit releaseDatesReady(fileId, rd.premiereDate, rd.digitalDate, rd.physicalDate);
					}
				}
			}
			// Trailer (YouTube key) — one extra TMDB call, movies and TV alike,
			// skipped once a trailer is already on record for this file.
			if (info.tmdbId > 0 && (!existing || existing->trailerKey.isEmpty())) {
				const QString trailerKey = fetchTrailerKey(info.tmdbId, info.isTv);
				if (!trailerKey.isEmpty()) {
					DatabaseManager::instance().updateTrailer(fileId, trailerKey);
					emit trailerReady(fileId, trailerKey);
				}
			}
			resolveExtras(fileId, info, resolvedImdbId);
		};

		// Skip files that are already fully done (poster + rating + title).
		// Checked BEFORE the NFO/local-art directory scans below — a fully-cached
		// file needs neither, and those scans are what make this a per-file NAS
		// stat/listing on every launch instead of a cheap DB read.
		if (existing && existing->status == "done"
		    && !existing->imagePath.isEmpty()
		    && QFile::exists(existing->imagePath)) {
			const bool needsRating    = existing->voteAverage <= 0.0;
			const bool needsTitle     = fileOpt->displayTitle.isEmpty()
			    || needsOriginalTitleFetch(fileOpt->originalLanguage,
			                               DatabaseManager::instance().originalTitleForFile(fileId),
			                               fileOpt->displayTitle, m_understoodLanguages);
			const bool needsMediaType = fileOpt->mediaType.isEmpty()
			    || fileOpt->mediaType == QLatin1String(MediaTypes::Unknown);
			const bool needsNfo       = m_writeNfoFiles && !existing->nfoWritten;
			bool needsFanart          = existing->fanartPath.isEmpty()
			                         || !QFile::exists(existing->fanartPath);

			QString imdbId = existing->imdbId;

			// Fast path: fanart file already on disk — no API call needed.
			if (needsFanart && !imdbId.isEmpty()) {
				const QString outPath = m_fanartDir + "/" + imdbId + ".jpg";
				if (QFile::exists(outPath)) {
					PosterRecord pr = *existing;
					pr.fanartPath = outPath;
					DatabaseManager::instance().upsertPosterRecord(pr);
					QImage img(outPath);
					if (!img.isNull() && img.height() > 300) {
						const int y = (img.height() - 300) / 2;
						img = img.copy(0, y, img.width(), 300);
					}
					emit fanartReady(fileId, outPath, img);
					needsFanart = false;
				}
			}

			// Collection / clear logo not yet looked up for the current match.
			const TmdbExtrasState extras = DatabaseManager::instance().tmdbExtrasState(fileId);
			const bool needsExtras = extras.tmdbId <= 0
			    || extras.extrasTmdbId != extras.tmdbId
			    || (s_clearLogosEnabled.load(std::memory_order_relaxed)
			        && extras.logoTmdbId != extras.tmdbId);

			if (!needsRating && !needsTitle && !needsMediaType && !needsNfo && !needsFanart
			    && !needsExtras) return;

			// Something is still missing — only now fall back to the NFO file
			// for an imdbId the DB doesn't already have.
			if (imdbId.isEmpty())
				imdbId = findNfoImdbId(filePath);
			if (imdbId.isEmpty() || m_tmdbApiKey.isEmpty()) return;
			const TmdbInfo info = fetchTmdbInfo(imdbId);
			if (needsRating && info.voteAverage > 0.0) {
				PosterRecord pr = *existing;
				pr.voteAverage = info.voteAverage;
				pr.voteCount   = info.voteCount;
				DatabaseManager::instance().upsertPosterRecord(pr);
			}
			if (needsFanart) {
				const QString outPath = m_fanartDir + "/" + imdbId + ".jpg";
				QByteArray fanartBytes;
				const bool diskHit   = QFile::exists(outPath);
				const bool dlOk      = !diskHit && !info.backdropPath.isEmpty()
				    && downloadImage(
				           QStringLiteral("https://image.tmdb.org/t/p/original%1").arg(info.backdropPath),
				           outPath, &fanartBytes);
				if (diskHit || dlOk) {
					PosterRecord pr = existing ? *existing : PosterRecord{};
					pr.fileId     = fileId;
					pr.fanartPath = outPath;
					DatabaseManager::instance().upsertPosterRecord(pr);
					QImage img;
					if (dlOk && !fanartBytes.isEmpty())
						img.loadFromData(fanartBytes);
					else
						img = QImage(outPath);
					if (!img.isNull() && img.height() > 300) {
						const int y = (img.height() - 300) / 2;
						img = img.copy(0, y, img.width(), 300);
					}
					emit fanartReady(fileId, outPath, img);
				}
			}
			applyTmdbInfo(info, imdbId);
			return;
		}

		// A file TMDB never matched (or that was processed with no API key set)
		// stays 'no_poster' with an empty display_title forever, which keeps it
		// selected by fileIdsNeedingPosters() on every future launch. 0 disables
		// the cooldown (always retry).
		if (existing && existing->status == "no_poster" && m_retryCooldownDays > 0
		    && existing->fetchedAt > 0) {
			// Content that will never resolve (trailers, "Extras" sub-clips, etc.)
			// would otherwise keep cycling through this cooldown forever. Give up
			// for good instead.
			if (existing->attemptCount >= kMaxPosterResolveAttempts) {
				PosterRecord pr = *existing;
				pr.status = "unresolvable";
				DatabaseManager::instance().upsertPosterRecord(pr);
				return;
			}
			const qint64 cooldownMs = qint64(m_retryCooldownDays) * 24 * 60 * 60 * 1000;
			if (QDateTime::currentMSecsSinceEpoch() - existing->fetchedAt < cooldownMs)
				return;
		}

		// The video's own folder (NFO for imdbId, local poster/fanart sidecars) is
		// only ever looked at for a file that has never been attempted before —
		// i.e. one a scan just discovered. Once a PosterRecord exists, every later
		// pass (retry after the no_poster cooldown, rating/title backfill, etc.)
		// stays DB/cache/TMDB only and never re-lists the folder again. Sidecar art
		// added to an existing folder after the fact is rare enough to disregard;
		// re-listing on every retry was what woke sleeping NAS drives on every
		// launch for each still-unresolved file.
		QString imdbId = existing ? existing->imdbId : QString();
		if (!existing) {
			DriveActivityMonitor::touchPath(filePath, QStringLiteral("Poster lookup: reading NFO / local artwork"));
			imdbId = findNfoImdbId(filePath);

			// A "<basename>-poster.<ext>" / "<basename>-fanart.<ext>" file next to
			// the video takes priority over TMDB — seed the cache from it before
			// the disk-cache-reuse checks below run, so they pick it up and skip
			// the network entirely. Fanart caching needs a known imdbId (same
			// requirement the rest of this class already has for fanart).
			const LocalArt localArt = findLocalArt(filePath);
			cacheLocalImage(localArt.posterPath,
			                imdbId.isEmpty() ? (m_cacheDir + "/" + baseStem + ".jpg")
			                                 : (m_cacheDir + "/" + imdbId + ".jpg"));
			if (!imdbId.isEmpty())
				cacheLocalImage(localArt.fanartPath, m_fanartDir + "/" + imdbId + ".jpg");
		}

		PosterRecord rec;
		rec.fileId    = fileId;
		rec.imdbId    = imdbId;
		rec.fetchedAt = QDateTime::currentMSecsSinceEpoch();

		// Reuse a poster already on disk (survives DB deletion).
		// If imdbId is known, look for {imdbId}.jpg; fall back to {baseStem}.jpg.
		const QString byImdb = imdbId.isEmpty() ? QString() : (m_cacheDir + "/" + imdbId + ".jpg");
		const QString byBase = m_cacheDir + "/" + baseStem + ".jpg";
		const QString cached = (!byImdb.isEmpty() && QFile::exists(byImdb)) ? byImdb
		                     : (QFile::exists(byBase) ? byBase : QString());

		if (!cached.isEmpty()) {
			rec.source    = "tmdb";
			rec.status    = "done";
			rec.imagePath = cached;
			if (!m_tmdbApiKey.isEmpty()) {
				if (!imdbId.isEmpty()) {
					const TmdbInfo info = fetchTmdbInfo(imdbId);
					rec.voteAverage = info.voteAverage;
					rec.voteCount   = info.voteCount;
					applyTmdbInfo(info, imdbId);
				} else {
					// Poster named by baseStem — no imdbId known; try title search to recover it.
					const auto [title, yearHint] = bestTitleAndYear(*fileOpt, /*mayListFolder=*/!existing);
					if (!title.isEmpty()) {
						const bool preferTv = pathLooksLikeTv(filePath);
						const TmdbInfo info = fetchTmdbInfoByTitle(title, yearHint, preferTv);
						if (!info.imdbId.isEmpty()) {
							rec.imdbId      = info.imdbId;
							rec.voteAverage = info.voteAverage;
							rec.voteCount   = info.voteCount;
							applyTmdbInfo(info, info.imdbId);
						}
					}
				}
			}
			DatabaseManager::instance().upsertPosterRecord(rec);
			emit posterReady(fileId, cached);

			// Also surface fanart if already on disk — no API call needed.
			if (!rec.imdbId.isEmpty()) {
				const QString fanartOut = m_fanartDir + "/" + rec.imdbId + ".jpg";
				if (QFile::exists(fanartOut)) {
					PosterRecord pr = rec;
					pr.fanartPath = fanartOut;
					DatabaseManager::instance().upsertPosterRecord(pr);
					QImage img(fanartOut);
					if (!img.isNull() && img.height() > 300) {
						const int y = (img.height() - 300) / 2;
						img = img.copy(0, y, img.width(), 300);
					}
					emit fanartReady(fileId, fanartOut, img);
				}
			}
			return;
		}

		// Nothing on disk — need to download.  No API key → drain queue cleanly.
		if (m_tmdbApiKey.isEmpty()) {
			rec.status       = "no_poster";
			rec.attemptCount = (existing ? existing->attemptCount : 0) + 1;
			DatabaseManager::instance().upsertPosterRecord(rec);
			return;
		}

		// Resolve TmdbInfo: by known imdbId, or by title search if we have none.
		TmdbInfo info;
		if (!imdbId.isEmpty()) {
			info = fetchTmdbInfo(imdbId);
		} else {
			const auto [title, yearHint] = bestTitleAndYear(*fileOpt, /*mayListFolder=*/!existing);
			if (!title.isEmpty())
				info = fetchTmdbInfoByTitle(title, yearHint, pathLooksLikeTv(filePath));
			if (!info.imdbId.isEmpty())
				imdbId = info.imdbId;
		}

		QString imagePath;
		if (!imdbId.isEmpty() && !info.posterPath.isEmpty()) {
			const QString outPath = m_cacheDir + "/" + imdbId + ".jpg";
			if (downloadImage(
			        QStringLiteral("https://image.tmdb.org/t/p/%1%2").arg(m_posterTmdbSize, info.posterPath),
			        outPath))
				imagePath = outPath;
		}
		if (!imdbId.isEmpty()) {
			const QString outPath = m_fanartDir + "/" + imdbId + ".jpg";
			QByteArray fanartBytes;
			const bool diskHit = QFile::exists(outPath);
			const bool dlOk    = !diskHit && !info.backdropPath.isEmpty()
			    && downloadImage(
			           QStringLiteral("https://image.tmdb.org/t/p/original%1").arg(info.backdropPath),
			           outPath, &fanartBytes);
			if (diskHit || dlOk) {
				rec.fanartPath = outPath;
				QImage img;
				if (dlOk && !fanartBytes.isEmpty())
					img.loadFromData(fanartBytes);
				else
					img = QImage(outPath);
				if (!img.isNull() && img.height() > 300) {
					const int y = (img.height() - 300) / 2;
					img = img.copy(0, y, img.width(), 300);
				}
				emit fanartReady(fileId, outPath, img);
			}
		}
		rec.imdbId      = imdbId;
		rec.voteAverage = info.voteAverage;
		rec.voteCount   = info.voteCount;
		if (!info.title.isEmpty())
			applyTmdbInfo(info, imdbId);

		if (!imagePath.isEmpty()) {
			rec.source    = "tmdb";
			rec.status    = "done";
			rec.imagePath = imagePath;
			DatabaseManager::instance().upsertPosterRecord(rec);
			emit posterReady(fileId, imagePath);
		} else {
			rec.status       = "no_poster";
			rec.attemptCount = (existing ? existing->attemptCount : 0) + 1;
			DatabaseManager::instance().upsertPosterRecord(rec);
		}
	}

	// ── NFO parsing ───────────────────────────────────────────────────────────

	QString findNfoImdbId(const QString& filePath)
	{
		DriveActivityMonitor::touchPath(filePath, QStringLiteral("Poster lookup: reading NFO"));
		const QDir dir(QFileInfo(filePath).absolutePath());
		const QStringList nfoFiles = dir.entryList({"*.nfo"}, QDir::Files);
		static const QRegularExpression imdbRe(R"(\btt\d{7,8}\b)");

		for (const QString& nfo : nfoFiles) {
			QFile f(dir.filePath(nfo));
			if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) continue;
			const auto match = imdbRe.match(QString::fromUtf8(f.readAll()));
			if (match.hasMatch()) return match.captured(0);
		}
		return {};
	}

	// ── Local poster/fanart sidecar images ───────────────────────────────────

	struct LocalArt {
		QString posterPath;  // e.g. "<video-basename>-poster.<ext>" or "folder.<ext>"
		QString fanartPath;  // e.g. "<video-basename>-fanart.<ext>" or "backdrop.<ext>"
	};

	// Kodi/Plex both recognize the same two local-artwork conventions (Plex's docs
	// explicitly borrow Kodi's): a "<video-basename>-poster.<ext>" / "-fanart.<ext>"
	// form that stays unambiguous even when a folder holds several movies, and a
	// bare generic form ("folder.jpg", "cover.jpg", "backdrop.jpg", ...) meant for
	// a movie that owns its folder outright (single-file/optical-media layout).
	// See https://kodi.wiki/view/Artwork_types and
	// https://support.plex.tv/articles/200220677-local-media-assets-movies/
	//
	// Extensions and generic names are a small fixed vocabulary defined by those
	// two apps, not an open pattern, so plain case-insensitive name comparisons
	// are used rather than a regex.
	static LocalArt findLocalArt(const QString& videoPath)
	{
		const QFileInfo videoFi(videoPath);
		const QString   baseName = videoFi.completeBaseName();
		const QDir      dir(videoFi.absolutePath());

		// jpg/jpeg/png are the formats Qt's bundled plugins can always decode;
		// .tbn is Kodi's legacy thumbnail extension — always a jpg/png underneath,
		// so no separate decoding path is needed, just recognizing the extension.
		static const QStringList imageFilters = {"*.jpg", "*.jpeg", "*.png", "*.tbn"};
		static const QStringList posterNames  = {"poster", "folder", "cover", "movie", "default"};
		static const QStringList fanartNames  = {"fanart", "backdrop", "background", "art"};

		const QFileInfoList entries = dir.entryInfoList(imageFilters, QDir::Files);

		LocalArt result;

		// Pass 1: "<video-basename>-poster/-fanart.<ext>" — safe no matter how many
		// other video files share this folder.
		for (const QFileInfo& fi : entries) {
			const QString stem = fi.completeBaseName();
			if (result.posterPath.isEmpty()
			    && stem.compare(baseName + QLatin1String("-poster"), Qt::CaseInsensitive) == 0)
				result.posterPath = fi.absoluteFilePath();
			else if (result.fanartPath.isEmpty()
			    && stem.compare(baseName + QLatin1String("-fanart"), Qt::CaseInsensitive) == 0)
				result.fanartPath = fi.absoluteFilePath();
		}
		if (!result.posterPath.isEmpty() && !result.fanartPath.isEmpty())
			return result;

		// Pass 2: bare generic names. Only trustworthy when this video is the only
		// one in the folder — otherwise "folder.jpg" would be claimed by whichever
		// movie happens to be scanned first.
		static const QStringList videoFilters = [] {
			QStringList f;
			for (const QString& ext : ScanWorker::videoExtensions())
				f << (QLatin1String("*.") + ext);
			return f;
		}();
		if (dir.entryList(videoFilters, QDir::Files).size() == 1) {
			for (const QFileInfo& fi : entries) {
				const QString stem = fi.completeBaseName().toLower();
				if (result.posterPath.isEmpty() && posterNames.contains(stem))
					result.posterPath = fi.absoluteFilePath();
				else if (result.fanartPath.isEmpty() && fanartNames.contains(stem))
					result.fanartPath = fi.absoluteFilePath();
			}
		}
		return result;
	}

	// Copies a local sidecar image into the poster/fanart cache dir, keyed the same
	// way the rest of this class looks images up, so the existing disk-cache-reuse
	// checks below pick it up transparently and skip TMDB entirely. A no-op if the
	// cache already has a file at that path (nothing to refresh from disk).
	static void cacheLocalImage(const QString& sourcePath, const QString& destPath)
	{
		if (sourcePath.isEmpty() || destPath.isEmpty() || QFile::exists(destPath))
			return;
		DriveActivityMonitor::touchPath(sourcePath, QStringLiteral("Poster lookup: copying local artwork"));
		if (!QFile::copy(sourcePath, destPath))
			qWarning() << "PosterWorker: failed to cache local art" << sourcePath << "->" << destPath;
	}

	// ── TMDB lookup ───────────────────────────────────────────────────────────

	struct TmdbInfo {
		QString posterPath;
		QString backdropPath;  // best backdrop for use as card fanart
		double  voteAverage = 0.0;
		int     voteCount   = 0;
		QString title;          // see applyPreferredTitle(); unlocalized until that runs
		bool    titleIsOriginal = false; // title is originalTitle because its language is understood
		int     year        = 0;
		QString imdbId;     // populated by fetchTmdbInfoByTitle; caller already has it for fetchTmdbInfo
		int     tmdbId        = 0;
		QString originalTitle; // TMDB's original_title / original_name — language-independent
		QString originalLanguage; // TMDB's original_language — ISO 639-1, e.g. "en", "ja"
		QString releaseDate;   // full YYYY-MM-DD, for <premiered>
		QString mediaType;     // MediaTypes::* (movie/tv/documentary)
		bool    isTv        = false; // true → use /tv/* endpoints for localized title / external ids
	};

	// TMDB genre id 99 = Documentary (movies and TV).
	static constexpr int kGenreDocumentary = 99;

	// TMDB /movie/{id}/release_dates result, US region only. type: 1=Premiere,
	// 2=Theatrical (limited), 3=Theatrical, 4=Digital, 5=Physical, 6=TV.
	struct ReleaseDates {
		QString premiereDate;  // best theatrical date: type 3, else 2, else 1
		QString digitalDate;   // type 4
		QString physicalDate;  // type 5
	};

	// TV has no equivalent endpoint, so this is only ever called for movies.
	ReleaseDates fetchReleaseDates(int tmdbId)
	{
		ReleaseDates out;
		QByteArray data;
		if (!fetchHttp(QUrl(QStringLiteral(
		        "https://api.themoviedb.org/3/movie/%1/release_dates?api_key=%2")
		        .arg(tmdbId).arg(m_tmdbApiKey)), data))
			return out;

		QJsonObject usEntry;
		for (const QJsonValue& v : QJsonDocument::fromJson(data)["results"].toArray()) {
			if (v.toObject()[QStringLiteral("iso_3166_1")].toString() == QLatin1String("US")) {
				usEntry = v.toObject();
				break;
			}
		}
		if (usEntry.isEmpty()) return out;

		QString premiere, theatricalLimited;
		for (const QJsonValue& v : usEntry[QStringLiteral("release_dates")].toArray()) {
			const QJsonObject rd = v.toObject();
			const QString date = rd[QStringLiteral("release_date")].toString().left(10); // strip time-of-day
			if (date.isEmpty()) continue;
			switch (rd[QStringLiteral("type")].toInt()) {
			case 1: if (premiere.isEmpty())          premiere          = date; break;
			case 2: if (theatricalLimited.isEmpty()) theatricalLimited = date; break;
			case 3: if (out.premiereDate.isEmpty())  out.premiereDate  = date; break;
			case 4: if (out.digitalDate.isEmpty())   out.digitalDate   = date; break;
			case 5: if (out.physicalDate.isEmpty())  out.physicalDate  = date; break;
			default: break;
			}
		}
		if (out.premiereDate.isEmpty())
			out.premiereDate = !theatricalLimited.isEmpty() ? theatricalLimited : premiere;
		return out;
	}

	// TMDB /movie|tv/{id}/videos — YouTube key of the best trailer available.
	// Prefers an official Trailer, then any Trailer, then an official Teaser,
	// then any Teaser; returns empty if no YouTube entry matches any of those.
	QString fetchTrailerKey(int tmdbId, bool isTv)
	{
		QByteArray data;
		if (!fetchHttp(QUrl(QStringLiteral("https://api.themoviedb.org/3/%1/%2/videos?api_key=%3")
		        .arg(isTv ? QStringLiteral("tv") : QStringLiteral("movie"))
		        .arg(tmdbId).arg(m_tmdbApiKey)), data))
			return {};

		QString bestTrailer, bestOfficialTrailer, bestTeaser, bestOfficialTeaser;
		for (const QJsonValue& v : QJsonDocument::fromJson(data)["results"].toArray()) {
			const QJsonObject o = v.toObject();
			if (o[QStringLiteral("site")].toString() != QLatin1String("YouTube")) continue;
			const QString key = o[QStringLiteral("key")].toString();
			if (key.isEmpty()) continue;
			const QString type = o[QStringLiteral("type")].toString();
			const bool official = o[QStringLiteral("official")].toBool();
			if (type == QLatin1String("Trailer")) {
				if (official && bestOfficialTrailer.isEmpty()) bestOfficialTrailer = key;
				else if (bestTrailer.isEmpty())                bestTrailer         = key;
			} else if (type == QLatin1String("Teaser")) {
				if (official && bestOfficialTeaser.isEmpty()) bestOfficialTeaser = key;
				else if (bestTeaser.isEmpty())                bestTeaser         = key;
			}
		}
		if (!bestOfficialTrailer.isEmpty()) return bestOfficialTrailer;
		if (!bestTrailer.isEmpty())         return bestTrailer;
		if (!bestOfficialTeaser.isEmpty())  return bestOfficialTeaser;
		return bestTeaser;
	}

	static bool jsonHasGenre(const QJsonObject& obj, int genreId)
	{
		for (const QJsonValue& v : obj[QStringLiteral("genre_ids")].toArray()) {
			if (v.toInt() == genreId)
				return true;
		}
		// /movie/{id} and /tv/{id} return genres as [{id,name}, ...] not genre_ids
		for (const QJsonValue& v : obj[QStringLiteral("genres")].toArray()) {
			if (v.toObject()[QStringLiteral("id")].toInt() == genreId)
				return true;
		}
		return false;
	}

	// Picks the title to show: the original title when the movie's original
	// language is one the user understands, otherwise the localized title for the
	// top resolvable understood language, otherwise TMDB's unlocalized one.
	void applyPreferredTitle(TmdbInfo& info)
	{
		const QStringList preferred = iso1Languages(m_understoodLanguages);
		if (!info.originalTitle.isEmpty() && preferred.contains(info.originalLanguage)) {
			info.title           = info.originalTitle;
			info.titleIsOriginal = true;
			return;
		}
		const QString localizedTitle = fetchLocalizedTitle(info.tmdbId, info.isTv, preferred);
		if (!localizedTitle.isEmpty())
			info.title = localizedTitle;
	}

	static TmdbInfo tmdbInfoFromMovieJson(const QJsonObject& obj, const QString& imdbId)
	{
		const QString releaseDate = obj[QStringLiteral("release_date")].toString();
		const int year = releaseDate.left(4).toInt();
		TmdbInfo info;
		info.posterPath    = obj[QStringLiteral("poster_path")].toString();
		info.backdropPath  = obj[QStringLiteral("backdrop_path")].toString();
		info.voteAverage   = obj[QStringLiteral("vote_average")].toDouble();
		info.voteCount     = obj[QStringLiteral("vote_count")].toInt();
		info.title         = obj[QStringLiteral("title")].toString();
		info.year          = year;
		info.imdbId        = imdbId;
		info.tmdbId        = obj[QStringLiteral("id")].toInt();
		info.originalTitle = obj[QStringLiteral("original_title")].toString();
		info.originalLanguage = obj[QStringLiteral("original_language")].toString();
		info.releaseDate   = releaseDate;
		info.isTv          = false;
		info.mediaType     = MediaTypes::classify(
		    QStringLiteral("movie"), jsonHasGenre(obj, kGenreDocumentary));
		return info;
	}

	static TmdbInfo tmdbInfoFromTvJson(const QJsonObject& obj, const QString& imdbId)
	{
		// TV uses name / original_name / first_air_date instead of title / release_date.
		const QString airDate = obj[QStringLiteral("first_air_date")].toString();
		const int year = airDate.left(4).toInt();
		TmdbInfo info;
		info.posterPath    = obj[QStringLiteral("poster_path")].toString();
		info.backdropPath  = obj[QStringLiteral("backdrop_path")].toString();
		info.voteAverage   = obj[QStringLiteral("vote_average")].toDouble();
		info.voteCount     = obj[QStringLiteral("vote_count")].toInt();
		info.title         = obj[QStringLiteral("name")].toString();
		info.year          = year;
		info.imdbId        = imdbId;
		info.tmdbId        = obj[QStringLiteral("id")].toInt();
		info.originalTitle = obj[QStringLiteral("original_name")].toString();
		info.originalLanguage = obj[QStringLiteral("original_language")].toString();
		info.releaseDate   = airDate;
		info.isTv          = true;
		info.mediaType     = MediaTypes::classify(
		    QStringLiteral("tv"), jsonHasGenre(obj, kGenreDocumentary));
		return info;
	}

	// Localized title lookup, kept separate from art/rating/id resolution so a
	// language-tagged request can never cost us the poster (TMDB returns NULL
	// image paths when no language-tagged art exists).
	QString fetchLocalizedTitle(int tmdbId, bool isTv, const QStringList& langs)
	{
		const QString kind = isTv ? QStringLiteral("tv") : QStringLiteral("movie");
		const QString titleKey = isTv ? QStringLiteral("name") : QStringLiteral("title");
		for (const QString& lang : langs) {
			QByteArray data;
			if (!fetchHttp(QUrl(QStringLiteral(
			        "https://api.themoviedb.org/3/%1/%2?api_key=%3&language=%4")
			        .arg(kind).arg(tmdbId).arg(m_tmdbApiKey, lang)), data))
				continue;
			const QString localizedTitle =
			    QJsonDocument::fromJson(data).object()[titleKey].toString();
			if (!localizedTitle.isEmpty())
				return localizedTitle;
		}
		return {};
	}

	// Look up by known IMDb ID — checks movie_results then tv_results.
	TmdbInfo fetchTmdbInfo(const QString& imdbId)
	{
		const QUrl url(QStringLiteral(
		    "https://api.themoviedb.org/3/find/%1?external_source=imdb_id&api_key=%2")
		    .arg(imdbId, m_tmdbApiKey));

		QByteArray data;
		if (!fetchHttp(url, data)) return {};

		const QJsonObject root = QJsonDocument::fromJson(data).object();
		const QJsonArray movies = root[QStringLiteral("movie_results")].toArray();
		const QJsonArray tvs    = root[QStringLiteral("tv_results")].toArray();

		TmdbInfo info;
		if (!movies.isEmpty())
			info = tmdbInfoFromMovieJson(movies.first().toObject(), imdbId);
		else if (!tvs.isEmpty())
			info = tmdbInfoFromTvJson(tvs.first().toObject(), imdbId);
		else
			return {};

		applyPreferredTitle(info);
		return info;
	}

	// Search TMDB by title (movies and/or TV). preferTv flips which endpoint is
	// tried first — used when path heuristics suggest a series (S01E02, Season, …).
	TmdbInfo fetchTmdbInfoByTitle(const QString& title, int yearHint = 0, bool preferTv = false)
	{
		auto tryMovieSearch = [&](int year) -> TmdbInfo {
			const QByteArray encoded = QUrl::toPercentEncoding(title);
			QString urlStr = QStringLiteral(
			    "https://api.themoviedb.org/3/search/movie?query=%1&api_key=%2")
			    .arg(QString::fromLatin1(encoded), m_tmdbApiKey);
			if (year > 0)
				urlStr += QStringLiteral("&year=%1").arg(year);

			QByteArray data;
			if (!fetchHttp(QUrl(urlStr), data)) return {};

			const QJsonArray results = QJsonDocument::fromJson(data)["results"].toArray();
			if (results.isEmpty()) return {};

			QJsonObject obj;
			if (year > 0) {
				for (const QJsonValue& v : results) {
					const int ry = v.toObject()["release_date"].toString().left(4).toInt();
					if (ry == year) { obj = v.toObject(); break; }
				}
			}
			if (obj.isEmpty())
				obj = results.first().toObject();

			const int tmdbId = obj["id"].toInt();
			QString imdbId;
			{
				QByteArray extData;
				if (fetchHttp(QUrl(QStringLiteral(
				        "https://api.themoviedb.org/3/movie/%1/external_ids?api_key=%2")
				        .arg(tmdbId).arg(m_tmdbApiKey)), extData))
					imdbId = QJsonDocument::fromJson(extData)["imdb_id"].toString();
			}
			if (imdbId.isEmpty()) return {};
			return tmdbInfoFromMovieJson(obj, imdbId);
		};

		auto tryTvSearch = [&](int year) -> TmdbInfo {
			const QByteArray encoded = QUrl::toPercentEncoding(title);
			QString urlStr = QStringLiteral(
			    "https://api.themoviedb.org/3/search/tv?query=%1&api_key=%2")
			    .arg(QString::fromLatin1(encoded), m_tmdbApiKey);
			if (year > 0)
				urlStr += QStringLiteral("&first_air_date_year=%1").arg(year);

			QByteArray data;
			if (!fetchHttp(QUrl(urlStr), data)) return {};

			const QJsonArray results = QJsonDocument::fromJson(data)["results"].toArray();
			if (results.isEmpty()) return {};

			QJsonObject obj;
			if (year > 0) {
				for (const QJsonValue& v : results) {
					const int ry = v.toObject()["first_air_date"].toString().left(4).toInt();
					if (ry == year) { obj = v.toObject(); break; }
				}
			}
			if (obj.isEmpty())
				obj = results.first().toObject();

			const int tmdbId = obj["id"].toInt();
			QString imdbId;
			{
				QByteArray extData;
				if (fetchHttp(QUrl(QStringLiteral(
				        "https://api.themoviedb.org/3/tv/%1/external_ids?api_key=%2")
				        .arg(tmdbId).arg(m_tmdbApiKey)), extData))
					imdbId = QJsonDocument::fromJson(extData)["imdb_id"].toString();
			}
			if (imdbId.isEmpty()) return {};
			return tmdbInfoFromTvJson(obj, imdbId);
		};

		auto runPrimary = [&](bool tv) -> TmdbInfo {
			TmdbInfo info = yearHint > 0
			    ? (tv ? tryTvSearch(yearHint) : tryMovieSearch(yearHint))
			    : TmdbInfo{};
			if (info.imdbId.isEmpty())
				info = tv ? tryTvSearch(0) : tryMovieSearch(0);
			return info;
		};

		TmdbInfo info = runPrimary(preferTv);
		if (info.imdbId.isEmpty())
			info = runPrimary(!preferTv);
		if (info.imdbId.isEmpty())
			return info;

		applyPreferredTitle(info);
		return info;
	}

	// Path/filename heuristics that strongly suggest a TV episode rather than a movie.
	static bool pathLooksLikeTv(const QString& path)
	{
		static const QRegularExpression re(
		    QStringLiteral(R"((?i)(?:[\\/]s\d{1,2}e\d{1,3}\b|s\d{1,2}e\d{1,3}|season[\s._-]?\d{1,2}|episode[\s._-]?\d{1,3}))"));
		return re.match(path).hasMatch();
	}

	// Derive the best human-readable search title and an optional year hint from
	// the file's location and embedded metadata, mirroring the UI's suggestion logic.
	static std::pair<QString, int> bestTitleAndYear(const FileRecord& file, bool mayListFolder)
	{
		auto parseYear = [](const QString& s) -> std::pair<QString, int> {
			static const QRegularExpression yearRe(R"(\b((?:19|20)\d{2})\b)");
			const auto m = yearRe.match(s);
			if (m.hasMatch())
				return { s.left(m.capturedStart()).simplified(), m.captured(1).toInt() };
			return { s.simplified(), 0 };
		};

		static const QStringList kVideoExts{
		    "*.mkv","*.mp4","*.avi","*.m4v","*.mov","*.wmv","*.ts","*.m2ts","*.mpg","*.mpeg"};
		const QDir folder = QFileInfo(file.path).dir();
		int videoCount = 0;
		if (mayListFolder) {
			// First lookup only: a scan just found this file (drive awake) and may not have stored its siblings yet.
			DriveActivityMonitor::touchPath(file.path, QStringLiteral("Poster lookup: listing movie folder for title"));
			videoCount = folder.entryList(kVideoExts, QDir::Files).count();
		} else {
			videoCount = DatabaseManager::instance().fileCountInFolder(folder.path());
		}

		if (videoCount == 1)
			return parseYear(folder.dirName());

		if (!file.containerTitle.isEmpty()) {
			const QString stemmed = QFileInfo(file.path).completeBaseName();
			if (file.containerTitle.compare(stemmed, Qt::CaseInsensitive) != 0)
				return parseYear(file.containerTitle);
		}

		// Filename fallback: replace dots/underscores.
		QString name = QFileInfo(file.filename).completeBaseName();
		name.replace('.', ' ').replace('_', ' ');
		return parseYear(name);
	}

	// ── HTTP helpers ──────────────────────────────────────────────────────────

	bool fetchHttp(const QUrl& url, QByteArray& out)
	{
		// Once shutdown has been requested, don't start further requests — keeps
		// stop() from having to abort a growing chain of them one at a time.
		if (m_stopping) return false;

		QNetworkRequest req(url);
		req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
		                 QNetworkRequest::NoLessSafeRedirectPolicy);
		// Bounds how long a stuck connection (dead route, hung TLS handshake, ...)
		// can block this thread's nested event loop below — without this, a truly
		// wedged request could hold the thread past the shutdown wait in
		// PosterManager::stopWorkerPool(), which used to fall back to
		// QThread::terminate() in that case: forcibly killing a thread mid
		// network I/O, which is what caused the "Cannot send events to objects
		// owned by a different thread" crash on close.
		req.setTransferTimeout(15000);
		m_currentReply = m_nam->get(req);

		QEventLoop loop;
		connect(m_currentReply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
		loop.exec();

		QNetworkReply* reply = m_currentReply;
		m_currentReply = nullptr;
		if (!reply) return false;   // aborted before loop started (extremely unlikely)

		const bool ok = (reply->error() == QNetworkReply::NoError);
		if (ok) out = reply->readAll();
		else if (reply->error() != QNetworkReply::OperationCanceledError)
			qWarning() << "PosterWorker HTTP error:" << reply->errorString() << url;
		reply->deleteLater();
		return ok;
	}

	// ── TMDB collection + clear logo ─────────────────────────────────────────

	// One /movie|tv/{id} call (plus images when a logo is needed) covers both.
	// Skips whatever is already resolved for this tmdb id; a user-picked logo
	// stays until the file is matched to a different movie. A network failure
	// leaves the state untouched so a later pass retries.
	void resolveExtras(qint64 fileId, const TmdbInfo& info, const QString& imdbId)
	{
		if (info.tmdbId <= 0 || m_tmdbApiKey.isEmpty()) return;
		const TmdbExtrasState st = DatabaseManager::instance().tmdbExtrasState(fileId);
		const bool needCollection = st.extrasTmdbId != info.tmdbId;
		const bool needLogo = s_clearLogosEnabled.load(std::memory_order_relaxed)
		                   && st.logoTmdbId != info.tmdbId;
		if (!needCollection && !needLogo) return;

		const QString kind = info.isTv ? QStringLiteral("tv") : QStringLiteral("movie");
		const QStringList langs = logoLanguagePreference(info.originalLanguage, m_understoodLanguages);
		QUrlQuery params;
		params.addQueryItem(QStringLiteral("api_key"), m_tmdbApiKey);
		if (needLogo) {
			params.addQueryItem(QStringLiteral("append_to_response"), QStringLiteral("images"));
			params.addQueryItem(QStringLiteral("include_image_language"),
			                    (langs + QStringList{ QStringLiteral("null") }).join(u','));
		}
		QUrl url(QStringLiteral("https://api.themoviedb.org/3/%1/%2").arg(kind).arg(info.tmdbId));
		url.setQuery(params);
		QByteArray data;
		if (!fetchHttp(url, data)) return;
		const QJsonObject root = QJsonDocument::fromJson(data).object();
		if (root.isEmpty()) return;

		if (needCollection) {
			// TV has no belongs_to_collection — recorded as "no collection".
			const QJsonObject coll = root[QStringLiteral("belongs_to_collection")].toObject();
			const int     collectionId   = coll[QStringLiteral("id")].toInt();
			const QString collectionName = coll[QStringLiteral("name")].toString();
			DatabaseManager::instance().updateCollection(fileId, info.tmdbId, collectionId, collectionName);
			emit collectionReady(fileId, collectionId, collectionName);
		}

		if (needLogo) {
			const QStringList ranked = rankedLogoPaths(
			    root[QStringLiteral("images")].toObject()[QStringLiteral("logos")].toArray(), langs);
			const QString stem = !imdbId.isEmpty()
			    ? imdbId : QStringLiteral("tmdb_%1_%2").arg(kind).arg(info.tmdbId);
			QString saved;
			// A couple of fallbacks — an SVG Qt can't decode just moves on to the next.
			for (int i = 0; i < ranked.size() && i < 3 && saved.isEmpty(); ++i) {
				QByteArray bytes;
				if (!fetchHttp(QUrl(QStringLiteral("https://image.tmdb.org/t/p/w500%1").arg(ranked[i])), bytes))
					return;   // network trouble — retry on a later pass
				// The user may have picked a logo in the dialog while this was in
				// flight — it shares the cache file, so don't write over it.
				const TmdbExtrasState now = DatabaseManager::instance().tmdbExtrasState(fileId);
				if (now.logoUserPicked && now.logoTmdbId == info.tmdbId) return;
				// Named per TMDB image so a different pick never reuses a path the
				// card delegate already has decoded in its cache.
				const QString outPath = m_logoDir + "/" + stem + "_"
				                      + QFileInfo(ranked[i]).completeBaseName() + ".png";
				QImage img;
				if (img.loadFromData(bytes) && img.save(outPath, "PNG"))
					saved = outPath;
			}
			DatabaseManager::instance().updateLogo(fileId, info.tmdbId, saved, false);
			emit logoReady(fileId, saved);
		}
	}

	bool downloadImage(const QString& url, const QString& outputPath,
	                   QByteArray* outBytes = nullptr)
	{
		QByteArray data;
		if (!fetchHttp(QUrl(url), data) || data.isEmpty()) return false;
		QFile f(outputPath);
		if (!f.open(QIODevice::WriteOnly)) return false;
		f.write(data);
		if (outBytes) *outBytes = std::move(data);
		return true;
	}

	PosterWorkQueue*       m_queue        = nullptr;
	QNetworkAccessManager* m_nam          = nullptr;
	QNetworkReply*         m_currentReply = nullptr;
	QString                m_tmdbApiKey;
	bool                   m_writeNfoFiles = false;
	QStringList            m_understoodLanguages;
	int                    m_retryCooldownDays = 7;
	QString                m_posterTmdbSize;   // see tmdbPosterSizeForDpr()
	QString                m_cacheDir;
	QString                m_fanartDir;
	QString                m_logoDir;
	bool                   m_stopping   = false;
	bool                   m_processing = false;
};

// ── PosterManager ─────────────────────────────────────────────────────────────

PosterManager& PosterManager::instance()
{
	static PosterManager s;
	return s;
}

PosterManager::PosterManager(QObject* parent)
	: QObject(parent)
{}

void PosterManager::start(const QString& tmdbApiKey)
{
	if (!m_workers.isEmpty()) return;

	m_tmdbApiKey = tmdbApiKey;
	m_parallelWorkers = qBound(1,
	    AppSettings::instance().value(QStringLiteral("poster/parallelWorkers"), 4).toInt(),
	    12);

	// Fixed for the process's lifetime — card posters aren't resized at runtime,
	// so there's nothing to react to if the display scale changes later.
	const QScreen* screen = QGuiApplication::primaryScreen();
	m_posterTmdbSize = tmdbPosterSizeForDpr(screen ? screen->devicePixelRatio() : 1.0);

	resetMissingPosterMediaInDb();

	m_queue = new PosterWorkQueue(this);

	// Persistent main-thread NAM used for fast direct poster fetches in refresh().
	// connectToHostEncrypted pre-warms the TLS session with image.tmdb.org so the
	// first user-triggered download doesn't pay the Windows TLS handshake cost (~5 s).
	m_nam = new QNetworkAccessManager(this);
	if (!tmdbApiKey.isEmpty())
		m_nam->connectToHostEncrypted(QStringLiteral("image.tmdb.org"));

	startWorkerPool();

	if (!tmdbApiKey.isEmpty())
		m_queue->enqueueFile(-1);
}

void PosterManager::startWorkerPool()
{
	while (m_workers.size() < m_parallelWorkers) {
		auto* thread = new QThread(this);
		auto* worker = new PosterWorker(m_queue, m_tmdbApiKey, m_writeNfoFiles,
		                                m_understoodLanguages, m_retryCooldownDays,
		                                m_posterTmdbSize);
		worker->moveToThread(thread);

		connect(thread, &QThread::started,  worker, &PosterWorker::startProcessing);
		connect(thread, &QThread::finished, worker, &QObject::deleteLater);

		connect(worker, &PosterWorker::posterReady,
		        this,     &PosterManager::posterReady);
		connect(worker, &PosterWorker::fanartReady,
		        this,     &PosterManager::fanartReady);
		connect(worker, &PosterWorker::tmdbDataReady,
		        this,     &PosterManager::tmdbDataReady);
		connect(worker, &PosterWorker::imdbIdSaved,
		        this,     &PosterManager::imdbIdSaved);
		connect(worker, &PosterWorker::tmdbIdSaved,
		        this,     &PosterManager::tmdbIdSaved);
		connect(worker, &PosterWorker::releaseDatesReady,
		        this,     &PosterManager::releaseDatesReady);
		connect(worker, &PosterWorker::trailerReady,
		        this,     &PosterManager::trailerReady);
		connect(worker, &PosterWorker::collectionReady,
		        this,     &PosterManager::collectionReady);
		connect(worker, &PosterWorker::logoReady,
		        this,     &PosterManager::logoReady);
		connect(worker, &PosterWorker::fileProcessed,
		        this, [this](qint64 fileId) {
			if (!m_batchActive || !m_batchIds.remove(fileId)) return;
			++m_batchDone;
			emit batchProgressChanged(m_batchDone, m_batchTotal);
			if (m_batchIds.isEmpty()) {
				m_batchActive = false;
				emit batchFinished(m_batchDone, m_batchTotal, false);
			}
		});

		connect(this, &PosterManager::workerTmdbKeyChanged,
		        worker, &PosterWorker::setTmdbApiKey,
		        Qt::QueuedConnection);
		connect(this, &PosterManager::workerWriteNfoChanged,
		        worker, &PosterWorker::setWriteNfoFiles,
		        Qt::QueuedConnection);
		connect(this, &PosterManager::workerUnderstoodLanguagesChanged,
		        worker, &PosterWorker::setUnderstoodLanguages,
		        Qt::QueuedConnection);
		connect(this, &PosterManager::workerRetryCooldownChanged,
		        worker, &PosterWorker::setRetryCooldownDays,
		        Qt::QueuedConnection);
		connect(this, &PosterManager::workerStop,
		        worker, &PosterWorker::stop,
		        Qt::QueuedConnection);

		m_workers.append({thread, worker});
		thread->start();
	}
}

void PosterManager::stopWorkerPool(bool wait)
{
	if (m_workers.isEmpty()) return;

	logRestartDebug(QStringLiteral("PosterManager::stopWorkerPool: stopping %1 worker(s)")
	                    .arg(m_workers.size()));

	// Ask every worker to stop; each one quits its own thread's event loop once
	// it's confirmed safe to (see PosterWorker::stop()/tryProcessNext()). Do NOT
	// call slot.thread->quit() here — QThread::quit()/exit() only affects
	// whichever event loop is currently innermost for that thread, so calling it
	// from this (unrelated) thread while a worker is mid-network-call would quit
	// its nested fetchHttp() wait instead of the real loop, leaving the real loop
	// running forever. That used to make the wait() below time out and fall back
	// to terminate() — forcibly killing a thread mid network I/O, which crashed
	// with "Cannot send events to objects owned by a different thread".
	emit workerStop();
	int i = 0;
	for (WorkerSlot& slot : m_workers) {
		++i;
		if (!slot.thread) continue;
		QElapsedTimer t; t.start();
		if (wait && !slot.thread->wait(20000)) {
			qWarning() << "PosterManager: worker thread did not stop in time; abandoning it";
			logRestartDebug(QStringLiteral("PosterManager::stopWorkerPool: worker %1 did NOT stop after %2 ms — abandoned, still running")
			                    .arg(i).arg(t.elapsed()));
		} else {
			logRestartDebug(QStringLiteral("PosterManager::stopWorkerPool: worker %1 stopped after %2 ms")
			                    .arg(i).arg(t.elapsed()));
		}
		slot.thread = nullptr;
		slot.worker = nullptr;
	}
	m_workers.clear();
}

void PosterManager::stop()
{
	stopWorkerPool(true);
}

void PosterManager::setParallelWorkers(int count)
{
	count = qBound(1, count, 12);
	if (count == m_parallelWorkers) {
		if (m_workers.isEmpty())
			AppSettings::instance().setValue(QStringLiteral("poster/parallelWorkers"), count);
		return;
	}

	m_parallelWorkers = count;
	AppSettings::instance().setValue(QStringLiteral("poster/parallelWorkers"), count);

	if (m_workers.isEmpty()) return;

	startWorkerPool();

	while (m_workers.size() > m_parallelWorkers) {
		WorkerSlot slot = m_workers.takeLast();
		if (slot.worker)
			QMetaObject::invokeMethod(slot.worker, "stop", Qt::QueuedConnection);
		// slot.thread->quit() deliberately omitted here — see the comment in
		// stopWorkerPool() above the analogous wait() call.
		if (slot.thread && !slot.thread->wait(20000))
			qWarning() << "PosterManager: worker thread did not stop in time; abandoning it";
	}
}

void PosterManager::setTmdbApiKey(const QString& key)
{
	if (key == m_tmdbApiKey) return;
	const bool wasEmpty = m_tmdbApiKey.isEmpty();
	m_tmdbApiKey = key;

	if (wasEmpty && !key.isEmpty())
		DatabaseManager::instance().resetNoPosterRecords();

	emit workerTmdbKeyChanged(key);
	if (!key.isEmpty() && m_queue)
		m_queue->enqueueFile(-1);
	enqueueOriginalTitleBackfill();
}

void PosterManager::setWriteNfoFiles(bool enabled)
{
	if (enabled == m_writeNfoFiles) return;
	m_writeNfoFiles = enabled;
	emit workerWriteNfoChanged(enabled);
}

void PosterManager::setUnderstoodLanguages(const QStringList& languages)
{
	if (languages == m_understoodLanguages) return;
	m_understoodLanguages = languages;
	emit workerUnderstoodLanguagesChanged(languages);
	enqueueOriginalTitleBackfill();
}

void PosterManager::enqueueOriginalTitleBackfill()
{
	if (!m_queue || m_tmdbApiKey.isEmpty() || m_understoodLanguages.isEmpty()) return;
	QList<qint64> ids;
	for (const FileTitleState& s : DatabaseManager::instance().identifiedFileTitleStates()) {
		if (needsOriginalTitleFetch(s.originalLanguage, s.originalTitle, s.displayTitle,
		                            m_understoodLanguages))
			ids << s.fileId;
	}
	m_queue->enqueueBatch(ids);
}

void PosterManager::setClearLogosEnabled(bool enabled)
{
	if (s_clearLogosEnabled.exchange(enabled) == enabled) return;
	// Turning it on: every matched file still lacking a logo lookup is now
	// pending (see fileIdsNeedingPosters(includeLogos)) — reload the queue.
	if (enabled && m_queue && !m_tmdbApiKey.isEmpty())
		m_queue->enqueueFile(-1);
}

void PosterManager::setUserLogo(qint64 fileId, int tmdbId, const QString& imdbId,
                                const QString& logoTmdbPath)
{
	if (tmdbId <= 0 || logoTmdbPath.isEmpty()) return;
	const QString logoDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
	                        + "/logos";
	QDir().mkpath(logoDir);
	const QString stem    = imdbId.isEmpty() ? QStringLiteral("tmdb_%1").arg(tmdbId) : imdbId;
	// Every file of the same movie shares the cached image, so they all get
	// the pick — otherwise a sibling's later auto lookup could overwrite it.
	const auto applyToMovie = [this, fileId, tmdbId](const QString& path) {
		QList<qint64> ids = DatabaseManager::instance().fileIdsForTmdbId(tmdbId);
		if (!ids.contains(fileId)) ids << fileId;
		for (qint64 id : ids) {
			DatabaseManager::instance().updateLogo(id, tmdbId, path, true);
			emit logoReady(id, path);
		}
	};

	// A logo cut out with the extractor arrives as a local file (file:// URL).
	// Read synchronously: the caller's dialog deletes the temp file afterwards.
	if (logoTmdbPath.startsWith(QLatin1String("file:"))) {
		const QImage img(QUrl(logoTmdbPath).toLocalFile());
		if (img.isNull()) return;
		// Content-addressed name: re-extracting gives a new file, so the card's
		// path-keyed pixmap cache can't serve the old image.
		QByteArray png;
		{
			QBuffer buf(&png);
			buf.open(QIODevice::WriteOnly);
			img.save(&buf, "PNG");
		}
		const QString hash = QString::fromLatin1(
			QCryptographicHash::hash(png, QCryptographicHash::Sha1).toHex().left(12));
		const QString outPath = logoDir + "/" + stem + "_extracted_" + hash + ".png";
		QFile out(outPath);
		if (!out.open(QIODevice::WriteOnly) || out.write(png) != png.size()) {
			qWarning() << "PosterManager: couldn't write extracted logo" << outPath;
			return;
		}
		out.close();
		applyToMovie(outPath);
		return;
	}

	if (!m_nam) return;
	// Named per TMDB image — see resolveExtras() for why.
	const QString outPath = logoDir + "/" + stem + "_" + QFileInfo(logoTmdbPath).completeBaseName() + ".png";
	QNetworkRequest req(QUrl(QStringLiteral("https://image.tmdb.org/t/p/w500%1").arg(logoTmdbPath)));
	req.setHeader(QNetworkRequest::UserAgentHeader, "MediaCurator/1.0");
	req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
	                 QNetworkRequest::NoLessSafeRedirectPolicy);
	QNetworkReply* r = m_nam->get(req);
	connect(r, &QNetworkReply::finished, this, [r, outPath, applyToMovie]() {
		r->deleteLater();
		if (r->error() != QNetworkReply::NoError) {
			qWarning() << "PosterManager: logo download failed:" << r->errorString();
			return;
		}
		QImage img;
		if (!img.loadFromData(r->readAll()) || !img.save(outPath, "PNG")) return;
		applyToMovie(outPath);
	});
}

void PosterManager::setRetryCooldownDays(int days)
{
	days = qMax(0, days);
	if (days == m_retryCooldownDays) return;
	m_retryCooldownDays = days;
	emit workerRetryCooldownChanged(days);
}

void PosterManager::enqueue(qint64 fileId)
{
	if (m_queue)
		m_queue->enqueueFile(fileId);
}

void PosterManager::enqueueBatch(const QList<qint64>& fileIds)
{
	if (m_queue)
		m_queue->enqueueBatch(fileIds);
}

void PosterManager::refresh(qint64 fileId, const QString& posterPath,
                             const QByteArray& imageData, const QString& imdbIdHint,
                             double voteAverage, int voteCount,
                             const QString& fanartTmdbPath, int tmdbId)
{
	const auto rec = DatabaseManager::instance().posterForFile(fileId);
	const QString imdbId = !imdbIdHint.isEmpty() ? imdbIdHint
	                     : (rec ? rec->imdbId : QString());

	// Persist the imdb_id immediately so the card IMDb button appears without
	// waiting for the async poster download.  The signal lets the model update
	// only the affected row, avoiding a full reload that would clear selection.
	if (!imdbIdHint.isEmpty()) {
		DatabaseManager::instance().updateImdbId(fileId, imdbIdHint);
		emit imdbIdSaved(fileId, imdbIdHint);
	}
	if (tmdbId > 0) {
		DatabaseManager::instance().updateTmdbId(fileId, tmdbId);
		emit tmdbIdSaved(fileId, tmdbId);
	}

	const QString cacheDir  = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
	                          + "/posters";
	const QString fanartDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
	                          + "/fanart";
	const QString fanartStem = imdbId.isEmpty() ? QString::number(fileId) : imdbId;
	const QString fanartOut  = fanartDir + "/" + fanartStem + ".jpg";

	if (rec && !rec->imagePath.isEmpty())
		QFile::remove(rec->imagePath);
	// Fanart must be invalidated too, or a local "-fanart.<ext>" file dropped into the
	// movie folder after the TMDB backdrop was already cached at this path will be
	// silently skipped by cacheLocalImage()'s exists-check on every future refresh.
	if (rec && !rec->fanartPath.isEmpty())
		QFile::remove(rec->fanartPath);

	// Downloads the user-selected backdrop at full TMDB resolution and emits
	// fanartReady. Only fires when the caller provided a TMDB fanart path (i.e.
	// the user picked a specific backdrop in the dialog). Captures all state by
	// value so it is safe to copy into async reply lambdas.
	auto schedFanart = [this, fanartTmdbPath, fanartDir, fanartOut, fileId]() {
		if (fanartTmdbPath.isEmpty() || !m_nam) return;
		QDir().mkpath(fanartDir);
		QNetworkRequest req(QUrl(QStringLiteral("https://image.tmdb.org/t/p/original%1").arg(fanartTmdbPath)));
		req.setHeader(QNetworkRequest::UserAgentHeader, "MediaCurator/1.0");
		req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
		                 QNetworkRequest::NoLessSafeRedirectPolicy);
		QNetworkReply* r = m_nam->get(req);
		connect(r, &QNetworkReply::finished, this, [this, r, fileId, fanartOut]() {
			r->deleteLater();
			if (r->error() != QNetworkReply::NoError) return;
			const QByteArray bytes = r->readAll();
			if (bytes.isEmpty()) return;
			QFile f(fanartOut);
			if (!f.open(QIODevice::WriteOnly)) return;
			f.write(bytes);
			f.close();
			const auto existing = DatabaseManager::instance().posterForFile(fileId);
			PosterRecord pr = existing ? *existing : PosterRecord{};
			pr.fileId     = fileId;
			pr.fanartPath = fanartOut;
			DatabaseManager::instance().upsertPosterRecord(pr);
			QImage img;
			img.loadFromData(bytes);
			if (!img.isNull() && img.height() > 300) {
				const int y = (img.height() - 300) / 2;
				img = img.copy(0, y, img.width(), 300);
			}
			emit fanartReady(fileId, fanartOut, img);
			// Poster and backdrop are both in place now — safe to let the worker
			// fill in whatever else the (possibly new) match needs, e.g. its
			// collection, without it re-downloading the user's picks.
			if (m_queue)
				m_queue->enqueueFile(fileId);
		});
	};

	// Helper: write bytes to disk and notify the model.
	const auto writePoster = [&](const QByteArray& bytes) -> bool {
		if (bytes.isEmpty()) return false;
		QDir().mkpath(cacheDir);
		const QString stem    = imdbId.isEmpty() ? QString::number(fileId) : imdbId;
		const QString outPath = cacheDir + "/" + stem + ".jpg";
		QFile f(outPath);
		if (!f.open(QIODevice::WriteOnly)) return false;
		f.write(bytes);
		f.close();
		PosterRecord pr;
		pr.fileId       = fileId;
		pr.source       = "tmdb";
		pr.status       = "done";
		pr.imagePath    = outPath;
		pr.imdbId       = imdbId;
		pr.fetchedAt    = QDateTime::currentMSecsSinceEpoch();
		pr.voteAverage  = voteAverage;
		pr.voteCount    = voteCount;
		DatabaseManager::instance().upsertPosterRecord(pr);
		emit posterReady(fileId, outPath);
		if (fanartTmdbPath.isEmpty() && m_queue)
			m_queue->enqueueFile(fileId);
		return true;
	};

	// Path 1 — bytes already available (dialog thumbnail was ready): write directly, instant.
	if (!imageData.isEmpty()) {
		if (writePoster(imageData)) {
			schedFanart();
			return;
		}
	}

	// Path 2 — poster_path known but no bytes: download asynchronously on the persistent
	// main-thread NAM whose TLS session with image.tmdb.org is pre-warmed at startup.
	// Skips both the worker queue and the /find API round-trip — typically <200 ms.
	if (!posterPath.isEmpty() && m_nam) {
		const QUrl url(QStringLiteral("https://image.tmdb.org/t/p/%1%2").arg(m_posterTmdbSize, posterPath));
		QNetworkRequest req(url);
		req.setHeader(QNetworkRequest::UserAgentHeader, "MediaCurator/1.0");
		req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
		                 QNetworkRequest::NoLessSafeRedirectPolicy);
		QNetworkReply* reply = m_nam->get(req);
		connect(reply, &QNetworkReply::finished, this,
		        [this, reply, fileId, imdbId, cacheDir, voteAverage, voteCount,
		         fanartTmdbPath, schedFanart]() mutable {
			if (reply->error() == QNetworkReply::NoError) {
				const QByteArray bytes = reply->readAll();
				if (!bytes.isEmpty()) {
					QDir().mkpath(cacheDir);
					const QString stem    = imdbId.isEmpty() ? QString::number(fileId) : imdbId;
					const QString outPath = cacheDir + "/" + stem + ".jpg";
					QFile f(outPath);
					if (f.open(QIODevice::WriteOnly)) {
						f.write(bytes);
						f.close();
						PosterRecord pr;
						pr.fileId      = fileId;
						pr.source      = "tmdb";
						pr.status      = "done";
						pr.imagePath   = outPath;
						pr.imdbId      = imdbId;
						pr.fetchedAt   = QDateTime::currentMSecsSinceEpoch();
						pr.voteAverage = voteAverage;
						pr.voteCount   = voteCount;
						DatabaseManager::instance().upsertPosterRecord(pr);
						emit posterReady(fileId, outPath);
						if (fanartTmdbPath.isEmpty()) {
							if (m_queue)
								m_queue->enqueueFile(fileId);
						} else {
							schedFanart();
						}
					}
				}
			} else {
				qWarning() << "PosterManager: direct fetch failed:" << reply->errorString();
			}
			reply->deleteLater();
		});
		return;
	}

	// Path 3 — no poster_path known: hand off to the worker pool for a full TMDB lookup.
	// Covers "Refresh Poster" from the context menu when no .nfo exists yet.
	DatabaseManager::instance().resetPosterForFile(fileId);
	if (m_queue)
		m_queue->enqueueFile(fileId);
}

void PosterManager::refreshBatch(const QList<qint64>& fileIds)
{
	if (fileIds.isEmpty()) return;

	int added = 0;
	for (qint64 fileId : fileIds) {
		if (!m_batchIds.contains(fileId)) {
			m_batchIds.insert(fileId);
			++added;
		}
	}
	m_batchTotal += added;
	if (!m_batchActive) {
		m_batchDone   = 0;
		m_batchActive = true;
	}
	emit batchProgressChanged(m_batchDone, m_batchTotal);

	for (qint64 fileId : fileIds)
		refresh(fileId);
}

void PosterManager::cancelBatch()
{
	if (!m_batchActive) return;
	if (m_queue)
		m_queue->removeIds(m_batchIds);
	const int done = m_batchDone, total = m_batchTotal;
	m_batchIds.clear();
	m_batchTotal  = 0;
	m_batchDone   = 0;
	m_batchActive = false;
	emit batchFinished(done, total, true);
}

} // namespace Mc

#include "PosterManager.moc"
