#include "core/DatabaseManager.h"
#include "core/DriveActivityMonitor.h"
#include "engine/TrackDecision.h"
#include "scanner/NfoParser.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPair>
#include <QSqlError>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QTextStream>
#include <QDir>
#include <QDateTime>
#include <QDebug>
#include <QThread>
#include <QThreadStorage>
#include <QVariant>

namespace Mc {

namespace {
// Per-thread SQLite connection, closed and unregistered when its thread exits
// (QThreadStorage deletes this on thread teardown, on the owning thread).
// Keyed by thread *lifetime* rather than OS thread id: the OS recycles ids, so
// a new worker could otherwise inherit a connection created by a dead thread —
// which Qt's SQL layer does not support — and connections were never removed,
// leaking one open SQLite handle per thread that ever touched the DB.
struct ThreadDbConnection {
	QString name;
	explicit ThreadDbConnection(const QString& n) : name(n) {}
	~ThreadDbConnection()
	{
		{
			// Handle must go out of scope before removeDatabase().
			QSqlDatabase db = QSqlDatabase::database(name, false);
			if (db.isValid() && db.isOpen())
				db.close();
		}
		QSqlDatabase::removeDatabase(name);
	}
	Q_DISABLE_COPY(ThreadDbConnection)
};
} // namespace

// ── Singleton ─────────────────────────────────────────────────────────────────

DatabaseManager& DatabaseManager::instance()
{
	static DatabaseManager s_instance;
	return s_instance;
}

DatabaseManager::DatabaseManager(QObject* parent)
	: QObject(parent)
{}

DatabaseManager::~DatabaseManager()
{
	close();
}

// ── Open / Close ──────────────────────────────────────────────────────────────

bool DatabaseManager::open(const QString& dbPath)
{
	if (m_db.isOpen())
		return true;

	if (dbPath.isEmpty()) {
		const QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
		QDir().mkpath(dataDir);
		m_dbPath = dataDir + "/mediacurator.db";
	} else {
		m_dbPath = dbPath;
	}

	m_mainThreadId = QThread::currentThreadId();

	m_db = QSqlDatabase::addDatabase("QSQLITE", "mc_main");
	m_db.setDatabaseName(m_dbPath);

	if (!m_db.open()) {
		qCritical() << "DatabaseManager: failed to open database:" << m_db.lastError().text();
		return false;
	}

	// Enable WAL mode and foreign keys. busy_timeout matters even in WAL mode:
	// WAL allows concurrent readers alongside one writer, but the scanner, poster
	// manager, subtitle manager, and job queue each write from their own thread's
	// connection — without a busy timeout, a second writer that arrives while
	// another's transaction is open fails SQLITE_BUSY immediately instead of
	// waiting, which previously caused insertStreams() to silently fail under
	// concurrent (multi storage-group) scanning.
	QSqlQuery pragma(connection());
	pragma.exec("PRAGMA journal_mode=WAL");
	pragma.exec("PRAGMA foreign_keys=ON");
	pragma.exec("PRAGMA synchronous=NORMAL");
	pragma.exec("PRAGMA busy_timeout=5000");

	if (!initSchema()) {
		qCritical() << "DatabaseManager: schema init failed";
		return false;
	}

	emit databaseOpened();
	return true;
}

void DatabaseManager::close()
{
	if (m_db.isOpen())
		m_db.close();
}

bool DatabaseManager::isOpen() const
{
	return m_db.isOpen();
}

QSqlDatabase DatabaseManager::connection() const
{
	if (QThread::currentThreadId() == m_mainThreadId)
		return m_db;

	// Worker thread — one connection per thread lifetime, created on first use
	// and dropped automatically when the thread exits (see ThreadDbConnection).
	// Names come from a monotonic counter, never the OS thread id, so a recycled
	// id can't resurrect a dead thread's registry entry. Qt's connection registry
	// itself is internally synchronized, and each name is only ever touched by
	// its own thread, so no external mutex is needed.
	static QThreadStorage<ThreadDbConnection*> s_threadConn;
	if (!s_threadConn.hasLocalData()) {
		static QAtomicInteger<quint64> s_nextConnId(1);
		const QString name = QStringLiteral("mc_thread_%1")
							 .arg(s_nextConnId.fetchAndAddRelaxed(1));
		QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE", name);
		db.setDatabaseName(m_dbPath);
		if (!db.open()) {
			qCritical() << "DatabaseManager: failed to open worker thread connection:" << db.lastError().text();
			// Unregister immediately — leaving the never-opened connection in the
			// registry would silently fail every later query from this thread.
			QSqlDatabase::removeDatabase(name);
			return QSqlDatabase();
		}
		QSqlQuery q(db);
		q.exec("PRAGMA journal_mode=WAL");
		q.exec("PRAGMA synchronous=NORMAL");
		q.exec("PRAGMA foreign_keys=ON");
		q.exec("PRAGMA busy_timeout=5000");
		s_threadConn.setLocalData(new ThreadDbConnection(name));
	}
	return QSqlDatabase::database(s_threadConn.localData()->name, false);
}

// ── Schema ────────────────────────────────────────────────────────────────────

bool DatabaseManager::initSchema()
{
	static const char* schema = R"(
		CREATE TABLE IF NOT EXISTS schema_version (
			version INTEGER NOT NULL
		);

		CREATE TABLE IF NOT EXISTS scan_runs (
			id             INTEGER PRIMARY KEY AUTOINCREMENT,
			start_time     INTEGER NOT NULL,
			end_time       INTEGER,
			root_path      TEXT NOT NULL,
			files_scanned  INTEGER DEFAULT 0,
			files_added    INTEGER DEFAULT 0,
			files_updated  INTEGER DEFAULT 0,
			files_removed  INTEGER DEFAULT 0
		);

		CREATE TABLE IF NOT EXISTS files (
			id                INTEGER PRIMARY KEY AUTOINCREMENT,
			path              TEXT UNIQUE NOT NULL,
			filename          TEXT NOT NULL,
			size_bytes        INTEGER NOT NULL DEFAULT 0,
			container         TEXT,
			duration_s        REAL DEFAULT 0,
			overall_bitrate   INTEGER DEFAULT 0,
			original_language TEXT,
			scan_time         INTEGER NOT NULL DEFAULT 0,
			scan_run_id       INTEGER REFERENCES scan_runs(id),
			needs_rescan      INTEGER DEFAULT 0
		);

		CREATE INDEX IF NOT EXISTS idx_files_path ON files(path);

		CREATE TABLE IF NOT EXISTS streams (
			id                  INTEGER PRIMARY KEY AUTOINCREMENT,
			file_id             INTEGER NOT NULL REFERENCES files(id) ON DELETE CASCADE,
			stream_index        INTEGER NOT NULL,
			codec_type          TEXT NOT NULL,
			codec_name          TEXT,
			language            TEXT,
			title               TEXT,
			track_type          TEXT DEFAULT 'main',
			type_confidence     REAL DEFAULT 0,
			channels            INTEGER DEFAULT 0,
			sample_rate         INTEGER DEFAULT 0,
			bit_rate            INTEGER DEFAULT 0,
			width               INTEGER DEFAULT 0,
			height              INTEGER DEFAULT 0,
			hdr_format          TEXT,
			max_cll             INTEGER DEFAULT 0,
			max_fall            INTEGER DEFAULT 0,
			mastering_display   TEXT,
			dv_profile          INTEGER DEFAULT -1,
			dv_bl_compat_id     INTEGER DEFAULT -1,
			dv_el_present       INTEGER DEFAULT 0,
			dv_el_type          TEXT,
			dv_deep_scanned_at  INTEGER DEFAULT 0,
			is_default          INTEGER DEFAULT 0,
			is_forced           INTEGER DEFAULT 0,
			is_hearing_impaired INTEGER DEFAULT 0,
			is_visual_impaired  INTEGER DEFAULT 0,
			pixel_format        TEXT,
			frame_rate          TEXT,
			codec_level         TEXT,
			codec_profile       TEXT,
			extra_json          TEXT
		);

		CREATE INDEX IF NOT EXISTS idx_streams_file_id ON streams(file_id);
		-- Composite index so "WHERE file_id IN (...) ORDER BY file_id, stream_index"
		-- (streamsForFiles(), the hot path behind every job-panel/library reload) can
		-- satisfy the ORDER BY directly from the index instead of collecting matches
		-- into a temp B-tree to sort — that sort was measured taking 500ms-1.2s per
		-- ~500-file chunk against a real ~38k-row streams table.
		CREATE INDEX IF NOT EXISTS idx_streams_file_stream ON streams(file_id, stream_index);

		CREATE TABLE IF NOT EXISTS jobs (
			id                      INTEGER PRIMARY KEY AUTOINCREMENT,
			file_id                 INTEGER REFERENCES files(id),
			status                  TEXT DEFAULT 'queued',
			job_type                TEXT NOT NULL,
			command_args_json       TEXT NOT NULL DEFAULT '[]',
			dry_run                 INTEGER DEFAULT 1,
			created_at              INTEGER NOT NULL DEFAULT 0,
			started_at              INTEGER DEFAULT 0,
			finished_at             INTEGER DEFAULT 0,
			result_code             INTEGER DEFAULT -1,
			output_log              TEXT,
			estimated_saving_bytes  INTEGER DEFAULT 0
		);

		CREATE TABLE IF NOT EXISTS preferences (
			key    TEXT PRIMARY KEY,
			value  TEXT
		);

		CREATE TABLE IF NOT EXISTS codec_hierarchy (
			id             INTEGER PRIMARY KEY AUTOINCREMENT,
			lossless_codec TEXT NOT NULL,
			lossy_codec    TEXT NOT NULL,
			notes          TEXT,
			UNIQUE(lossless_codec, lossy_codec)
		);

		CREATE TABLE IF NOT EXISTS poster_cache (
			file_id    INTEGER PRIMARY KEY REFERENCES files(id) ON DELETE CASCADE,
			source     TEXT NOT NULL DEFAULT '',
			status     TEXT NOT NULL DEFAULT 'pending',
			image_path TEXT NOT NULL DEFAULT '',
			imdb_id    TEXT NOT NULL DEFAULT '',
			tmdb_id    INTEGER NOT NULL DEFAULT 0,
			fetched_at INTEGER NOT NULL DEFAULT 0,
			nfo_written INTEGER NOT NULL DEFAULT 0
		);

		CREATE TABLE IF NOT EXISTS stream_overrides (
			file_id      INTEGER NOT NULL REFERENCES files(id) ON DELETE CASCADE,
			stream_index INTEGER NOT NULL,
			PRIMARY KEY (file_id, stream_index)
		);
	)";

	// Execute each statement separated by semicolons
	const QStringList statements = QString::fromUtf8(schema).split(';', Qt::SkipEmptyParts);
	for (const QString& stmt : statements) {
		const QString trimmed = stmt.trimmed();
		if (trimmed.isEmpty()) continue;
		QSqlQuery q(connection());
		if (!q.exec(trimmed)) {
			qWarning() << "Schema statement failed:" << q.lastError().text() << "\n" << trimmed;
			return false;
		}
	}

	// Seed codec hierarchy if empty
	QSqlQuery check(connection());
	check.exec("SELECT COUNT(*) FROM codec_hierarchy");
	if (check.next() && check.value(0).toInt() == 0) {
		const QList<QPair<QString,QString>> pairs = {
			{"truehd",  "eac3"},
			{"truehd",  "ac3"},
			{"dtshd_ma","dts"},
			{"flac",    "aac"},
			{"flac",    "mp3"},
			{"pcm_s16le","aac"},
			{"pcm_s24le","aac"},
			{"pcm_s32le","aac"},
		};
		QSqlQuery ins(connection());
		ins.prepare("INSERT OR IGNORE INTO codec_hierarchy(lossless_codec,lossy_codec) VALUES(?,?)");
		for (const auto& [lossless, lossy] : pairs) {
			ins.addBindValue(lossless);
			ins.addBindValue(lossy);
			ins.exec();
		}
	}

	// Migration: add columns that didn't exist in the initial schema
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE jobs ADD COLUMN summary TEXT DEFAULT ''");
		m.exec("ALTER TABLE jobs ADD COLUMN saved_bytes INTEGER DEFAULT 0");
		m.exec("ALTER TABLE files ADD COLUMN mtime_ms INTEGER DEFAULT 0");
		m.exec("ALTER TABLE files ADD COLUMN created_ms INTEGER DEFAULT 0");
		m.exec("ALTER TABLE jobs ADD COLUMN description_text TEXT DEFAULT ''");
		m.exec("ALTER TABLE jobs ADD COLUMN original_streams_json TEXT DEFAULT ''");
		m.exec("ALTER TABLE jobs ADD COLUMN estimated_saved_bytes INTEGER DEFAULT 0");
		// Ignore errors — they just mean the column already exists
	}

	// Migration: rename job status 'pending' → 'queued' to match UI terminology
	{
		QSqlQuery m(connection());
		m.exec("UPDATE jobs SET status='queued' WHERE status='pending'");
	}

	// Migration: enforce at-most-one active (proposed) job per file.
	// Delete older duplicates first, then create the partial unique index.
	{
		QSqlQuery m(connection());
		m.exec(R"(
			DELETE FROM jobs WHERE id NOT IN (
				SELECT MAX(id) FROM jobs WHERE status='proposed' GROUP BY file_id
			) AND status='proposed'
		)");
		m.exec("CREATE UNIQUE INDEX IF NOT EXISTS idx_jobs_file_proposed ON jobs(file_id) WHERE status='proposed'");
	}

	// Migration: deduplicate done jobs — keep only the most-recent per file.
	{
		QSqlQuery m(connection());
		m.exec(R"(
			DELETE FROM jobs WHERE id NOT IN (
				SELECT MAX(id) FROM jobs WHERE status='done' GROUP BY file_id
			) AND status='done'
		)");
	}

	// Migration: add rating columns to poster_cache
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE poster_cache ADD COLUMN vote_average REAL DEFAULT 0.0");
		m.exec("ALTER TABLE poster_cache ADD COLUMN vote_count INTEGER DEFAULT 0");
		m.exec("ALTER TABLE poster_cache ADD COLUMN fanart_path TEXT DEFAULT ''");
		// Ignore errors — column already exists
	}

	// Migration: add tmdb_id to poster_cache (drives the card's "Open TMDB page" button)
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE poster_cache ADD COLUMN tmdb_id INTEGER NOT NULL DEFAULT 0");
		// Ignore error — column already exists
	}

	// Migration: add title columns to files
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE files ADD COLUMN container_title TEXT DEFAULT ''");
		m.exec("ALTER TABLE files ADD COLUMN display_title TEXT DEFAULT ''");
		m.exec("ALTER TABLE files ADD COLUMN display_year INTEGER DEFAULT 0");
	}

	// Migration: add original_title to files (TMDB original_title; shown as the
	// display title when the movie's original language is one the user understands)
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE files ADD COLUMN original_title TEXT DEFAULT ''");
		// Ignore error — column already exists
	}

	// Migration: add ignored flag to files
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE files ADD COLUMN ignored INTEGER NOT NULL DEFAULT 0");
		// Ignore errors — means the column already exists
	}

	// Migration: add ignored flag to jobs (queue-panel hide, mirrors files.ignored)
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE jobs ADD COLUMN ignored INTEGER NOT NULL DEFAULT 0");
		// Ignore errors — means the column already exists
	}

	// Migration: add per-stream original/commentary disposition flags
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE streams ADD COLUMN is_original INTEGER DEFAULT 0");
		m.exec("ALTER TABLE streams ADD COLUMN is_commentary INTEGER DEFAULT 0");
	}

	// Migration: add flag_changes_json to jobs
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE jobs ADD COLUMN flag_changes_json TEXT DEFAULT ''");
	}

	// Migration: add sidecar subtitle support
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE streams ADD COLUMN is_external INTEGER DEFAULT 0");
		m.exec("ALTER TABLE streams ADD COLUMN external_path TEXT DEFAULT ''");
		m.exec("ALTER TABLE jobs ADD COLUMN sidecar_deletions_json TEXT DEFAULT ''");
	}

	// Migration: detailed HDR metadata
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE streams ADD COLUMN max_cll INTEGER DEFAULT 0");
		m.exec("ALTER TABLE streams ADD COLUMN max_fall INTEGER DEFAULT 0");
		m.exec("ALTER TABLE streams ADD COLUMN mastering_display TEXT");
	}

	// Migration: add per-track estimate breakdown for calibration
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE jobs ADD COLUMN stream_estimates_json TEXT DEFAULT ''");
	}

	// Migration: add codec calibration table (running accuracy ratios per codec)
	{
		QSqlQuery m(connection());
		m.exec(R"(
			CREATE TABLE IF NOT EXISTS codec_calibration (
				codec_name    TEXT    NOT NULL,
				codec_type    TEXT    NOT NULL,
				used_fallback INTEGER NOT NULL DEFAULT 0,
				sample_count  INTEGER NOT NULL DEFAULT 0,
				sum_ratio     REAL    NOT NULL DEFAULT 0.0,
				sum_sq_ratio  REAL    NOT NULL DEFAULT 0.0,
				PRIMARY KEY (codec_name, used_fallback)
			)
		)");
	}

	// One-time migration: reset 'no_poster' records to 'pending' so that newly
	// bundled tools (ffmpeg, mkvextract) get a chance to extract embedded art.
	// Uses a preferences key so this only runs once per installation upgrade.
	{
		QSqlQuery pv(connection());
		pv.exec("SELECT value FROM preferences WHERE key='poster_scan_version'");
		const QString currentVersion = pv.next() ? pv.value(0).toString() : "";
		if (currentVersion != "2") {
			QSqlQuery reset(connection());
			reset.exec("UPDATE poster_cache SET status='pending',source='',image_path='' WHERE status='no_poster'");
			QSqlQuery setv(connection());
			setv.prepare("INSERT OR REPLACE INTO preferences(key,value) VALUES('poster_scan_version','2')");
			setv.exec();
		}
	}

	// Performance indexes for hot query paths (idempotent).
	{
		QSqlQuery m(connection());
		m.exec("CREATE INDEX IF NOT EXISTS idx_jobs_status ON jobs(status)");
		m.exec("CREATE INDEX IF NOT EXISTS idx_jobs_file_status ON jobs(file_id, status)");
		m.exec("CREATE INDEX IF NOT EXISTS idx_poster_cache_status ON poster_cache(status)");
	}

	// Migration: per-folder mtime baseline for Quick Scan's known-folder-changed
	// detection. Kept separate from `files` since it's one row per directory, not
	// per file — see touchDirBaseline()/allDirBaselineMtimes().
	{
		QSqlQuery m(connection());
		m.exec(R"(
			CREATE TABLE IF NOT EXISTS dir_scan_state (
				path      TEXT PRIMARY KEY,
				mtime_ms  INTEGER NOT NULL DEFAULT 0
			)
		)");
	}

	// Migration: last subtitle-download-attempt timestamp, so a file OpenSubtitles
	// has nothing for isn't re-searched on every single scan.
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE files ADD COLUMN subtitle_attempted_ms INTEGER DEFAULT 0");
	}

	// Migration: media category (movie / tv / documentary / misc / unknown).
	// Filled by TMDB enrichment or user override; used by library filter pills.
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE files ADD COLUMN media_type TEXT NOT NULL DEFAULT 'unknown'");
		m.exec("CREATE INDEX IF NOT EXISTS idx_files_media_type ON files(media_type)");
	}

	// Migration: detected edition/cut (Theatrical, Director's Cut, 3D, ...), for
	// grouping multiple files of the same movie in the library's "Group by Movie"
	// view. Filled heuristically once at first scan (EditionDetector) or by user
	// override; blank means undetected, not "no edition" — never re-touched by
	// later rescans of the same file so a manual correction sticks.
	//
	// edition_checked distinguishes "blank because never checked" from "blank
	// because checked and nothing was found" — EditionBackfillWorker uses it to
	// walk files scanned before edition detection existed exactly once, resumable
	// across app restarts (it just re-queries WHERE edition_checked=0). updateEdition()
	// always sets this alongside edition, whichever path called it.
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE files ADD COLUMN edition TEXT NOT NULL DEFAULT ''");
		m.exec("ALTER TABLE files ADD COLUMN edition_checked INTEGER NOT NULL DEFAULT 0");
		m.exec("CREATE INDEX IF NOT EXISTS idx_files_edition_checked ON files(edition_checked)");
	}

	// One-time migration: reset edition_checked whenever EditionDetector's matching
	// logic changes meaningfully (e.g. the synonym-grouping rework below), so
	// EditionBackfillWorker relabels files that were already checked under the old
	// logic instead of leaving their stale label in place forever. Same pattern as
	// poster_scan_version above — bump kEditionDetectorVersion on the next such change.
	{
		static constexpr const char* kEditionDetectorVersion = "10"; // "10": saved profiles now merge in new default tokens ("9"'s additions never reached them)
		QSqlQuery pv(connection());
		pv.exec("SELECT value FROM preferences WHERE key='edition_detector_version'");
		const QString currentVersion = pv.next() ? pv.value(0).toString() : QString();
		if (currentVersion != QLatin1String(kEditionDetectorVersion)) {
			QSqlQuery reset(connection());
			reset.exec("UPDATE files SET edition_checked=0");
			QSqlQuery setv(connection());
			setv.prepare("INSERT OR REPLACE INTO preferences(key,value) VALUES('edition_detector_version',?)");
			setv.addBindValue(QString::fromLatin1(kEditionDetectorVersion));
			setv.exec();
		}
	}

	// Migration: consecutive failed-resolve counter for poster_cache. Files that
	// will never get an imdb_id (e.g. "Extras" sub-clips, trailers) used to sit in
	// 'no_poster' forever, re-entering the folder-scan path (findNfoImdbId/
	// findLocalArt — real NAS directory listings) every time the retry cooldown
	// lapsed, indefinitely. attempt_count lets processFile() give up permanently
	// after kMaxPosterResolveAttempts instead of retrying forever.
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE poster_cache ADD COLUMN attempt_count INTEGER NOT NULL DEFAULT 0");
	}

	// Migration: track whether MediaCurator has already written a file's .nfo, so
	// PosterManager can stop checking QFile::exists() on the file's own (possibly
	// NAS-hosted) folder on every launch just to decide whether an .nfo is needed.
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE poster_cache ADD COLUMN nfo_written INTEGER NOT NULL DEFAULT 0");
	}

	// Migration: whether the file's co-named .nfo carries scene-release ASCII
	// art (as opposed to a Kodi XML NFO or a bare IMDb link) — see NfoParser::
	// hasSceneAsciiArt(). Powers the card's NFO viewer button.
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE files ADD COLUMN has_scene_nfo INTEGER NOT NULL DEFAULT 0");
	}

	// Cached decoded text of the scene NFO flagged above — see
	// DatabaseManager::updateSceneNfo/sceneNfoText. Read live from disk on
	// every viewer-button click until this migration, which was a real
	// problem for a NAS-hosted library: a click could wake a spun-down drive
	// and block the UI thread while it did.
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE files ADD COLUMN scene_nfo_text TEXT NOT NULL DEFAULT ''");
	}

	// One-time migration: scene_nfo_text holds *decoded* text, so a fix to
	// NfoParser::decodeSceneNfoBytes() never reached NFOs cached before it —
	// they kept showing the old mis-decode until their folder happened to be
	// rescanned (which a Quick Scan never does for an unchanged folder).
	// Re-decode the cache in place instead, as far as that can be done safely
	// from the cached text alone (see NfoParser::redecodeCachedSceneNfoText).
	{
		// "2": UTF-8 detection, "3": CP437 control symbols, "4": recovery of UTF-8-damaged files
		static constexpr const char* kSceneNfoDecoderVersion = "4";
		// Text cached by a decoder older than this holds damaged NFOs unrecovered.
		static constexpr int kFirstRecoveringDecoderVersion = 4;
		QSqlQuery pv(connection());
		pv.exec("SELECT value FROM preferences WHERE key='scene_nfo_decoder_version'");
		const QString currentVersion = pv.next() ? pv.value(0).toString() : QString();
		if (currentVersion != QLatin1String(kSceneNfoDecoderVersion)) {
			// No stored version at all means a cache from before versioning (0).
			const bool mayHoldUnrecoveredDamage = currentVersion.toInt() < kFirstRecoveringDecoderVersion;
			QList<QPair<qint64, QString>> changed;
			QSqlQuery sel(connection());
			sel.exec("SELECT id, scene_nfo_text FROM files WHERE scene_nfo_text != ''");
			while (sel.next()) {
				const QString oldText = sel.value(1).toString();
				const QString newText = NfoParser::redecodeCachedSceneNfoText(oldText, mayHoldUnrecoveredDamage);
				if (newText != oldText)
					changed.append({ sel.value(0).toLongLong(), newText });
			}
			sel.finish();
			connection().transaction();
			QSqlQuery upd(connection());
			upd.prepare("UPDATE files SET scene_nfo_text=? WHERE id=?");
			for (const auto& c : changed) {
				upd.addBindValue(c.second);
				upd.addBindValue(c.first);
				upd.exec();
			}
			QSqlQuery setv(connection());
			setv.prepare("INSERT OR REPLACE INTO preferences(key,value) VALUES('scene_nfo_decoder_version',?)");
			setv.addBindValue(QString::fromLatin1(kSceneNfoDecoderVersion));
			setv.exec();
			connection().commit();
		}
	}

	// Migration: last scene-NFO-download-attempt timestamp, so a file srrDB has
	// nothing for isn't re-searched on every single scan — same shape as
	// subtitle_attempted_ms above.
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE files ADD COLUMN scene_nfo_attempted_ms INTEGER DEFAULT 0");
	}

	// Migration: Dolby Vision profile / base-layer compatibility / enhancement-layer
	// presence, parsed from ffprobe's "DOVI configuration record" side-data. Lets the
	// UI show e.g. "Profile 8.1 (HDR10-compatible)" instead of a bare "DolbyVision".
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE streams ADD COLUMN dv_profile INTEGER DEFAULT -1");
		m.exec("ALTER TABLE streams ADD COLUMN dv_bl_compat_id INTEGER DEFAULT -1");
		m.exec("ALTER TABLE streams ADD COLUMN dv_el_present INTEGER DEFAULT 0");
	}

	// Migration: result of the opt-in "Deep Scan for FEL/MEL" action (see
	// DeepDvScanWorker) — extracts the elementary video stream of a dual-layer
	// (Profile 7) Dolby Vision track and analyzes it with dovi_tool, since that
	// distinction isn't in ffprobe's metadata at all.
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE streams ADD COLUMN dv_el_type TEXT");
		m.exec("ALTER TABLE streams ADD COLUMN dv_deep_scanned_at INTEGER DEFAULT 0");
	}

	// Migration: dv_checked distinguishes "never re-probed since Dolby Vision
	// profile detection existed" from "checked and it's not Dolby Vision" — the
	// normal scan skip-if-unchanged fast path (ScanWorker::processCandidate) never
	// re-runs ffprobe on a file whose mtime/size haven't changed, so an ordinary
	// full/quick scan alone never backfills dv_profile for already-scanned files.
	// DvProfileBackfillWorker walks files with dv_checked=0 exactly once, resumable
	// across app restarts (it just re-queries WHERE dv_checked=0) — same pattern as
	// edition_checked/EditionBackfillWorker above.
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE files ADD COLUMN dv_checked INTEGER NOT NULL DEFAULT 0");
		m.exec("CREATE INDEX IF NOT EXISTS idx_files_dv_checked ON files(dv_checked)");
	}

	// Migration: TMDB release_dates (US region) — premiere/theatrical, digital, and
	// physical dates, so the library can sort by them (see McFileListModel::SortOrder).
	// Movies only; empty for tv rows since TMDB has no equivalent endpoint for those.
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE poster_cache ADD COLUMN premiere_date TEXT NOT NULL DEFAULT ''");
		m.exec("ALTER TABLE poster_cache ADD COLUMN digital_date TEXT NOT NULL DEFAULT ''");
		m.exec("ALTER TABLE poster_cache ADD COLUMN physical_date TEXT NOT NULL DEFAULT ''");
	}

	// Migration: TMDB trailer — YouTube video key from /movie|tv/{id}/videos, so
	// the card's play row can offer a "play trailer" icon. Empty = no YouTube
	// trailer found (or not yet fetched).
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE poster_cache ADD COLUMN trailer_key TEXT NOT NULL DEFAULT ''");
	}

	// Migration: TMDB collection (belongs_to_collection) and clear logo. Each is
	// stamped with the tmdb id it was resolved for (extras_tmdb_id / logo_tmdb_id),
	// so a re-match to a different movie is detected as stale without a reset.
	{
		QSqlQuery m(connection());
		m.exec("ALTER TABLE poster_cache ADD COLUMN collection_id INTEGER NOT NULL DEFAULT 0");
		m.exec("ALTER TABLE poster_cache ADD COLUMN collection_name TEXT NOT NULL DEFAULT ''");
		m.exec("ALTER TABLE poster_cache ADD COLUMN extras_tmdb_id INTEGER NOT NULL DEFAULT 0");
		m.exec("ALTER TABLE poster_cache ADD COLUMN logo_path TEXT NOT NULL DEFAULT ''");
		m.exec("ALTER TABLE poster_cache ADD COLUMN logo_tmdb_id INTEGER NOT NULL DEFAULT 0");
		m.exec("ALTER TABLE poster_cache ADD COLUMN logo_user_picked INTEGER NOT NULL DEFAULT 0");
	}

	return true;
}

// ── Scan runs ─────────────────────────────────────────────────────────────────

qint64 DatabaseManager::beginScanRun(const QString& rootPath)
{
	QSqlQuery q(connection());
	q.prepare("INSERT INTO scan_runs(start_time, root_path) VALUES(?, ?)");
	q.addBindValue(QDateTime::currentSecsSinceEpoch());
	q.addBindValue(rootPath);
	if (!q.exec()) {
		qWarning() << "beginScanRun failed:" << q.lastError().text();
		return -1;
	}
	return q.lastInsertId().toLongLong();
}

void DatabaseManager::endScanRun(qint64 scanRunId, int added, int updated, int removed)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE scan_runs SET end_time=?, files_added=?, files_updated=?, files_removed=? WHERE id=?");
	q.addBindValue(QDateTime::currentSecsSinceEpoch());
	q.addBindValue(added);
	q.addBindValue(updated);
	q.addBindValue(removed);
	q.addBindValue(scanRunId);
	q.exec();
}

// ── Files ─────────────────────────────────────────────────────────────────────

std::optional<qint64> DatabaseManager::upsertFile(const FileRecord& rec)
{
	// Checked up front so the insert-vs-update outcome doesn't have to be inferred
	// from lastInsertId() below, which can't distinguish the two (see there).
	bool existedBefore = false;
	{
		QSqlQuery pre(connection());
		pre.prepare("SELECT 1 FROM files WHERE path=?");
		pre.addBindValue(rec.path);
		existedBefore = pre.exec() && pre.next();
	}

	// dv_checked=1: every caller passes a record straight from a fresh ffprobe run,
	// which already parsed the Dolby Vision fields — without this, each newly
	// scanned file was ffprobed a second time by DvProfileBackfillWorker on the
	// next launch, waking the drive for a file nothing had changed about.
	QSqlQuery q(connection());
	q.prepare(R"(
		INSERT INTO files(path, filename, size_bytes, mtime_ms, created_ms, container, duration_s,
						  overall_bitrate, original_language, scan_time, scan_run_id, needs_rescan,
						  container_title, dv_checked)
		VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,1)
		ON CONFLICT(path) DO UPDATE SET
			filename=excluded.filename,
			size_bytes=excluded.size_bytes,
			mtime_ms=excluded.mtime_ms,
			created_ms=excluded.created_ms,
			container=excluded.container,
			duration_s=excluded.duration_s,
			overall_bitrate=excluded.overall_bitrate,
			original_language=excluded.original_language,
			scan_time=excluded.scan_time,
			scan_run_id=excluded.scan_run_id,
			needs_rescan=excluded.needs_rescan,
			container_title=excluded.container_title,
			dv_checked=1
	)");
	q.addBindValue(rec.path);
	q.addBindValue(rec.filename);
	q.addBindValue(rec.sizeBytes);
	q.addBindValue(rec.mtimeMs);
	q.addBindValue(rec.createdMs);
	q.addBindValue(rec.container);
	q.addBindValue(rec.durationSec);
	q.addBindValue(rec.overallBitrate);
	q.addBindValue(rec.originalLanguage);
	q.addBindValue(rec.scanTime);
	q.addBindValue(rec.scanRunId > 0 ? QVariant(rec.scanRunId) : QVariant());
	q.addBindValue(rec.needsRescan ? 1 : 0);
	q.addBindValue(rec.containerTitle);

	if (!q.exec()) {
		qWarning() << "upsertFile failed:" << q.lastError().text();
		return std::nullopt;
	}

	// lastInsertId() cannot identify the row here: Qt's SQLite driver maps it to
	// sqlite3_last_insert_rowid(), which is connection-scoped and still holds the
	// rowid of the last genuine INSERT on this connection (scan_runs, streams, …)
	// whenever the upsert takes the DO UPDATE branch. Resolve the id by path.
	QSqlQuery sel(connection());
	sel.prepare("SELECT id FROM files WHERE path=?");
	sel.addBindValue(rec.path);
	if (!sel.exec() || !sel.next())
		return std::nullopt;

	const qint64 id = sel.value(0).toLongLong();
	if (existedBefore)
		emit fileUpdated(id);
	else
		emit fileAdded(id);
	return id;
}

std::optional<FileRecord> DatabaseManager::fileById(qint64 id) const
{
	QSqlQuery q(connection());
	q.prepare("SELECT * FROM files WHERE id=?");
	q.addBindValue(id);
	if (!q.exec() || !q.next())
		return std::nullopt;

	FileRecord r;
	r.id               = q.value("id").toLongLong();
	r.path             = q.value("path").toString();
	r.filename         = q.value("filename").toString();
	r.sizeBytes        = q.value("size_bytes").toLongLong();
	r.mtimeMs          = q.value("mtime_ms").toLongLong();
	r.createdMs        = q.value("created_ms").toLongLong();
	r.container        = q.value("container").toString();
	r.durationSec      = q.value("duration_s").toDouble();
	r.overallBitrate   = q.value("overall_bitrate").toLongLong();
	r.originalLanguage = q.value("original_language").toString();
	r.scanTime         = q.value("scan_time").toLongLong();
	r.scanRunId        = q.value("scan_run_id").toLongLong();
	r.needsRescan      = q.value("needs_rescan").toInt() != 0;
	r.containerTitle   = q.value("container_title").toString();
	r.edition          = q.value("edition").toString();
	r.displayTitle     = q.value("display_title").toString();
	r.displayYear      = q.value("display_year").toInt();
	r.mediaType        = MediaTypes::normalize(q.value("media_type").toString());
	r.ignored          = q.value("ignored").toInt() != 0;
	r.subtitleAttemptedMs = q.value("subtitle_attempted_ms").toLongLong();
	r.hasSceneNfo      = q.value("has_scene_nfo").toInt() != 0;
	r.sceneNfoAttemptedMs = q.value("scene_nfo_attempted_ms").toLongLong();
	return r;
}

QHash<qint64, FileRecord> DatabaseManager::filesByIds(const QList<qint64>& ids) const
{
	QHash<qint64, FileRecord> result;
	if (ids.isEmpty()) return result;

	static constexpr int kMaxInClause = 500;

	auto appendRow = [&result](const QSqlQuery& q) {
		FileRecord r;
		r.id               = q.value("id").toLongLong();
		r.path             = q.value("path").toString();
		r.filename         = q.value("filename").toString();
		r.sizeBytes        = q.value("size_bytes").toLongLong();
		r.mtimeMs          = q.value("mtime_ms").toLongLong();
		r.createdMs        = q.value("created_ms").toLongLong();
		r.container        = q.value("container").toString();
		r.durationSec      = q.value("duration_s").toDouble();
		r.overallBitrate   = q.value("overall_bitrate").toLongLong();
		r.originalLanguage = q.value("original_language").toString();
		r.scanTime         = q.value("scan_time").toLongLong();
		r.scanRunId        = q.value("scan_run_id").toLongLong();
		r.needsRescan      = q.value("needs_rescan").toInt() != 0;
		r.containerTitle   = q.value("container_title").toString();
		r.edition          = q.value("edition").toString();
		r.displayTitle     = q.value("display_title").toString();
		r.displayYear      = q.value("display_year").toInt();
		r.mediaType        = MediaTypes::normalize(q.value("media_type").toString());
		r.ignored          = q.value("ignored").toInt() != 0;
		r.hasSceneNfo      = q.value("has_scene_nfo").toInt() != 0;
		result[r.id] = std::move(r);
	};

	for (int off = 0; off < ids.size(); off += kMaxInClause) {
		const int chunkEnd = qMin(off + kMaxInClause, ids.size());
		QStringList ph;
		ph.reserve(chunkEnd - off);
		for (int i = off; i < chunkEnd; ++i)
			ph << QStringLiteral("?");

		QSqlQuery q(connection());
		q.prepare(QStringLiteral("SELECT * FROM files WHERE id IN (%1)").arg(ph.join(',')));
		for (int i = off; i < chunkEnd; ++i)
			q.addBindValue(ids.at(i));
		if (!q.exec()) continue;

		while (q.next())
			appendRow(q);
	}
	return result;
}

std::optional<FileRecord> DatabaseManager::fileByPath(const QString& path) const
{
	QSqlQuery q(connection());
	q.prepare("SELECT * FROM files WHERE path=?");
	q.addBindValue(path);
	if (!q.exec() || !q.next())
		return std::nullopt;

	FileRecord r;
	r.id               = q.value("id").toLongLong();
	r.path             = q.value("path").toString();
	r.filename         = q.value("filename").toString();
	r.sizeBytes        = q.value("size_bytes").toLongLong();
	r.mtimeMs          = q.value("mtime_ms").toLongLong();
	r.createdMs        = q.value("created_ms").toLongLong();
	r.container        = q.value("container").toString();
	r.durationSec      = q.value("duration_s").toDouble();
	r.overallBitrate   = q.value("overall_bitrate").toLongLong();
	r.originalLanguage = q.value("original_language").toString();
	r.scanTime         = q.value("scan_time").toLongLong();
	r.needsRescan      = q.value("needs_rescan").toInt() != 0;
	r.containerTitle   = q.value("container_title").toString();
	r.edition          = q.value("edition").toString();
	r.displayTitle     = q.value("display_title").toString();
	r.displayYear      = q.value("display_year").toInt();
	r.mediaType        = MediaTypes::normalize(q.value("media_type").toString());
	r.ignored          = q.value("ignored").toInt() != 0;
	r.hasSceneNfo      = q.value("has_scene_nfo").toInt() != 0;
	return r;
}

QList<FileRecord> DatabaseManager::allFiles() const
{
	QList<FileRecord> result;
	QSqlQuery q("SELECT * FROM files ORDER BY filename", connection());
	while (q.next()) {
		FileRecord r;
		r.id               = q.value("id").toLongLong();
		r.path             = q.value("path").toString();
		r.filename         = q.value("filename").toString();
		r.sizeBytes        = q.value("size_bytes").toLongLong();
		r.mtimeMs          = q.value("mtime_ms").toLongLong();
		r.createdMs        = q.value("created_ms").toLongLong();
		r.container        = q.value("container").toString();
		r.durationSec      = q.value("duration_s").toDouble();
		r.overallBitrate   = q.value("overall_bitrate").toLongLong();
		r.originalLanguage = q.value("original_language").toString();
		r.scanTime         = q.value("scan_time").toLongLong();
		r.needsRescan      = q.value("needs_rescan").toInt() != 0;
		r.containerTitle   = q.value("container_title").toString();
		r.edition          = q.value("edition").toString();
		r.displayTitle     = q.value("display_title").toString();
		r.displayYear      = q.value("display_year").toInt();
		r.mediaType        = MediaTypes::normalize(q.value("media_type").toString());
		r.ignored          = q.value("ignored").toInt() != 0;
		r.hasSceneNfo      = q.value("has_scene_nfo").toInt() != 0;
		result.append(r);
	}
	return result;
}

QList<FileRecord> DatabaseManager::filesWithoutAnyJob() const
{
	QList<FileRecord> result;
	QSqlQuery q("SELECT f.* FROM files f "
	            "WHERE NOT EXISTS (SELECT 1 FROM jobs j WHERE j.file_id = f.id) "
	            "ORDER BY f.filename", connection());
	while (q.next()) {
		FileRecord r;
		r.id               = q.value("id").toLongLong();
		r.path             = q.value("path").toString();
		r.filename         = q.value("filename").toString();
		r.sizeBytes        = q.value("size_bytes").toLongLong();
		r.mtimeMs          = q.value("mtime_ms").toLongLong();
		r.createdMs        = q.value("created_ms").toLongLong();
		r.container        = q.value("container").toString();
		r.durationSec      = q.value("duration_s").toDouble();
		r.overallBitrate   = q.value("overall_bitrate").toLongLong();
		r.originalLanguage = q.value("original_language").toString();
		r.scanTime         = q.value("scan_time").toLongLong();
		r.needsRescan      = q.value("needs_rescan").toInt() != 0;
		r.containerTitle   = q.value("container_title").toString();
		r.edition          = q.value("edition").toString();
		r.displayTitle     = q.value("display_title").toString();
		r.displayYear      = q.value("display_year").toInt();
		r.mediaType        = MediaTypes::normalize(q.value("media_type").toString());
		r.ignored          = q.value("ignored").toInt() != 0;
		r.hasSceneNfo      = q.value("has_scene_nfo").toInt() != 0;
		result.append(r);
	}
	return result;
}

QList<FileRecord> DatabaseManager::allFilesPaged(int offset, int limit, int sortOrder) const
{
	QList<FileRecord> result;
	QSqlQuery q(connection());

	QString orderBy;
	bool    needsPosterCacheJoin = false;
	switch (sortOrder) {
	case 1: orderBy = QStringLiteral("f.created_ms DESC");             break; // SortByNewest
	case 2: orderBy = QStringLiteral("f.created_ms ASC");              break; // SortByOldest
	case 3: orderBy = QStringLiteral("f.size_bytes DESC");             break; // SortByLargest
	case 4: orderBy = QStringLiteral("COALESCE(pc.vote_average, 0.0) DESC");
	        needsPosterCacheJoin = true;                               break; // SortByRatingHigh
	case 5: orderBy = QStringLiteral("COALESCE(pc.vote_average, 0.0) ASC");
	        needsPosterCacheJoin = true;                               break; // SortByRatingLow
	case 6: orderBy = QStringLiteral("f.scan_time DESC");              break; // SortByLastScanned
	case 8: orderBy = QStringLiteral("f.display_year DESC");           break; // SortByYearNewest
	case 9: orderBy = QStringLiteral("CASE WHEN f.display_year = 0 THEN 1 ELSE 0 END ASC, "
	                                  "f.display_year ASC");           break; // SortByYearOldest (unknown last)
	case 10: orderBy = QStringLiteral("CASE WHEN COALESCE(pc.premiere_date, '') = '' THEN 1 ELSE 0 END ASC, "
	                                   "pc.premiere_date DESC");
	         needsPosterCacheJoin = true;                              break; // SortByPremiereNewest
	case 11: orderBy = QStringLiteral("CASE WHEN COALESCE(pc.digital_date, '') = '' THEN 1 ELSE 0 END ASC, "
	                                   "pc.digital_date DESC");
	         needsPosterCacheJoin = true;                              break; // SortByDigitalNewest
	case 12: orderBy = QStringLiteral("CASE WHEN COALESCE(pc.physical_date, '') = '' THEN 1 ELSE 0 END ASC, "
	                                   "pc.physical_date DESC");
	         needsPosterCacheJoin = true;                              break; // SortByPhysicalNewest
	default: orderBy = QStringLiteral("f.filename COLLATE NOCASE ASC"); break; // SortByName
	}

	const QString sql = needsPosterCacheJoin
	    ? QStringLiteral("SELECT f.* FROM files f LEFT JOIN poster_cache pc ON pc.file_id = f.id "
	                      "ORDER BY %1 LIMIT ? OFFSET ?").arg(orderBy)
	    : QStringLiteral("SELECT f.* FROM files f ORDER BY %1 LIMIT ? OFFSET ?").arg(orderBy);

	q.prepare(sql);
	q.addBindValue(limit);
	q.addBindValue(offset);
	if (!q.exec()) return result;
	while (q.next()) {
		FileRecord r;
		r.id               = q.value("id").toLongLong();
		r.path             = q.value("path").toString();
		r.filename         = q.value("filename").toString();
		r.sizeBytes        = q.value("size_bytes").toLongLong();
		r.mtimeMs          = q.value("mtime_ms").toLongLong();
		r.createdMs        = q.value("created_ms").toLongLong();
		r.container        = q.value("container").toString();
		r.durationSec      = q.value("duration_s").toDouble();
		r.overallBitrate   = q.value("overall_bitrate").toLongLong();
		r.originalLanguage = q.value("original_language").toString();
		r.scanTime         = q.value("scan_time").toLongLong();
		r.needsRescan      = q.value("needs_rescan").toInt() != 0;
		r.containerTitle   = q.value("container_title").toString();
		r.edition          = q.value("edition").toString();
		r.displayTitle     = q.value("display_title").toString();
		r.displayYear      = q.value("display_year").toInt();
		r.mediaType        = MediaTypes::normalize(q.value("media_type").toString());
		r.ignored          = q.value("ignored").toInt() != 0;
		r.hasSceneNfo      = q.value("has_scene_nfo").toInt() != 0;
		result.append(r);
	}
	return result;
}

QHash<qint64, QList<StreamRecord>> DatabaseManager::streamsForFiles(const QList<qint64>& fileIds) const
{
	QHash<qint64, QList<StreamRecord>> result;
	if (fileIds.isEmpty()) return result;

	static constexpr int kMaxInClause = 500;

	auto appendRow = [&result](const QSqlQuery& q) {
		StreamRecord s;
		s.id                = q.value("id").toLongLong();
		s.fileId            = q.value("file_id").toLongLong();
		s.streamIndex       = q.value("stream_index").toInt();
		s.codecType         = q.value("codec_type").toString();
		s.codecName         = q.value("codec_name").toString();
		s.language          = q.value("language").toString();
		s.title             = q.value("title").toString();
		s.trackType         = q.value("track_type").toString();
		s.typeConfidence    = q.value("type_confidence").toDouble();
		s.channels          = q.value("channels").toInt();
		s.sampleRate        = q.value("sample_rate").toInt();
		s.bitRate           = q.value("bit_rate").toLongLong();
		s.width             = q.value("width").toInt();
		s.height            = q.value("height").toInt();
		s.hdrFormat         = q.value("hdr_format").toString();
		s.maxCll            = q.value("max_cll").toInt();
		s.maxFall           = q.value("max_fall").toInt();
		s.masteringDisplay  = q.value("mastering_display").toString();
		s.isDefault         = q.value("is_default").toInt() != 0;
		s.isForced          = q.value("is_forced").toInt() != 0;
		s.isOriginal        = q.value("is_original").toInt() != 0;
		s.isCommentary      = q.value("is_commentary").toInt() != 0;
		s.isHearingImpaired = q.value("is_hearing_impaired").toInt() != 0;
		s.isVisualImpaired  = q.value("is_visual_impaired").toInt() != 0;
		s.pixelFormat       = q.value("pixel_format").toString();
		s.frameRate         = q.value("frame_rate").toString();
		s.codecLevel        = q.value("codec_level").toString();
		s.codecProfile      = q.value("codec_profile").toString();
		s.extraJson         = q.value("extra_json").toString();
		s.isExternal        = q.value("is_external").toInt() != 0;
		s.externalPath      = q.value("external_path").toString();
		s.dvProfile         = q.value("dv_profile").toInt();
		s.dvBlCompatId      = q.value("dv_bl_compat_id").toInt();
		s.dvElPresent       = q.value("dv_el_present").toInt() != 0;
		s.dvElType          = q.value("dv_el_type").toString();
		s.dvDeepScannedAt   = q.value("dv_deep_scanned_at").toLongLong();
		result[s.fileId].append(s);
	};

	for (int off = 0; off < fileIds.size(); off += kMaxInClause) {
		const int chunkEnd = qMin(off + kMaxInClause, fileIds.size());
		QStringList ph;
		ph.reserve(chunkEnd - off);
		for (int i = off; i < chunkEnd; ++i)
			ph << QStringLiteral("?");

		QSqlQuery q(connection());
		q.setForwardOnly(true);
		q.prepare(QStringLiteral("SELECT * FROM streams WHERE file_id IN (%1) ORDER BY file_id, stream_index")
		          .arg(ph.join(',')));
		for (int i = off; i < chunkEnd; ++i)
			q.addBindValue(fileIds.at(i));
		if (!q.exec()) continue;

		while (q.next())
			appendRow(q);
	}
	return result;
}

// LIKE treats % and _ as wildcards, so a folder name containing either (e.g.
// "Media_A") would also match sibling folders ("MediaXA"). Escape them — and
// the escape character itself — and pair every use with ESCAPE '\'.
static QString likeDirPrefix(const QString& rootPath)
{
	QString norm = QDir::fromNativeSeparators(rootPath);
	norm.replace(QLatin1Char('\\'), QLatin1String("\\\\"));
	norm.replace(QLatin1Char('%'),  QLatin1String("\\%"));
	norm.replace(QLatin1Char('_'),  QLatin1String("\\_"));
	if (!norm.endsWith(QLatin1Char('/')))
		norm += QLatin1Char('/');
	return norm + QLatin1Char('%');
}

QList<FileRecord> DatabaseManager::filesUnderPath(const QString& rootPath) const
{
	QList<FileRecord> result;
	QSqlQuery q(connection());
	const QString prefix = likeDirPrefix(rootPath);
	q.prepare("SELECT id, path, mtime_ms, size_bytes, media_type, ignored FROM files WHERE path LIKE ? ESCAPE '\\'");
	q.addBindValue(prefix);
	if (!q.exec()) return result;
	while (q.next()) {
		FileRecord r;
		r.id        = q.value("id").toLongLong();
		r.path      = q.value("path").toString();
		r.mtimeMs   = q.value("mtime_ms").toLongLong();
		r.sizeBytes = q.value("size_bytes").toLongLong();
		r.mediaType = MediaTypes::normalize(q.value("media_type").toString());
		r.ignored   = q.value("ignored").toInt() != 0;
		result.append(r);
	}
	return result;
}

int DatabaseManager::fileCountInFolder(const QString& folderPath) const
{
	QSqlQuery q(connection());
	const QString prefix = likeDirPrefix(folderPath);
	q.prepare("SELECT COUNT(*) FROM files WHERE path LIKE ? ESCAPE '\\' AND path NOT LIKE ? ESCAPE '\\'");
	q.addBindValue(prefix);
	q.addBindValue(prefix + QStringLiteral("/%"));
	if (!q.exec() || !q.next()) return 0;
	return q.value(0).toInt();
}

QHash<QString, qint64> DatabaseManager::allDirBaselineMtimes() const
{
	QHash<QString, qint64> result;
	QSqlQuery q(connection());
	if (!q.exec("SELECT path, mtime_ms FROM dir_scan_state")) return result;
	while (q.next())
		result.insert(q.value("path").toString(), q.value("mtime_ms").toLongLong());
	return result;
}

void DatabaseManager::touchDirBaseline(const QString& dirPath)
{
	const QString norm = QDir::cleanPath(dirPath);
	const QFileInfo fi(norm);
	QSqlQuery q(connection());
	q.prepare("INSERT INTO dir_scan_state(path, mtime_ms) VALUES(?, ?) "
	          "ON CONFLICT(path) DO UPDATE SET mtime_ms=excluded.mtime_ms");
	q.addBindValue(norm);
	q.addBindValue(fi.exists() ? fi.lastModified().toMSecsSinceEpoch() : 0);
	if (!q.exec())
		qWarning() << "touchDirBaseline failed:" << q.lastError().text();
}

void DatabaseManager::updateSubtitleAttempted(qint64 fileId, qint64 epochMs)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE files SET subtitle_attempted_ms=? WHERE id=?");
	q.addBindValue(epochMs);
	q.addBindValue(fileId);
	if (!q.exec())
		qWarning() << "updateSubtitleAttempted failed:" << q.lastError().text();
}

void DatabaseManager::updateSceneNfoAttempted(qint64 fileId, qint64 epochMs)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE files SET scene_nfo_attempted_ms=? WHERE id=?");
	q.addBindValue(epochMs);
	q.addBindValue(fileId);
	if (!q.exec())
		qWarning() << "updateSceneNfoAttempted failed:" << q.lastError().text();
}

int DatabaseManager::fileCount() const
{
	QSqlQuery q(connection());
	q.exec("SELECT COUNT(*) FROM files");
	return q.next() ? q.value(0).toInt() : 0;
}

int DatabaseManager::fileCountUnderPath(const QString& rootPath) const
{
	QSqlQuery q(connection());
	const QString prefix = likeDirPrefix(rootPath);
	q.prepare("SELECT COUNT(*) FROM files WHERE path LIKE ? ESCAPE '\\'");
	q.addBindValue(prefix);
	if (q.exec() && q.next())
		return q.value(0).toInt();
	return 0;
}

int DatabaseManager::removeFilesUnderPath(const QString& rootPath)
{
	const QString prefix = likeDirPrefix(rootPath);

	// jobs.file_id has no ON DELETE CASCADE, so any file that's ever had a job
	// (proposed/queued/done/etc.) would otherwise abort the whole DELETE FROM files
	// below under foreign_keys=ON — SQLite rolls back the entire statement on the
	// first constraint violation, not just the offending row.
	QSqlQuery delJobs(connection());
	delJobs.prepare("DELETE FROM jobs WHERE file_id IN (SELECT id FROM files WHERE path LIKE ? ESCAPE '\\')");
	delJobs.addBindValue(prefix);
	if (!delJobs.exec())
		qWarning() << "removeFilesUnderPath: failed to delete jobs:" << delJobs.lastError().text();

	QSqlQuery q(connection());
	q.prepare("DELETE FROM files WHERE path LIKE ? ESCAPE '\\'");
	q.addBindValue(prefix);
	if (!q.exec()) {
		qWarning() << "removeFilesUnderPath: failed to delete files:" << q.lastError().text();
		return 0;
	}
	return q.numRowsAffected();
}

bool DatabaseManager::deleteFile(qint64 fileId)
{
	// Same FK hazard as removeFilesUnderPath() above, for the single-file case.
	// Never touch a job that's actively running — deleting out from under it would
	// let its completion handler reference a file row that's already gone.
	QSqlQuery delJobs(connection());
	delJobs.prepare("DELETE FROM jobs WHERE file_id=? AND status != 'running'");
	delJobs.addBindValue(fileId);
	if (!delJobs.exec())
		qWarning() << "deleteFile: failed to delete jobs for file" << fileId << ":" << delJobs.lastError().text();

	QSqlQuery q(connection());
	q.prepare("DELETE FROM files WHERE id=?");
	q.addBindValue(fileId);
	const bool ok = q.exec();
	if (!ok)
		qWarning() << "deleteFile: failed to delete file" << fileId << ":" << q.lastError().text();
	if (ok)
		emit fileDeleted(fileId);
	return ok;
}

void DatabaseManager::updateFilePath(qint64 fileId, const QString& newPath, const QString& newFilename)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE files SET path=?, filename=? WHERE id=?");
	q.addBindValue(newPath);
	q.addBindValue(newFilename);
	q.addBindValue(fileId);
	if (!q.exec())
		qWarning() << "updateFilePath failed:" << q.lastError().text();
}

// ── Streams ───────────────────────────────────────────────────────────────────

namespace {

bool deleteStreamsOnDb(const QSqlDatabase& db, qint64 fileId)
{
	QSqlQuery q(db);
	q.prepare("DELETE FROM streams WHERE file_id=?");
	q.addBindValue(fileId);
	return q.exec();
}

} // namespace

bool DatabaseManager::insertStreams(qint64 fileId, const QList<StreamRecord>& streams)
{
	auto db = connection();
	if (!db.isValid() || !db.isOpen())
		return false;

	QSqlQuery ins(db);
	ins.prepare(R"(
		INSERT INTO streams(file_id, stream_index, codec_type, codec_name, language, title,
			track_type, type_confidence, channels, sample_rate, bit_rate, width, height,
			hdr_format, max_cll, max_fall, mastering_display,
			is_default, is_forced, is_original, is_commentary,
			is_hearing_impaired, is_visual_impaired,
			pixel_format, frame_rate, codec_level, codec_profile, extra_json,
			is_external, external_path, dv_profile, dv_bl_compat_id, dv_el_present,
			dv_el_type, dv_deep_scanned_at)
		VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)
	)");

	if (!db.transaction()) {
		qWarning() << "insertStreams: could not start transaction for file" << fileId
		           << "—" << db.lastError().text();
		return false;
	}

	// A rescan deletes and re-inserts every row for this file from fresh ffprobe
	// output, which knows nothing about a prior "Deep Scan for FEL/MEL" result —
	// carry it forward (by stream_index) so re-scanning a file doesn't silently
	// discard it.
	QHash<int, QPair<QString, qint64>> preservedDvElType;
	{
		QSqlQuery pq(db);
		pq.prepare("SELECT stream_index, dv_el_type, dv_deep_scanned_at FROM streams "
		           "WHERE file_id=? AND dv_deep_scanned_at > 0");
		pq.addBindValue(fileId);
		if (pq.exec()) {
			while (pq.next())
				preservedDvElType.insert(pq.value(0).toInt(),
					{pq.value(1).toString(), pq.value(2).toLongLong()});
		}
	}

	if (!deleteStreamsOnDb(db, fileId)) {
		qWarning() << "insertStreams delete failed";
		db.rollback();
		return false;
	}

	for (const auto& s : streams) {
		ins.addBindValue(fileId);
		ins.addBindValue(s.streamIndex);
		ins.addBindValue(s.codecType);
		ins.addBindValue(s.codecName);
		ins.addBindValue(s.language);
		ins.addBindValue(s.title);
		ins.addBindValue(s.trackType);
		ins.addBindValue(s.typeConfidence);
		ins.addBindValue(s.channels);
		ins.addBindValue(s.sampleRate);
		ins.addBindValue(s.bitRate);
		ins.addBindValue(s.width);
		ins.addBindValue(s.height);
		ins.addBindValue(s.hdrFormat);
		ins.addBindValue(s.maxCll);
		ins.addBindValue(s.maxFall);
		ins.addBindValue(s.masteringDisplay);
		ins.addBindValue(s.isDefault ? 1 : 0);
		ins.addBindValue(s.isForced ? 1 : 0);
		ins.addBindValue(s.isOriginal ? 1 : 0);
		ins.addBindValue(s.isCommentary ? 1 : 0);
		ins.addBindValue(s.isHearingImpaired ? 1 : 0);
		ins.addBindValue(s.isVisualImpaired ? 1 : 0);
		ins.addBindValue(s.pixelFormat);
		ins.addBindValue(s.frameRate);
		ins.addBindValue(s.codecLevel);
		ins.addBindValue(s.codecProfile);
		ins.addBindValue(s.extraJson);
		ins.addBindValue(s.isExternal ? 1 : 0);
		ins.addBindValue(s.externalPath);
		ins.addBindValue(s.dvProfile);
		ins.addBindValue(s.dvBlCompatId);
		ins.addBindValue(s.dvElPresent ? 1 : 0);
		const auto preserved = preservedDvElType.value(s.streamIndex);
		ins.addBindValue(preserved.first);
		ins.addBindValue(preserved.second);
		if (!ins.exec()) {
			qWarning() << "insertStreams row failed:" << ins.lastError().text();
			db.rollback();
			return false;
		}
	}
	if (!db.commit()) {
		qWarning() << "insertStreams: commit failed for file" << fileId
		           << "—" << db.lastError().text();
		return false;
	}
	return true;
}

bool DatabaseManager::deleteStreamsForFile(qint64 fileId)
{
	const auto db = connection();
	if (!db.isValid() || !db.isOpen())
		return false;
	return deleteStreamsOnDb(db, fileId);
}

bool DatabaseManager::updateStreamExternalInfo(qint64 fileId, int streamIndex,
                                                const QString& language, const QString& externalPath)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE streams SET language=?, external_path=? WHERE file_id=? AND stream_index=?");
	q.addBindValue(language);
	q.addBindValue(externalPath);
	q.addBindValue(fileId);
	q.addBindValue(streamIndex);
	return q.exec();
}

bool DatabaseManager::updateStreamFlag(qint64 fileId, int streamIndex, const QString& flag, bool value)
{
	QString column;
	if (flag == QLatin1String("default"))       column = QStringLiteral("is_default");
	else if (flag == QLatin1String("forced"))   column = QStringLiteral("is_forced");
	else if (flag == QLatin1String("original")) column = QStringLiteral("is_original");
	else return false;

	QSqlQuery q(connection());
	q.prepare(QStringLiteral("UPDATE streams SET %1=? WHERE file_id=? AND stream_index=?").arg(column));
	q.addBindValue(value ? 1 : 0);
	q.addBindValue(fileId);
	q.addBindValue(streamIndex);
	return q.exec();
}

bool DatabaseManager::updateStreamLanguageInternal(qint64 fileId, int streamIndex, const QString& language)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE streams SET language=? WHERE file_id=? AND stream_index=?");
	q.addBindValue(language);
	q.addBindValue(fileId);
	q.addBindValue(streamIndex);
	return q.exec();
}

bool DatabaseManager::updateDolbyVisionElType(qint64 fileId, int streamIndex,
                                               const QString& elType, qint64 scannedAt)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE streams SET dv_el_type=?, dv_deep_scanned_at=? WHERE file_id=? AND stream_index=?");
	q.addBindValue(elType);
	q.addBindValue(scannedAt);
	q.addBindValue(fileId);
	q.addBindValue(streamIndex);
	return q.exec();
}

QList<StreamRecord> DatabaseManager::streamsForFile(qint64 fileId) const
{
	QList<StreamRecord> result;
	QSqlQuery q(connection());
	q.prepare("SELECT * FROM streams WHERE file_id=? ORDER BY stream_index");
	q.addBindValue(fileId);
	if (!q.exec()) return result;

	while (q.next()) {
		StreamRecord s;
		s.id                = q.value("id").toLongLong();
		s.fileId            = q.value("file_id").toLongLong();
		s.streamIndex       = q.value("stream_index").toInt();
		s.codecType         = q.value("codec_type").toString();
		s.codecName         = q.value("codec_name").toString();
		s.language          = q.value("language").toString();
		s.title             = q.value("title").toString();
		s.trackType         = q.value("track_type").toString();
		s.typeConfidence    = q.value("type_confidence").toDouble();
		s.channels          = q.value("channels").toInt();
		s.sampleRate        = q.value("sample_rate").toInt();
		s.bitRate           = q.value("bit_rate").toLongLong();
		s.width             = q.value("width").toInt();
		s.height            = q.value("height").toInt();
		s.hdrFormat         = q.value("hdr_format").toString();
		s.maxCll            = q.value("max_cll").toInt();
		s.maxFall           = q.value("max_fall").toInt();
		s.masteringDisplay  = q.value("mastering_display").toString();
		s.isDefault         = q.value("is_default").toInt() != 0;
		s.isForced          = q.value("is_forced").toInt() != 0;
		s.isOriginal        = q.value("is_original").toInt() != 0;
		s.isCommentary      = q.value("is_commentary").toInt() != 0;
		s.isHearingImpaired = q.value("is_hearing_impaired").toInt() != 0;
		s.isVisualImpaired  = q.value("is_visual_impaired").toInt() != 0;
		s.pixelFormat       = q.value("pixel_format").toString();
		s.frameRate         = q.value("frame_rate").toString();
		s.codecLevel        = q.value("codec_level").toString();
		s.codecProfile      = q.value("codec_profile").toString();
		s.extraJson         = q.value("extra_json").toString();
		s.isExternal        = q.value("is_external").toInt() != 0;
		s.externalPath      = q.value("external_path").toString();
		s.dvProfile         = q.value("dv_profile").toInt();
		s.dvBlCompatId      = q.value("dv_bl_compat_id").toInt();
		s.dvElPresent       = q.value("dv_el_present").toInt() != 0;
		s.dvElType          = q.value("dv_el_type").toString();
		s.dvDeepScannedAt   = q.value("dv_deep_scanned_at").toLongLong();
		result.append(s);
	}
	return result;
}

QHash<qint64, QList<StreamRecord>> DatabaseManager::allStreamsGrouped() const
{
	QHash<qint64, QList<StreamRecord>> result;
	QSqlQuery q(connection());
	q.exec("SELECT * FROM streams ORDER BY file_id, stream_index");
	while (q.next()) {
		StreamRecord s;
		s.id                = q.value("id").toLongLong();
		s.fileId            = q.value("file_id").toLongLong();
		s.streamIndex       = q.value("stream_index").toInt();
		s.codecType         = q.value("codec_type").toString();
		s.codecName         = q.value("codec_name").toString();
		s.language          = q.value("language").toString();
		s.title             = q.value("title").toString();
		s.trackType         = q.value("track_type").toString();
		s.typeConfidence    = q.value("type_confidence").toDouble();
		s.channels          = q.value("channels").toInt();
		s.sampleRate        = q.value("sample_rate").toInt();
		s.bitRate           = q.value("bit_rate").toLongLong();
		s.width             = q.value("width").toInt();
		s.height            = q.value("height").toInt();
		s.hdrFormat         = q.value("hdr_format").toString();
		s.maxCll            = q.value("max_cll").toInt();
		s.maxFall           = q.value("max_fall").toInt();
		s.masteringDisplay  = q.value("mastering_display").toString();
		s.isDefault         = q.value("is_default").toInt() != 0;
		s.isForced          = q.value("is_forced").toInt() != 0;
		s.isOriginal        = q.value("is_original").toInt() != 0;
		s.isCommentary      = q.value("is_commentary").toInt() != 0;
		s.isHearingImpaired = q.value("is_hearing_impaired").toInt() != 0;
		s.isVisualImpaired  = q.value("is_visual_impaired").toInt() != 0;
		s.pixelFormat       = q.value("pixel_format").toString();
		s.frameRate         = q.value("frame_rate").toString();
		s.codecLevel        = q.value("codec_level").toString();
		s.codecProfile      = q.value("codec_profile").toString();
		s.extraJson         = q.value("extra_json").toString();
		s.isExternal        = q.value("is_external").toInt() != 0;
		s.externalPath      = q.value("external_path").toString();
		s.dvProfile         = q.value("dv_profile").toInt();
		s.dvBlCompatId      = q.value("dv_bl_compat_id").toInt();
		s.dvElPresent       = q.value("dv_el_present").toInt() != 0;
		s.dvElType          = q.value("dv_el_type").toString();
		s.dvDeepScannedAt   = q.value("dv_deep_scanned_at").toLongLong();
		result[s.fileId].append(s);
	}
	return result;
}

// ── Stream overrides ──────────────────────────────────────────────────────────

void DatabaseManager::setStreamForcedRemoval(qint64 fileId, int streamIndex, bool forced)
{
	QSqlQuery q(connection());
	if (forced) {
		q.prepare("INSERT OR IGNORE INTO stream_overrides (file_id, stream_index) VALUES (?, ?)");
		q.addBindValue(fileId);
		q.addBindValue(streamIndex);
	} else {
		q.prepare("DELETE FROM stream_overrides WHERE file_id = ? AND stream_index = ?");
		q.addBindValue(fileId);
		q.addBindValue(streamIndex);
	}
	if (!q.exec())
		qWarning() << "[ForcedRemoval] setStreamForcedRemoval failed:" << q.lastError().text()
		           << "fileId=" << fileId << "streamIndex=" << streamIndex << "forced=" << forced;
	else
		qDebug() << "[ForcedRemoval] DB write OK fileId=" << fileId << "streamIndex=" << streamIndex << "forced=" << forced;
}

QHash<qint64, QSet<int>> DatabaseManager::allStreamForcedRemovals() const
{
	QHash<qint64, QSet<int>> result;
	QSqlQuery q(connection());
	if (!q.exec("SELECT file_id, stream_index FROM stream_overrides"))
		qWarning() << "[ForcedRemoval] allStreamForcedRemovals SELECT failed:" << q.lastError().text();
	while (q.next())
		result[q.value(0).toLongLong()].insert(q.value(1).toInt());
	return result;
}

void DatabaseManager::clearStreamForcedRemovals(qint64 fileId)
{
	QSqlQuery q(connection());
	q.prepare("DELETE FROM stream_overrides WHERE file_id = ?");
	q.addBindValue(fileId);
	q.exec();
}

// ── Jobs ──────────────────────────────────────────────────────────────────────

bool DatabaseManager::hasActiveJobForFile(qint64 fileId) const
{
	QSqlQuery q(connection());
	q.prepare("SELECT 1 FROM jobs WHERE file_id=? AND status IN ('proposed','queued','running') LIMIT 1");
	q.addBindValue(fileId);
	return q.exec() && q.next();
}

std::optional<JobRecord> DatabaseManager::activeJobForFile(qint64 fileId) const
{
	QSqlQuery q(connection());
	q.prepare("SELECT * FROM jobs WHERE file_id=? AND status IN ('proposed','queued','running') ORDER BY created_at DESC LIMIT 1");
	q.addBindValue(fileId);
	if (!q.exec() || !q.next()) return std::nullopt;
	JobRecord j;
	j.id                  = q.value("id").toLongLong();
	j.fileId              = q.value("file_id").toLongLong();
	j.status              = q.value("status").toString();
	j.jobType             = q.value("job_type").toString();
	j.commandArgsJson     = q.value("command_args_json").toString();
	j.summary             = q.value("summary").toString();
	j.dryRun              = q.value("dry_run").toInt() != 0;
	j.createdAt           = q.value("created_at").toLongLong();
	j.startedAt           = q.value("started_at").toLongLong();
	j.finishedAt          = q.value("finished_at").toLongLong();
	j.resultCode          = q.value("result_code").toInt();
	j.outputLog              = q.value("output_log").toString();
	j.savedBytes             = q.value("saved_bytes").toLongLong();
	j.estimatedSavedBytes    = q.value("estimated_saved_bytes").toLongLong();
	j.descriptionText        = q.value("description_text").toString();
	j.originalStreamsJson    = q.value("original_streams_json").toString();
	j.flagChangesJson        = q.value("flag_changes_json").toString();
	j.sidecarDeletionsJson   = q.value("sidecar_deletions_json").toString();
	j.streamEstimatesJson    = q.value("stream_estimates_json").toString();
	return j;
}

qint64 DatabaseManager::insertJob(const JobRecord& job)
{
	// Ignored library files must not grow the queue. Callers treat a negative
	// return as "no job created".
	if (job.fileId > 0) {
		QSqlQuery ignored(connection());
		ignored.prepare("SELECT ignored FROM files WHERE id=?");
		ignored.addBindValue(job.fileId);
		if (ignored.exec() && ignored.next() && ignored.value(0).toInt() != 0)
			return -1;
	}

	QSqlQuery q(connection());
	q.prepare(R"(
		INSERT INTO jobs(file_id, status, job_type, command_args_json,
						 summary, dry_run, created_at, description_text, original_streams_json,
						 saved_bytes, estimated_saved_bytes, flag_changes_json, sidecar_deletions_json,
						 stream_estimates_json)
		VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)
	)");
	q.addBindValue(job.fileId > 0 ? QVariant(job.fileId) : QVariant());
	q.addBindValue(job.status.isEmpty() ? "proposed" : job.status);
	q.addBindValue(job.jobType.isEmpty() ? "remux" : job.jobType);
	q.addBindValue(job.commandArgsJson);
	q.addBindValue(job.summary);
	q.addBindValue(job.dryRun ? 1 : 0);
	q.addBindValue(QDateTime::currentSecsSinceEpoch());
	q.addBindValue(job.descriptionText);
	q.addBindValue(job.originalStreamsJson);
	q.addBindValue(job.savedBytes);           // estimate at creation; overwritten on completion
	q.addBindValue(job.estimatedSavedBytes);  // set at creation; refreshed via updateJobEstimate() on manual track toggle
	q.addBindValue(job.flagChangesJson);
	q.addBindValue(job.sidecarDeletionsJson);
	q.addBindValue(job.streamEstimatesJson);
	if (!q.exec()) {
		qWarning() << "insertJob failed:" << q.lastError().text();
		return -1;
	}
	return q.lastInsertId().toLongLong();
}

bool DatabaseManager::updateJobStatus(qint64 jobId, const QString& status, int resultCode, const QString& log)
{
	QSqlQuery q(connection());
	if (status == "running") {
		q.prepare("UPDATE jobs SET status=?, started_at=? WHERE id=?");
		q.addBindValue(status);
		q.addBindValue(QDateTime::currentSecsSinceEpoch());
		q.addBindValue(jobId);
	} else {
		q.prepare("UPDATE jobs SET status=?, finished_at=?, result_code=?, output_log=? WHERE id=?");
		q.addBindValue(status);
		q.addBindValue(QDateTime::currentSecsSinceEpoch());
		q.addBindValue(resultCode);
		q.addBindValue(log);
		q.addBindValue(jobId);
	}
	const bool ok = q.exec();
	if (ok) {
		emit jobStatusChanged(jobId, status);
		if (status == QLatin1String("done")) {
			// Keep only the most-recent done job per file — drop all older ones now.
			QSqlQuery prune(connection());
			prune.prepare(
				"DELETE FROM jobs WHERE status='done'"
				" AND file_id=(SELECT file_id FROM jobs WHERE id=?)"
				" AND id!=?");
			prune.addBindValue(jobId);
			prune.addBindValue(jobId);
			prune.exec();
		}
	}
	return ok;
}

bool DatabaseManager::updateJobSavedBytes(qint64 jobId, qint64 savedBytes)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE jobs SET saved_bytes=? WHERE id=?");
	q.addBindValue(savedBytes);
	q.addBindValue(jobId);
	return q.exec();
}

bool DatabaseManager::updateJobEstimate(qint64 jobId, qint64 estimatedSavedBytes, const QString& streamEstimatesJson)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE jobs SET estimated_saved_bytes=?, stream_estimates_json=? WHERE id=?");
	q.addBindValue(estimatedSavedBytes);
	q.addBindValue(streamEstimatesJson);
	q.addBindValue(jobId);
	return q.exec();
}

void DatabaseManager::updateCalibrationFromJob(qint64 jobId)
{
	const auto jobOpt = jobById(jobId);
	if (!jobOpt) return;
	const JobRecord& job = *jobOpt;
	if (job.savedBytes <= 0 || job.estimatedSavedBytes <= 0) return;
	if (job.streamEstimatesJson.isEmpty()) return;

	const QJsonArray tracks = QJsonDocument::fromJson(job.streamEstimatesJson.toUtf8()).array();
	if (tracks.isEmpty()) return;

	// Isolate the error attributable to fallback-estimated tracks specifically, rather
	// than using the whole-job ratio (savedBytes / estimatedSavedBytes) as before.
	// Declared-bitrate tracks already have a real ffprobe bitrate and estimate very
	// close to their actual size — mixing their (accurate) contribution into a
	// whole-job ratio dilutes the fallback-specific error, sometimes drastically: a
	// job removing one exactly-estimated 232 MB AC3 track alongside 26 fallback-
	// estimated PGS subtitle tracks measured a whole-job ratio of 0.31, while the
	// subtitle-only portion was actually 0.18 once the accurate audio track's
	// contribution is factored out (job 4815). One ratio per job is still an
	// approximation when a job mixes several different fallback formats, but no
	// longer contaminated by any declared-bitrate tracks removed alongside them.
	double declaredEstimated       = 0.0;
	double fallbackEstimatedTotal  = 0.0;
	for (const QJsonValue& v : tracks) {
		const QJsonObject obj     = v.toObject();
		const qint64 estBytes     = obj[QStringLiteral("estimatedBytes")].toVariant().toLongLong();
		const bool usedFallback   = obj[QStringLiteral("declaredBitrate")].toVariant().toLongLong() == 0;
		if (usedFallback) fallbackEstimatedTotal += estBytes;
		else              declaredEstimated      += estBytes;
	}
	if (fallbackEstimatedTotal <= 0.0) return; // nothing fallback-estimated to calibrate

	const double actualFallbackPortion = qMax(0.0,
	    static_cast<double>(job.savedBytes) - declaredEstimated);
	const double ratio = actualFallbackPortion / fallbackEstimatedTotal;

	QSqlQuery q(connection());
	q.prepare(R"(
		INSERT INTO codec_calibration(codec_name, codec_type, used_fallback,
		                              sample_count, sum_ratio, sum_sq_ratio)
		VALUES(?, ?, ?, 1, ?, ?)
		ON CONFLICT(codec_name, used_fallback) DO UPDATE SET
			sample_count = sample_count + 1,
			sum_ratio    = sum_ratio    + excluded.sum_ratio,
			sum_sq_ratio = sum_sq_ratio + excluded.sum_sq_ratio
	)");

	for (const QJsonValue& v : tracks) {
		const QJsonObject obj      = v.toObject();
		const QString codecName    = obj[QStringLiteral("codecName")].toString();
		const QString codecType    = obj[QStringLiteral("codecType")].toString();
		const QString codecProfile = obj[QStringLiteral("codecProfile")].toString();
		const int usedFallback     = obj[QStringLiteral("declaredBitrate")].toVariant().toLongLong() == 0 ? 1 : 0;

		// Group by exact format (AC3, AAC, DTS, DTS-HD MA, ...), not just codec_name —
		// ffprobe reports the same codec_name ("dts") for both plain DTS and DTS-HD
		// MA/HRA, which use very different fallback constants (codecProfile is what
		// actually distinguishes them). One row per real format keeps the calibration
		// report readable and each format's accuracy independently visible; the shared
		// FallbackBps constant they may resolve to is only relevant when suggesting
		// an actual code change (see fallbackBpsKey()), not for storage/display here.
		const QString key = Mc::calibrationFormatKey(codecName, codecType, codecProfile);
		if (key.isEmpty()) continue;   // e.g. video — no fallback ever applies

		// Declared-bitrate tracks already have a real ffprobe bitrate, so they aren't
		// the source of estimation error — attributing this job's whole-job ratio to
		// them would contaminate their calibration bucket with error that actually
		// belongs to a different (fallback) track removed in the same job.
		if (!usedFallback) continue;

		q.addBindValue(key);
		q.addBindValue(codecType);
		q.addBindValue(usedFallback);
		q.addBindValue(ratio);
		q.addBindValue(ratio * ratio);
		if (!q.exec())
			qWarning() << "updateCalibrationFromJob failed:" << q.lastError().text();
	}
}

QList<Mc::CalibrationEntry> DatabaseManager::calibrationReport() const
{
	QList<Mc::CalibrationEntry> result;
	QSqlQuery q(connection());
	q.exec(R"(
		SELECT codec_name, codec_type, used_fallback, sample_count,
		       sum_ratio / sample_count AS avg_ratio,
		       CASE WHEN sample_count > 1
		            THEN SQRT(MAX(0.0,
		                 sum_sq_ratio / sample_count
		                 - (sum_ratio / sample_count) * (sum_ratio / sample_count)))
		            ELSE 0.0 END AS std_dev_ratio
		FROM codec_calibration
		ORDER BY codec_type, codec_name, used_fallback
	)");
	while (q.next()) {
		Mc::CalibrationEntry e;
		e.codecName    = q.value("codec_name").toString();
		e.codecType    = q.value("codec_type").toString();
		e.usedFallback = q.value("used_fallback").toInt() != 0;
		e.sampleCount  = q.value("sample_count").toInt();
		e.avgRatio     = q.value("avg_ratio").toDouble();
		e.stdDevRatio  = q.value("std_dev_ratio").toDouble();
		result.append(e);
	}
	return result;
}

void DatabaseManager::clearCalibration(const QStringList& codecNames)
{
	QSqlQuery q(connection());
	if (codecNames.isEmpty()) {
		q.exec("DELETE FROM codec_calibration");
		return;
	}
	QStringList placeholders;
	for (int i = 0; i < codecNames.size(); ++i) placeholders << QStringLiteral("?");
	q.prepare(QStringLiteral("DELETE FROM codec_calibration WHERE used_fallback=1 AND codec_name IN (%1)")
	          .arg(placeholders.join(QLatin1Char(','))));
	for (const QString& name : codecNames) q.addBindValue(name);
	if (!q.exec())
		qWarning() << "clearCalibration failed:" << q.lastError().text();
}

void DatabaseManager::recomputeAllCalibration()
{
	QSqlQuery clear(connection());
	clear.exec("DELETE FROM codec_calibration");

	QSqlQuery ids(connection());
	ids.exec("SELECT id FROM jobs WHERE status='done' AND saved_bytes>0"
	         " AND estimated_saved_bytes>0 AND stream_estimates_json != ''");
	QList<qint64> jobIds;
	while (ids.next()) jobIds << ids.value(0).toLongLong();

	for (qint64 id : jobIds)
		updateCalibrationFromJob(id);
}

bool DatabaseManager::updateJobType(qint64 jobId, const QString& jobType)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE jobs SET job_type=? WHERE id=? AND status IN ('proposed','queued')");
	q.addBindValue(jobType);
	q.addBindValue(jobId);
	return q.exec();
}

bool DatabaseManager::updateJobCommandArgs(qint64 jobId, const QString& commandArgsJson)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE jobs SET command_args_json=? WHERE id=? AND status IN ('proposed','queued')");
	q.addBindValue(commandArgsJson);
	q.addBindValue(jobId);
	return q.exec();
}

bool DatabaseManager::updateJobFlagChanges(qint64 jobId, const QString& flagChangesJson)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE jobs SET flag_changes_json=? WHERE id=? AND status IN ('proposed','queued')");
	q.addBindValue(flagChangesJson);
	q.addBindValue(jobId);
	return q.exec();
}

bool DatabaseManager::updateJobSidecarDeletions(qint64 jobId, const QString& sidecarDeletionsJson)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE jobs SET sidecar_deletions_json=? WHERE id=? AND status IN ('proposed','queued')");
	q.addBindValue(sidecarDeletionsJson);
	q.addBindValue(jobId);
	return q.exec();
}

bool DatabaseManager::updateJobOriginalStreams(qint64 jobId, const QString& originalStreamsJson)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE jobs SET original_streams_json=? WHERE id=?");
	q.addBindValue(originalStreamsJson);
	q.addBindValue(jobId);
	return q.exec();
}

bool DatabaseManager::updateJobSummary(qint64 jobId, const QString& summary)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE jobs SET summary=? WHERE id=? AND status IN ('proposed','queued')");
	q.addBindValue(summary);
	q.addBindValue(jobId);
	return q.exec();
}

bool DatabaseManager::deleteJob(qint64 jobId)
{
	QSqlQuery q(connection());
	q.prepare("DELETE FROM jobs WHERE id=?");
	q.addBindValue(jobId);
	return q.exec();
}

bool DatabaseManager::deleteJobsBatch(const QList<qint64>& jobIds)
{
	if (jobIds.isEmpty()) return true;
	auto db = connection();
	db.transaction();
	QSqlQuery q(db);
	q.prepare("DELETE FROM jobs WHERE id=?");
	for (qint64 id : jobIds) {
		q.addBindValue(id);
		if (!q.exec()) { db.rollback(); return false; }
	}
	return db.commit();
}

bool DatabaseManager::clearJobsByStatus(const QString& status)
{
	QSqlQuery q(connection());
	q.prepare("DELETE FROM jobs WHERE status=?");
	q.addBindValue(status);
	return q.exec();
}

bool DatabaseManager::promoteJobsToQueued(const QList<qint64>& jobIds)
{
	if (jobIds.isEmpty()) return true;
	connection().transaction();
	QSqlQuery q(connection());
	q.prepare("UPDATE jobs SET status='queued' WHERE id=? AND status='proposed'");
	for (qint64 id : jobIds) {
		q.addBindValue(id);
		if (!q.exec()) { connection().rollback(); return false; }
		emit jobStatusChanged(id, "queued");
	}
	connection().commit();
	return true;
}

bool DatabaseManager::requeueRunningJobs(const QList<qint64>& jobIds)
{
	if (jobIds.isEmpty()) return true;
	auto db = connection();
	db.transaction();
	QSqlQuery q(db);
	q.prepare("UPDATE jobs SET status='queued', started_at=NULL, finished_at=NULL, "
	          "result_code=NULL, output_log=NULL WHERE id=? AND status='running'");
	for (qint64 id : jobIds) {
		q.addBindValue(id);
		if (!q.exec()) { db.rollback(); return false; }
		emit jobStatusChanged(id, "queued");
	}
	return db.commit();
}

bool DatabaseManager::requeueFailedJobs(const QList<qint64>& jobIds)
{
	if (jobIds.isEmpty()) return true;
	auto db = connection();
	db.transaction();
	QSqlQuery q(db);
	q.prepare("UPDATE jobs SET status='queued', started_at=NULL, finished_at=NULL, "
	          "result_code=NULL, output_log=NULL WHERE id=? AND status='failed'");
	for (qint64 id : jobIds) {
		q.addBindValue(id);
		if (!q.exec()) { db.rollback(); return false; }
		emit jobStatusChanged(id, "queued");
	}
	return db.commit();
}

bool DatabaseManager::recoverRunningJobs()
{
	QSqlQuery q(connection());
	// Both 'running' and 'needs_review' mean the app was closed mid-job.
	// The .tmp file (if any) is orphaned on disk — mark as failed so user can retry.
	q.prepare("UPDATE jobs SET status='failed', finished_at=UNIXEPOCH(), result_code=-1 "
	          "WHERE status IN ('running', 'needs_review')");
	return q.exec();
}

bool DatabaseManager::updateFileOriginalLanguage(qint64 fileId, const QString& lang)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE files SET original_language=? WHERE id=?");
	q.addBindValue(lang);
	q.addBindValue(fileId);
	return q.exec();
}

bool DatabaseManager::updateDisplayTitle(qint64 fileId, const QString& title, int year)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE files SET display_title=?, display_year=? WHERE id=?");
	q.addBindValue(title);
	q.addBindValue(year);
	q.addBindValue(fileId);
	return q.exec();
}

bool DatabaseManager::updateOriginalTitle(qint64 fileId, const QString& title)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE files SET original_title=? WHERE id=?");
	q.addBindValue(title);
	q.addBindValue(fileId);
	return q.exec();
}

QString DatabaseManager::originalTitleForFile(qint64 fileId) const
{
	QSqlQuery q(connection());
	q.prepare("SELECT COALESCE(original_title, '') FROM files WHERE id=?");
	q.addBindValue(fileId);
	if (!q.exec() || !q.next()) return {};
	return q.value(0).toString();
}

bool DatabaseManager::updateMediaType(qint64 fileId, const QString& mediaType)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE files SET media_type=? WHERE id=?");
	q.addBindValue(MediaTypes::normalize(mediaType));
	q.addBindValue(fileId);
	return q.exec();
}

QList<FileRecord> DatabaseManager::filesNeedingEditionCheck() const
{
	QList<FileRecord> result;
	QSqlQuery q(connection());
	q.exec("SELECT id, filename, container_title FROM files "
	       "WHERE edition_checked = 0 AND COALESCE(ignored, 0) = 0");
	while (q.next()) {
		FileRecord r;
		r.id             = q.value(0).toLongLong();
		r.filename       = q.value(1).toString();
		r.containerTitle = q.value(2).toString();
		result.append(r);
	}
	return result;
}

QList<FileRecord> DatabaseManager::filesNeedingDvCheck() const
{
	QList<FileRecord> result;
	QSqlQuery q(connection());
	q.exec("SELECT id, path FROM files WHERE dv_checked = 0 AND COALESCE(ignored, 0) = 0");
	while (q.next()) {
		FileRecord r;
		r.id   = q.value(0).toLongLong();
		r.path = q.value(1).toString();
		result.append(r);
	}
	return result;
}

bool DatabaseManager::markDvChecked(qint64 fileId)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE files SET dv_checked=1 WHERE id=?");
	q.addBindValue(fileId);
	return q.exec();
}

bool DatabaseManager::updateSceneNfo(qint64 fileId, bool hasArt, const QString& text)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE files SET has_scene_nfo=?, scene_nfo_text=? WHERE id=?");
	q.addBindValue(hasArt ? 1 : 0);
	q.addBindValue(hasArt ? text : QString());
	q.addBindValue(fileId);
	return q.exec();
}

QString DatabaseManager::sceneNfoText(qint64 fileId) const
{
	QSqlQuery q(connection());
	q.prepare("SELECT scene_nfo_text FROM files WHERE id=?");
	q.addBindValue(fileId);
	if (!q.exec() || !q.next()) return {};
	return q.value(0).toString();
}

bool DatabaseManager::updateEdition(qint64 fileId, const QString& edition)
{
	// Always marks edition_checked too — this is the one place both a genuine scan
	// and EditionBackfillWorker write through, so "checked, found nothing" (blank
	// edition) and "never checked yet" stay distinguishable via edition_checked
	// alone, without needing a separate write for each call site.
	//
	// edition.isEmpty() ? "" : edition, not just `edition`: EditionDetector::detect()
	// returns a null QString ({}) when nothing is found, and Qt's SQLite driver binds
	// a null QString as SQL NULL rather than '' — which violates this NOT NULL
	// column. Coercing to an explicit non-null empty string here fixes it at the one
	// place responsible for the column's contract, rather than relying on every
	// caller to remember not to pass a null QString.
	QSqlQuery q(connection());
	q.prepare("UPDATE files SET edition=?, edition_checked=1 WHERE id=?");
	q.addBindValue(edition.isEmpty() ? QStringLiteral("") : edition);
	q.addBindValue(fileId);
	return q.exec();
}

void DatabaseManager::updateEditionsBatch(const QHash<qint64, QString>& editionsByFileId)
{
	if (editionsByFileId.isEmpty()) return;
	auto db = connection();
	db.transaction();
	QSqlQuery q(db);
	q.prepare("UPDATE files SET edition=?, edition_checked=1 WHERE id=?");
	for (auto it = editionsByFileId.cbegin(); it != editionsByFileId.cend(); ++it) {
		// See updateEdition() above for why isEmpty() is coerced to a non-null "".
		q.addBindValue(it.value().isEmpty() ? QStringLiteral("") : it.value());
		q.addBindValue(it.key());
		if (!q.exec()) { db.rollback(); return; }
	}
	db.commit();
}

QStringList DatabaseManager::distinctEditions() const
{
	QSet<QString> tokens;
	QSqlQuery q(connection());
	q.exec("SELECT DISTINCT edition FROM files WHERE edition != ''");
	while (q.next()) {
		const QString raw = q.value(0).toString();
		for (const QString& tok : raw.split(QStringLiteral(" & "), Qt::SkipEmptyParts)) {
			const QString trimmed = tok.trimmed();
			// 3D releases ("3D", "3D (SBS)", ...) already have their own quick-filter
			// pill (see McFilterPanel's QF_3D) — leave them out of this checklist
			// rather than list the same thing twice.
			if (trimmed.startsWith(QStringLiteral("3D"), Qt::CaseInsensitive)) continue;
			tokens.insert(trimmed);
		}
	}
	QStringList result(tokens.begin(), tokens.end());
	result.sort(Qt::CaseInsensitive);
	return result;
}

bool DatabaseManager::setFileIgnored(qint64 fileId, bool ignored)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE files SET ignored=? WHERE id=?");
	q.addBindValue(ignored ? 1 : 0);
	q.addBindValue(fileId);
	return q.exec();
}

bool DatabaseManager::setJobIgnored(qint64 jobId, bool ignored)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE jobs SET ignored=? WHERE id=?");
	q.addBindValue(ignored ? 1 : 0);
	q.addBindValue(jobId);
	return q.exec();
}

void DatabaseManager::deleteJobsForFile(qint64 fileId)
{
	QSqlQuery q(connection());
	q.prepare("DELETE FROM jobs WHERE file_id=? AND status != 'running'");
	q.addBindValue(fileId);
	q.exec();
}

void DatabaseManager::deletePendingJobsForFile(qint64 fileId)
{
	QSqlQuery q(connection());
	q.prepare("DELETE FROM jobs WHERE file_id=? AND status IN ('proposed','queued')");
	q.addBindValue(fileId);
	q.exec();
}

QList<JobRecord> DatabaseManager::queuedJobs(JobSortMode sortMode) const
{
	QList<JobRecord> result;
	QSqlQuery q(connection());
	// Queued jobs haven't run yet, so j.saved_bytes is always 0 here — sort by the
	// estimate recorded at job-creation time (refreshed on manual track toggles)
	// instead, and break ties by creation order so the pick order is deterministic.
	const QString orderBy = (sortMode == JobSortMode::LargestSavingsFirst)
		? QStringLiteral("j.estimated_saved_bytes DESC, j.created_at ASC")
		: QStringLiteral("COALESCE(f.size_bytes, 0) ASC, j.created_at ASC");
	const QString sql = QStringLiteral(
		"SELECT j.id, j.file_id, j.status, j.job_type, j.command_args_json,"
		"       j.summary, j.dry_run, j.created_at, j.started_at, j.finished_at,"
		"       j.result_code, j.output_log, j.saved_bytes, j.estimated_saved_bytes,"
		"       j.description_text, j.flag_changes_json, j.sidecar_deletions_json"
		" FROM jobs j LEFT JOIN files f ON j.file_id = f.id"
		" WHERE j.status = 'queued'"
		"   AND COALESCE(j.ignored, 0) = 0"
		"   AND COALESCE(f.ignored, 0) = 0"
		" ORDER BY %1").arg(orderBy);
	q.exec(sql);
	while (q.next()) {
		JobRecord j;
		j.id               = q.value("id").toLongLong();
		j.fileId           = q.value("file_id").toLongLong();
		j.status           = q.value("status").toString();
		j.jobType          = q.value("job_type").toString();
		j.commandArgsJson  = q.value("command_args_json").toString();
		j.summary          = q.value("summary").toString();
		j.dryRun           = q.value("dry_run").toInt() != 0;
		j.createdAt        = q.value("created_at").toLongLong();
		j.startedAt        = q.value("started_at").toLongLong();
		j.finishedAt       = q.value("finished_at").toLongLong();
		j.resultCode             = q.value("result_code").toInt();
		j.outputLog              = q.value("output_log").toString();
		j.savedBytes             = q.value("saved_bytes").toLongLong();
		j.estimatedSavedBytes    = q.value("estimated_saved_bytes").toLongLong();
		j.descriptionText        = q.value("description_text").toString();
		j.flagChangesJson        = q.value("flag_changes_json").toString();
		j.sidecarDeletionsJson   = q.value("sidecar_deletions_json").toString();
		result.append(j);
	}
	return result;
}

QList<JobRecord> DatabaseManager::allJobs() const
{
	QList<JobRecord> result;
	QSqlQuery q(connection());
	q.exec("SELECT * FROM jobs ORDER BY created_at DESC");
	while (q.next()) {
		JobRecord j;
		j.id               = q.value("id").toLongLong();
		j.fileId           = q.value("file_id").toLongLong();
		j.status           = q.value("status").toString();
		j.jobType          = q.value("job_type").toString();
		j.commandArgsJson  = q.value("command_args_json").toString();
		j.summary          = q.value("summary").toString();
		j.dryRun           = q.value("dry_run").toInt() != 0;
		j.createdAt        = q.value("created_at").toLongLong();
		j.startedAt        = q.value("started_at").toLongLong();
		j.finishedAt       = q.value("finished_at").toLongLong();
		j.resultCode       = q.value("result_code").toInt();
		j.outputLog        = q.value("output_log").toString();
		j.savedBytes            = q.value("saved_bytes").toLongLong();
		j.descriptionText       = q.value("description_text").toString();
		j.originalStreamsJson   = q.value("original_streams_json").toString();
		j.flagChangesJson       = q.value("flag_changes_json").toString();
		j.sidecarDeletionsJson  = q.value("sidecar_deletions_json").toString();
		j.streamEstimatesJson   = q.value("stream_estimates_json").toString();
		result.append(j);
	}
	return result;
}

std::optional<JobRecord> DatabaseManager::jobById(qint64 jobId) const
{
	QSqlQuery q(connection());
	q.prepare("SELECT * FROM jobs WHERE id = ?");
	q.addBindValue(jobId);
	if (!q.exec() || !q.next()) return std::nullopt;
	JobRecord j;
	j.id                  = q.value("id").toLongLong();
	j.fileId              = q.value("file_id").toLongLong();
	j.status              = q.value("status").toString();
	j.jobType             = q.value("job_type").toString();
	j.commandArgsJson     = q.value("command_args_json").toString();
	j.summary             = q.value("summary").toString();
	j.dryRun              = q.value("dry_run").toInt() != 0;
	j.createdAt           = q.value("created_at").toLongLong();
	j.startedAt           = q.value("started_at").toLongLong();
	j.finishedAt          = q.value("finished_at").toLongLong();
	j.resultCode             = q.value("result_code").toInt();
	j.outputLog              = q.value("output_log").toString();
	j.savedBytes             = q.value("saved_bytes").toLongLong();
	j.estimatedSavedBytes    = q.value("estimated_saved_bytes").toLongLong();
	j.descriptionText        = q.value("description_text").toString();
	j.originalStreamsJson    = q.value("original_streams_json").toString();
	j.flagChangesJson        = q.value("flag_changes_json").toString();
	j.sidecarDeletionsJson   = q.value("sidecar_deletions_json").toString();
	j.streamEstimatesJson    = q.value("stream_estimates_json").toString();
	return j;
}

static void parseJobDisplayRecord(QSqlQuery& q, QList<Mc::JobDisplayRecord>& result)
{
	while (q.next()) {
		Mc::JobDisplayRecord r;
		r.jobId       = q.value(0).toLongLong();
		r.fileId      = q.value(1).toLongLong();
		r.summary     = q.value(2).toString();
		r.status      = q.value(3).toString();
		r.savedBytes  = q.value(4).toLongLong();
		r.createdAt   = q.value(5).toLongLong();
		r.filename    = q.value(6).toString();
		r.filePath    = q.value(7).toString();
		r.sizeBytes   = q.value(8).toLongLong();
		r.imdbId            = q.value(9).toString();
		r.tmdbId             = q.value("tmdb_id").toInt();
		r.jobType            = q.value("job_type").toString();
		r.durationSec        = q.value("duration_s").toDouble();
		r.voteAverage        = q.value("vote_average").toDouble();
		r.originalLanguage   = q.value("original_language").toString();
		r.commandArgsJson    = q.value("command_args_json").toString();
		r.originalStreamsJson = q.value("original_streams_json").toString();
		r.flagChangesJson    = q.value("flag_changes_json").toString();
		r.finishedAt         = q.value("finished_at").toLongLong();
		r.containerTitle     = q.value("container_title").toString();
		r.displayTitle       = q.value("display_title").toString();
		r.displayYear        = q.value("display_year").toInt();
		r.mediaType          = MediaTypes::normalize(q.value("media_type").toString());
		r.edition            = q.value("edition").toString();
		r.ignored            = q.value("ignored").toBool();
		r.hasSceneNfo        = q.value("has_scene_nfo").toBool();
		r.trailerKey         = q.value("trailer_key").toString();
		result.append(r);
	}
}

QList<JobDisplayRecord> DatabaseManager::allJobsForPanel(JobSortMode sortMode) const
{
	QList<JobDisplayRecord> result;
	QSqlQuery q(connection());
	const QString orderBy =
		(sortMode == JobSortMode::LargestSavingsFirst) ? QStringLiteral("j.saved_bytes DESC, j.created_at ASC") :
		(sortMode == JobSortMode::MostRecentFirst)     ? QStringLiteral("j.finished_at DESC, j.id DESC") :
		                                                 QStringLiteral("COALESCE(f.size_bytes,0) ASC, j.created_at ASC");
	const QString sql = QStringLiteral(
		"SELECT j.id, j.file_id, j.summary, j.status, j.saved_bytes, j.created_at,"
		"       f.filename, f.path, COALESCE(f.size_bytes, 0) AS size_bytes,"
		"       COALESCE(pc.imdb_id, '') AS imdb_id,"
		"       COALESCE(pc.tmdb_id, 0) AS tmdb_id,"
		"       j.job_type,"
		"       COALESCE(f.duration_s, 0.0) AS duration_s,"
		"       COALESCE(pc.vote_average, 0.0) AS vote_average,"
		"       COALESCE(f.original_language, '') AS original_language,"
		"       COALESCE(j.command_args_json, '[]') AS command_args_json,"
		"       COALESCE(j.original_streams_json, '') AS original_streams_json,"
		"       COALESCE(j.flag_changes_json, '') AS flag_changes_json,"
		"       COALESCE(j.finished_at, 0) AS finished_at,"
		"       COALESCE(f.container_title, '') AS container_title,"
		"       COALESCE(f.display_title, '') AS display_title,"
		"       COALESCE(f.display_year, 0) AS display_year,"
		"       COALESCE(f.media_type, 'unknown') AS media_type,"
		"       COALESCE(f.edition, '') AS edition,"
		"       COALESCE(j.ignored, 0) AS ignored,"
		"       COALESCE(f.has_scene_nfo, 0) AS has_scene_nfo,"
		"       COALESCE(pc.trailer_key, '') AS trailer_key"
		" FROM jobs j LEFT JOIN files f ON j.file_id = f.id"
		" LEFT JOIN poster_cache pc ON j.file_id = pc.file_id"
		// Keep explicitly ignored jobs (the panel's Ignored tab) and a job that
		// is already running. Everything else for an ignored library file stays
		// out of the queue until the file is unignored.
		" WHERE COALESCE(j.ignored, 0) = 1"
		"    OR j.status = 'running'"
		"    OR COALESCE(f.ignored, 0) = 0"
		" ORDER BY %1").arg(orderBy);
	q.exec(sql);
	if (!q.isActive())
		qWarning() << "allJobsForPanel query failed:" << q.lastError().text();
	parseJobDisplayRecord(q, result);
	return result;
}

QList<JobDisplayRecord> DatabaseManager::allJobsForPanelPaged(int limit, const QString& statusFilter, JobSortMode sortMode, bool ignoredOnly) const
{
	QList<JobDisplayRecord> result;
	QSqlQuery q(connection());
	const QString orderBy =
		(sortMode == JobSortMode::LargestSavingsFirst) ? QStringLiteral("j.saved_bytes DESC, j.created_at ASC") :
		(sortMode == JobSortMode::MostRecentFirst)     ? QStringLiteral("j.finished_at DESC, j.id DESC") :
		                                                 QStringLiteral("COALESCE(f.size_bytes,0) ASC, j.created_at ASC");
	QString sql = QStringLiteral(
		"SELECT j.id, j.file_id, j.summary, j.status, j.saved_bytes, j.created_at,"
		"       f.filename, f.path, COALESCE(f.size_bytes, 0) AS size_bytes,"
		"       COALESCE(pc.imdb_id, '') AS imdb_id,"
		"       COALESCE(pc.tmdb_id, 0) AS tmdb_id,"
		"       j.job_type,"
		"       COALESCE(f.duration_s, 0.0) AS duration_s,"
		"       COALESCE(pc.vote_average, 0.0) AS vote_average,"
		"       COALESCE(f.original_language, '') AS original_language,"
		"       COALESCE(j.command_args_json, '[]') AS command_args_json,"
		"       COALESCE(j.original_streams_json, '') AS original_streams_json,"
		"       COALESCE(j.flag_changes_json, '') AS flag_changes_json,"
		"       COALESCE(j.finished_at, 0) AS finished_at,"
		"       COALESCE(f.container_title, '') AS container_title,"
		"       COALESCE(f.display_title, '') AS display_title,"
		"       COALESCE(f.display_year, 0) AS display_year,"
		"       COALESCE(f.media_type, 'unknown') AS media_type,"
		"       COALESCE(f.edition, '') AS edition,"
		"       COALESCE(j.ignored, 0) AS ignored,"
		"       COALESCE(f.has_scene_nfo, 0) AS has_scene_nfo,"
		"       COALESCE(pc.trailer_key, '') AS trailer_key"
		" FROM jobs j LEFT JOIN files f ON j.file_id = f.id"
		" LEFT JOIN poster_cache pc ON j.file_id = pc.file_id");
	// The panel's "running" filter tab means "actively running OR queued to run
	// next" (see McJobListModel::statusMatchesFilter), not the literal
	// jobs.status='running' value — match both directly in SQL so the paged query
	// doesn't drop queued jobs. Callers used to work around that mismatch by
	// bypassing paging entirely (McJobListModel::reloadPaged called the unpaged
	// reload() instead), which meant every job's data got fetched and materialized
	// on every refresh — measured taking multiple seconds against a real ~900-job
	// queue, on the UI thread, at startup.
	// ignoredOnly selects jobs.ignored=1 jobs regardless of statusFilter — the
	// job panel's "Ignored" tab (mirrors files.ignored/McFileListModel). Every
	// other tab excludes ignored jobs so they stay out of the LIMIT-ed page.
	// Jobs whose library file is ignored are hidden the same way, except a job
	// that is already running — that one is left on screen until it finishes.
	const bool runningTab = !ignoredOnly && statusFilter == QLatin1String("running");
	const QString hideIgnoredFiles = QStringLiteral(
		" AND (j.status = 'running' OR COALESCE(f.ignored, 0) = 0)");
	if (ignoredOnly)
		sql += QStringLiteral(" WHERE j.ignored = 1");
	else if (runningTab)
		sql += QStringLiteral(" WHERE j.status IN ('running', 'queued') AND COALESCE(j.ignored, 0) = 0")
		     + hideIgnoredFiles;
	else if (!statusFilter.isEmpty())
		sql += QStringLiteral(" WHERE j.status = ? AND COALESCE(j.ignored, 0) = 0")
		     + hideIgnoredFiles;
	else
		sql += QStringLiteral(" WHERE COALESCE(j.ignored, 0) = 0")
		     + hideIgnoredFiles;
	sql += QStringLiteral(" ORDER BY %1 LIMIT ?").arg(orderBy);
	q.prepare(sql);
	if (!ignoredOnly && !statusFilter.isEmpty() && !runningTab) q.addBindValue(statusFilter);
	q.addBindValue(limit);
	q.exec();
	parseJobDisplayRecord(q, result);
	return result;
}

std::optional<JobDisplayRecord> DatabaseManager::jobDisplayRecordById(qint64 jobId) const
{
	QList<JobDisplayRecord> result;
	QSqlQuery q(connection());
	q.prepare(QStringLiteral(
		"SELECT j.id, j.file_id, j.summary, j.status, j.saved_bytes, j.created_at,"
		"       f.filename, f.path, COALESCE(f.size_bytes, 0) AS size_bytes,"
		"       COALESCE(pc.imdb_id, '') AS imdb_id,"
		"       COALESCE(pc.tmdb_id, 0) AS tmdb_id,"
		"       j.job_type,"
		"       COALESCE(f.duration_s, 0.0) AS duration_s,"
		"       COALESCE(pc.vote_average, 0.0) AS vote_average,"
		"       COALESCE(f.original_language, '') AS original_language,"
		"       COALESCE(j.command_args_json, '[]') AS command_args_json,"
		"       COALESCE(j.original_streams_json, '') AS original_streams_json,"
		"       COALESCE(j.flag_changes_json, '') AS flag_changes_json,"
		"       COALESCE(j.finished_at, 0) AS finished_at,"
		"       COALESCE(f.container_title, '') AS container_title,"
		"       COALESCE(f.display_title, '') AS display_title,"
		"       COALESCE(f.display_year, 0) AS display_year,"
		"       COALESCE(f.media_type, 'unknown') AS media_type,"
		"       COALESCE(f.edition, '') AS edition,"
		"       COALESCE(j.ignored, 0) AS ignored,"
		"       COALESCE(f.has_scene_nfo, 0) AS has_scene_nfo,"
		"       COALESCE(pc.trailer_key, '') AS trailer_key"
		" FROM jobs j LEFT JOIN files f ON j.file_id = f.id"
		" LEFT JOIN poster_cache pc ON j.file_id = pc.file_id"
		" WHERE j.id = ?"));
	q.addBindValue(jobId);
	q.exec();
	parseJobDisplayRecord(q, result);
	if (result.isEmpty())
		return std::nullopt;
	return result.first();
}

QList<JobDisplayRecord> DatabaseManager::liveJobsForPanel() const
{
	QList<JobDisplayRecord> result;
	QSqlQuery q(connection());
	q.exec(QStringLiteral(
		"SELECT j.id, j.file_id, j.summary, j.status, j.saved_bytes, j.created_at,"
		"       f.filename, f.path, COALESCE(f.size_bytes, 0) AS size_bytes,"
		"       COALESCE(pc.imdb_id, '') AS imdb_id,"
		"       COALESCE(pc.tmdb_id, 0) AS tmdb_id,"
		"       j.job_type,"
		"       COALESCE(f.duration_s, 0.0) AS duration_s,"
		"       COALESCE(pc.vote_average, 0.0) AS vote_average,"
		"       COALESCE(f.original_language, '') AS original_language,"
		"       COALESCE(j.command_args_json, '[]') AS command_args_json,"
		"       COALESCE(j.original_streams_json, '') AS original_streams_json,"
		"       COALESCE(j.flag_changes_json, '') AS flag_changes_json,"
		"       COALESCE(j.finished_at, 0) AS finished_at,"
		"       COALESCE(f.container_title, '') AS container_title,"
		"       COALESCE(f.display_title, '') AS display_title,"
		"       COALESCE(f.display_year, 0) AS display_year,"
		"       COALESCE(f.media_type, 'unknown') AS media_type,"
		"       COALESCE(f.edition, '') AS edition,"
		"       COALESCE(j.ignored, 0) AS ignored,"
		"       COALESCE(f.has_scene_nfo, 0) AS has_scene_nfo,"
		"       COALESCE(pc.trailer_key, '') AS trailer_key"
		" FROM jobs j LEFT JOIN files f ON j.file_id = f.id"
		" LEFT JOIN poster_cache pc ON j.file_id = pc.file_id"
		" WHERE j.status IN ('running', 'queued')"
		"   AND COALESCE(j.ignored, 0) = 0"
		"   AND (j.status = 'running' OR COALESCE(f.ignored, 0) = 0)"
		" ORDER BY COALESCE(f.size_bytes, 0) ASC, j.created_at ASC"));
	parseJobDisplayRecord(q, result);
	return result;
}

int DatabaseManager::totalJobCount() const
{
	QSqlQuery q(connection());
	q.exec("SELECT COUNT(*) FROM jobs j LEFT JOIN files f ON f.id = j.file_id"
	       " WHERE j.status NOT IN ('done','cancelled')"
	       "   AND COALESCE(j.ignored, 0) = 0"
	       "   AND (j.status = 'running' OR COALESCE(f.ignored, 0) = 0)");
	return q.next() ? q.value(0).toInt() : 0;
}

int DatabaseManager::queuedJobCount() const
{
	QSqlQuery q(connection());
	q.exec("SELECT COUNT(*) FROM jobs j LEFT JOIN files f ON f.id = j.file_id"
	       " WHERE j.status='queued'"
	       "   AND COALESCE(j.ignored, 0) = 0"
	       "   AND COALESCE(f.ignored, 0) = 0");
	return q.next() ? q.value(0).toInt() : 0;
}

QHash<QString, int> DatabaseManager::jobStatusCounts() const
{
	QHash<QString, int> result;
	QSqlQuery q(connection());
	q.exec("SELECT j.status, COUNT(*) FROM jobs j"
	       " LEFT JOIN files f ON f.id = j.file_id"
	       " WHERE COALESCE(j.ignored, 0) = 0"
	       "   AND (j.status = 'running' OR COALESCE(f.ignored, 0) = 0)"
	       " GROUP BY j.status");
	while (q.next())
		result.insert(q.value(0).toString(), q.value(1).toInt());
	return result;
}

QSet<qint64> DatabaseManager::proposedJobFileIds() const
{
	QSet<qint64> result;
	QSqlQuery q(connection());
	q.exec("SELECT file_id FROM jobs WHERE status='proposed'");
	while (q.next())
		result.insert(q.value(0).toLongLong());
	return result;
}

QHash<qint64, QString> DatabaseManager::activeJobStatusByFile() const
{
	QHash<qint64, QString> result;
	QSqlQuery q(connection());
	q.exec("SELECT file_id, status FROM jobs WHERE status IN ('proposed','queued','running') "
	       "ORDER BY created_at DESC");
	while (q.next()) {
		const qint64 fileId = q.value(0).toLongLong();
		// ORDER BY created_at DESC — first row seen per file is the most recent.
		if (!result.contains(fileId))
			result.insert(fileId, q.value(1).toString());
	}
	return result;
}

// DB-wide, unlike McJobListModel::jobIdsByStatus() which only sees whatever
// subset the panel currently has filtered/paged into memory — callers that
// need to act on "every job with this status" (e.g. Queue All) must go through
// here instead, or a status filter/lazy-load gap silently limits the action to
// a fraction of what the button claims to do. Jobs hidden because the job or
// its library file is ignored are excluded, matching the queue the user sees.
QList<qint64> DatabaseManager::jobIdsByStatus(const QString& status) const
{
	QList<qint64> ids;
	QSqlQuery q(connection());
	q.prepare("SELECT j.id FROM jobs j LEFT JOIN files f ON f.id = j.file_id"
	          " WHERE j.status=? AND COALESCE(j.ignored, 0) = 0"
	          "   AND COALESCE(f.ignored, 0) = 0");
	q.addBindValue(status);
	if (q.exec())
		while (q.next())
			ids << q.value(0).toLongLong();
	return ids;
}

// ── Preferences ───────────────────────────────────────────────────────────────

bool DatabaseManager::setPref(const QString& key, const QString& value)
{
	QSqlQuery q(connection());
	q.prepare("INSERT OR REPLACE INTO preferences(key,value) VALUES(?,?)");
	q.addBindValue(key);
	q.addBindValue(value);
	return q.exec();
}

QString DatabaseManager::getPref(const QString& key, const QString& defaultValue) const
{
	QSqlQuery q(connection());
	q.prepare("SELECT value FROM preferences WHERE key=?");
	q.addBindValue(key);
	if (q.exec() && q.next())
		return q.value(0).toString();
	return defaultValue;
}

// ── Poster cache ──────────────────────────────────────────────────────────────

void DatabaseManager::upsertPosterRecord(const PosterRecord& rec)
{
	QSqlQuery q(connection());
	q.prepare(R"(
		INSERT INTO poster_cache(file_id, source, status, image_path, fanart_path, imdb_id, tmdb_id, fetched_at, vote_average, vote_count, attempt_count, nfo_written, premiere_date, digital_date, physical_date, trailer_key)
		VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
		ON CONFLICT(file_id) DO UPDATE SET
			source=excluded.source,
			status=excluded.status,
			image_path=excluded.image_path,
			fanart_path=CASE WHEN excluded.fanart_path != '' THEN excluded.fanart_path ELSE fanart_path END,
			imdb_id=excluded.imdb_id,
			tmdb_id=CASE WHEN excluded.tmdb_id > 0 THEN excluded.tmdb_id ELSE tmdb_id END,
			fetched_at=excluded.fetched_at,
			vote_average=CASE WHEN excluded.vote_average > 0 THEN excluded.vote_average ELSE vote_average END,
			vote_count=CASE WHEN excluded.vote_count > 0 THEN excluded.vote_count ELSE vote_count END,
			attempt_count=excluded.attempt_count,
			nfo_written=CASE WHEN excluded.nfo_written != 0 THEN 1 ELSE nfo_written END,
			premiere_date=CASE WHEN excluded.premiere_date != '' THEN excluded.premiere_date ELSE premiere_date END,
			digital_date=CASE WHEN excluded.digital_date != '' THEN excluded.digital_date ELSE digital_date END,
			physical_date=CASE WHEN excluded.physical_date != '' THEN excluded.physical_date ELSE physical_date END,
			trailer_key=CASE WHEN excluded.trailer_key != '' THEN excluded.trailer_key ELSE trailer_key END
	)");
	// Bind empty string (not null) — Qt maps null QString → SQL NULL which violates NOT NULL
	auto nn = [](const QString& s) { return s.isNull() ? QString("") : s; };
	q.addBindValue(rec.fileId);
	q.addBindValue(nn(rec.source));
	q.addBindValue(nn(rec.status));
	q.addBindValue(nn(rec.imagePath));
	q.addBindValue(nn(rec.fanartPath));
	q.addBindValue(nn(rec.imdbId));
	q.addBindValue(rec.tmdbId);
	q.addBindValue(rec.fetchedAt);
	q.addBindValue(rec.voteAverage);
	q.addBindValue(rec.voteCount);
	q.addBindValue(rec.attemptCount);
	q.addBindValue(rec.nfoWritten ? 1 : 0);
	q.addBindValue(nn(rec.premiereDate));
	q.addBindValue(nn(rec.digitalDate));
	q.addBindValue(nn(rec.physicalDate));
	q.addBindValue(nn(rec.trailerKey));
	if (!q.exec())
		qWarning() << "upsertPosterRecord failed:" << q.lastError().text();
}

void DatabaseManager::markNfoWritten(qint64 fileId)
{
	QSqlQuery q(connection());
	q.prepare(R"(
		INSERT INTO poster_cache(file_id, nfo_written) VALUES(?, 1)
		ON CONFLICT(file_id) DO UPDATE SET nfo_written=1
	)");
	q.addBindValue(fileId);
	if (!q.exec())
		qWarning() << "markNfoWritten failed:" << q.lastError().text();
}

std::optional<PosterRecord> DatabaseManager::posterForFile(qint64 fileId) const
{
	QSqlQuery q(connection());
	q.prepare("SELECT source,status,image_path,fanart_path,imdb_id,fetched_at,vote_average,vote_count,tmdb_id,attempt_count,nfo_written,premiere_date,digital_date,physical_date,trailer_key FROM poster_cache WHERE file_id=?");
	q.addBindValue(fileId);
	if (!q.exec() || !q.next()) return {};
	PosterRecord r;
	r.fileId      = fileId;
	r.source      = q.value(0).toString();
	r.status      = q.value(1).toString();
	r.imagePath   = q.value(2).toString();
	r.fanartPath  = q.value(3).toString();
	r.imdbId      = q.value(4).toString();
	r.fetchedAt   = q.value(5).toLongLong();
	r.voteAverage = q.value(6).toDouble();
	r.voteCount   = q.value(7).toInt();
	r.tmdbId      = q.value(8).toInt();
	r.attemptCount = q.value(9).toInt();
	r.nfoWritten  = q.value(10).toInt() != 0;
	r.premiereDate = q.value(11).toString();
	r.digitalDate  = q.value(12).toString();
	r.physicalDate = q.value(13).toString();
	r.trailerKey   = q.value(14).toString();
	return r;
}

QList<qint64> DatabaseManager::fileIdsNeedingPosters(bool includeLogos) const
{
	// Rows with status='unresolvable' (permanently given up — see
	// kMaxPosterResolveAttempts in PosterManager.cpp) deliberately match none of
	// the clauses below, so they drop out of this list for good.
	QSqlQuery q(connection());
	q.prepare(R"(
		SELECT f.id FROM files f
		LEFT JOIN poster_cache pc ON pc.file_id = f.id
		WHERE COALESCE(f.ignored, 0) = 0 AND (
		      pc.file_id IS NULL
		   OR pc.status = 'pending'
		   OR (pc.status = 'done' AND pc.imdb_id != '' AND (
		           pc.vote_average = 0
		        OR f.display_title = ''
		        OR f.display_title IS NULL
		        OR pc.fanart_path = ''
		        OR pc.fanart_path IS NULL
		        OR f.media_type IS NULL
		        OR f.media_type = ''
		        OR f.media_type = 'unknown'
		        OR pc.extras_tmdb_id = 0
		        OR pc.extras_tmdb_id != pc.tmdb_id
		        OR (:logos = 1 AND pc.logo_tmdb_id != pc.tmdb_id)
		   ))
		   OR (pc.status = 'no_poster' AND (
		           f.display_title = ''
		        OR f.display_title IS NULL
		        OR (pc.imdb_id != '' AND pc.vote_average = 0)
		        OR (pc.imdb_id != '' AND (f.media_type IS NULL OR f.media_type = '' OR f.media_type = 'unknown'))
		   ))
		)
		ORDER BY f.filename COLLATE NOCASE
	)");
	q.bindValue(QStringLiteral(":logos"), includeLogos ? 1 : 0);
	QList<qint64> ids;
	if (!q.exec()) {
		qWarning() << "fileIdsNeedingPosters failed:" << q.lastError().text();
		return ids;
	}
	while (q.next()) ids << q.value(0).toLongLong();
	return ids;
}

TmdbExtrasState DatabaseManager::tmdbExtrasState(qint64 fileId) const
{
	TmdbExtrasState st;
	QSqlQuery q(connection());
	q.prepare("SELECT tmdb_id, extras_tmdb_id, logo_tmdb_id, logo_user_picked, logo_path "
	          "FROM poster_cache WHERE file_id=?");
	q.addBindValue(fileId);
	if (q.exec() && q.next()) {
		st.tmdbId         = q.value(0).toInt();
		st.extrasTmdbId   = q.value(1).toInt();
		st.logoTmdbId     = q.value(2).toInt();
		st.logoUserPicked = q.value(3).toInt() != 0;
		st.logoPath       = q.value(4).toString();
	}
	return st;
}

void DatabaseManager::updateCollection(qint64 fileId, int tmdbId, int collectionId,
                                       const QString& collectionName)
{
	QSqlQuery q(connection());
	q.prepare(R"(
		INSERT INTO poster_cache(file_id, source, status, image_path, fetched_at,
		                         collection_id, collection_name, extras_tmdb_id)
		VALUES(?, '', 'pending', '', 0, ?, ?, ?)
		ON CONFLICT(file_id) DO UPDATE SET
			collection_id   = excluded.collection_id,
			collection_name = excluded.collection_name,
			extras_tmdb_id  = excluded.extras_tmdb_id
	)");
	q.addBindValue(fileId);
	q.addBindValue(collectionId);
	q.addBindValue(collectionName.isNull() ? QString("") : collectionName);
	q.addBindValue(tmdbId);
	if (!q.exec())
		qWarning() << "updateCollection failed:" << q.lastError().text();
}

void DatabaseManager::updateLogo(qint64 fileId, int tmdbId, const QString& logoPath, bool userPicked)
{
	QSqlQuery q(connection());
	q.prepare(R"(
		INSERT INTO poster_cache(file_id, source, status, image_path, fetched_at,
		                         logo_path, logo_tmdb_id, logo_user_picked)
		VALUES(?, '', 'pending', '', 0, ?, ?, ?)
		ON CONFLICT(file_id) DO UPDATE SET
			logo_path        = excluded.logo_path,
			logo_tmdb_id     = excluded.logo_tmdb_id,
			logo_user_picked = excluded.logo_user_picked
		-- An automatic lookup never replaces the user's pick for the same movie.
		WHERE excluded.logo_user_picked = 1
		   OR NOT (poster_cache.logo_user_picked = 1
		           AND poster_cache.logo_tmdb_id = excluded.logo_tmdb_id)
	)");
	q.addBindValue(fileId);
	q.addBindValue(logoPath.isNull() ? QString("") : logoPath);
	q.addBindValue(tmdbId);
	q.addBindValue(userPicked ? 1 : 0);
	if (!q.exec())
		qWarning() << "updateLogo failed:" << q.lastError().text();
}

QList<qint64> DatabaseManager::fileIdsForTmdbId(int tmdbId) const
{
	QList<qint64> ids;
	QSqlQuery q(connection());
	q.prepare("SELECT file_id FROM poster_cache WHERE tmdb_id=?");
	q.addBindValue(tmdbId);
	if (q.exec())
		while (q.next()) ids << q.value(0).toLongLong();
	return ids;
}

void DatabaseManager::loadCollectionMeta(QHash<qint64, CollectionRef>& collections,
                                         QHash<qint64, QString>& logoPaths) const
{
	QSqlQuery q(connection());
	// Only values still matching the file's current tmdb id — a stale entry from
	// before a re-match would otherwise group the file under the wrong collection.
	q.exec("SELECT file_id, collection_id, collection_name, logo_path, "
	       "extras_tmdb_id = tmdb_id, logo_tmdb_id = tmdb_id FROM poster_cache "
	       "WHERE (collection_id > 0 AND extras_tmdb_id = tmdb_id) "
	       "   OR (logo_path != '' AND logo_tmdb_id = tmdb_id)");
	while (q.next()) {
		const qint64 id = q.value(0).toLongLong();
		const int collectionId = q.value(1).toInt();
		if (collectionId > 0 && q.value(4).toBool())
			collections.insert(id, CollectionRef{ collectionId, q.value(2).toString() });
		const QString logo = q.value(3).toString();
		if (!logo.isEmpty() && q.value(5).toBool())
			logoPaths.insert(id, logo);
	}
}

QList<FileTitleState> DatabaseManager::identifiedFileTitleStates() const
{
	QSqlQuery q(connection());
	q.exec(R"(
		SELECT f.id, f.original_language,
		       COALESCE(f.original_title, ''), COALESCE(f.display_title, '')
		FROM files f
		JOIN poster_cache pc ON pc.file_id = f.id
		WHERE pc.status = 'done' AND pc.imdb_id != ''
		  AND f.original_language IS NOT NULL AND f.original_language != ''
	)");
	QList<FileTitleState> states;
	while (q.next()) {
		FileTitleState s;
		s.fileId           = q.value(0).toLongLong();
		s.originalLanguage = q.value(1).toString();
		s.originalTitle    = q.value(2).toString();
		s.displayTitle     = q.value(3).toString();
		states << s;
	}
	return states;
}

void DatabaseManager::resetPosterForFile(qint64 fileId)
{
	QSqlQuery q(connection());
	// ON CONFLICT preserves imdb_id — only the poster image fields are reset.
	q.prepare(R"(
		INSERT INTO poster_cache(file_id, source, status, image_path, fanart_path, imdb_id, fetched_at)
		VALUES(?, '', 'pending', '', '', '', 0)
		ON CONFLICT(file_id) DO UPDATE SET
			source = '', status = 'pending', image_path = '', fanart_path = '', fetched_at = 0, attempt_count = 0
	)");
	q.addBindValue(fileId);
	q.exec();
}

void DatabaseManager::updateImdbId(qint64 fileId, const QString& imdbId)
{
	QSqlQuery q(connection());
	// Upsert a minimal row if none exists, or update only imdb_id on conflict.
	q.prepare(R"(
		INSERT INTO poster_cache(file_id, source, status, image_path, imdb_id, fetched_at)
		VALUES(?, '', 'pending', '', ?, 0)
		ON CONFLICT(file_id) DO UPDATE SET imdb_id = excluded.imdb_id
	)");
	q.addBindValue(fileId);
	q.addBindValue(imdbId);
	if (!q.exec())
		qWarning() << "updateImdbId failed:" << q.lastError().text();
}

void DatabaseManager::updateTmdbId(qint64 fileId, int tmdbId)
{
	QSqlQuery q(connection());
	// Upsert a minimal row if none exists, or update only tmdb_id on conflict.
	q.prepare(R"(
		INSERT INTO poster_cache(file_id, source, status, image_path, tmdb_id, fetched_at)
		VALUES(?, '', 'pending', '', ?, 0)
		ON CONFLICT(file_id) DO UPDATE SET tmdb_id = excluded.tmdb_id
	)");
	q.addBindValue(fileId);
	q.addBindValue(tmdbId);
	if (!q.exec())
		qWarning() << "updateTmdbId failed:" << q.lastError().text();
}

void DatabaseManager::updateReleaseDates(qint64 fileId, const QString& premiereDate,
                                         const QString& digitalDate, const QString& physicalDate)
{
	QSqlQuery q(connection());
	// Upsert a minimal row if none exists, or update just the date columns on conflict.
	q.prepare(R"(
		INSERT INTO poster_cache(file_id, source, status, image_path, fetched_at, premiere_date, digital_date, physical_date)
		VALUES(?, '', 'pending', '', 0, ?, ?, ?)
		ON CONFLICT(file_id) DO UPDATE SET
			premiere_date = excluded.premiere_date,
			digital_date  = excluded.digital_date,
			physical_date = excluded.physical_date
	)");
	q.addBindValue(fileId);
	q.addBindValue(premiereDate);
	q.addBindValue(digitalDate);
	q.addBindValue(physicalDate);
	if (!q.exec())
		qWarning() << "updateReleaseDates failed:" << q.lastError().text();
}

void DatabaseManager::updateTrailer(qint64 fileId, const QString& trailerKey)
{
	QSqlQuery q(connection());
	q.prepare(R"(
		INSERT INTO poster_cache(file_id, source, status, image_path, fetched_at, trailer_key)
		VALUES(?, '', 'pending', '', 0, ?)
		ON CONFLICT(file_id) DO UPDATE SET trailer_key = excluded.trailer_key
	)");
	q.addBindValue(fileId);
	q.addBindValue(trailerKey);
	if (!q.exec())
		qWarning() << "updateTrailer failed:" << q.lastError().text();
}

void DatabaseManager::clearPosterPath(const QString& imagePath)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE poster_cache SET status='pending', image_path='' WHERE image_path=?");
	q.addBindValue(imagePath);
	q.exec();
}

void DatabaseManager::clearFanartPath(const QString& fanartPath)
{
	QSqlQuery q(connection());
	q.prepare("UPDATE poster_cache SET fanart_path='' WHERE fanart_path=?");
	q.addBindValue(fanartPath);
	q.exec();
}

void DatabaseManager::resetNoPosterRecords()
{
	QSqlQuery q(connection());
	// Also clears 'unresolvable' (permanently-given-up) rows — a freshly-added
	// TMDB key is a legitimate reason to give those another shot.
	q.exec("UPDATE poster_cache SET status='pending',source='',image_path='',attempt_count=0 "
	       "WHERE status='no_poster' OR status='unresolvable'");
}

QHash<qint64, QString> DatabaseManager::allDonePosterPaths() const
{
	QSqlQuery q(connection());
	q.exec("SELECT file_id, image_path FROM poster_cache WHERE status='done' AND image_path != ''");
	QHash<qint64, QString> result;
	while (q.next())
		result.insert(q.value(0).toLongLong(), q.value(1).toString());
	return result;
}

QHash<qint64, QString> DatabaseManager::allDoneFanartPaths() const
{
	QSqlQuery q(connection());
	q.exec("SELECT file_id, fanart_path FROM poster_cache WHERE fanart_path != ''");
	QHash<qint64, QString> result;
	while (q.next())
		result.insert(q.value(0).toLongLong(), q.value(1).toString());
	return result;
}

QHash<qint64, QString> DatabaseManager::allKnownImdbIds() const
{
	QSqlQuery q(connection());
	q.exec("SELECT file_id, imdb_id FROM poster_cache WHERE imdb_id != ''");
	QHash<qint64, QString> result;
	while (q.next())
		result.insert(q.value(0).toLongLong(), q.value(1).toString());
	return result;
}

QHash<qint64, double> DatabaseManager::allRatings() const
{
	QSqlQuery q(connection());
	q.exec("SELECT file_id, vote_average FROM poster_cache WHERE vote_average > 0");
	QHash<qint64, double> result;
	while (q.next())
		result.insert(q.value(0).toLongLong(), q.value(1).toDouble());
	return result;
}

void DatabaseManager::loadPosterMeta(QHash<qint64, QString>& posterPaths,
                                     QHash<qint64, QString>& imdbIds,
                                     QHash<qint64, double>& ratings,
                                     QHash<qint64, QString>& fanartPaths,
                                     QHash<qint64, int>& tmdbIds,
                                     QHash<qint64, QString>& premiereDates,
                                     QHash<qint64, QString>& digitalDates,
                                     QHash<qint64, QString>& physicalDates,
                                     QHash<qint64, QString>& trailerKeys) const
{
	QSqlQuery q(connection());
	// Single pass over poster_cache for the common startup meta.
	// Individual methods are kept for targeted use.
	q.exec("SELECT file_id, image_path, imdb_id, vote_average, fanart_path, tmdb_id, "
	       "premiere_date, digital_date, physical_date, trailer_key FROM poster_cache");
	while (q.next()) {
		const qint64 id = q.value(0).toLongLong();

		const QString img = q.value(1).toString();
		if (!img.isEmpty())
			posterPaths.insert(id, img);

		const QString imdb = q.value(2).toString();
		if (!imdb.isEmpty())
			imdbIds.insert(id, imdb);

		const double vote = q.value(3).toDouble();
		if (vote > 0.0)
			ratings.insert(id, vote);

		const QString fan = q.value(4).toString();
		if (!fan.isEmpty())
			fanartPaths.insert(id, fan);

		const int tmdb = q.value(5).toInt();
		if (tmdb > 0)
			tmdbIds.insert(id, tmdb);

		const QString premiere = q.value(6).toString();
		if (!premiere.isEmpty())
			premiereDates.insert(id, premiere);

		const QString digital = q.value(7).toString();
		if (!digital.isEmpty())
			digitalDates.insert(id, digital);

		const QString physical = q.value(8).toString();
		if (!physical.isEmpty())
			physicalDates.insert(id, physical);

		const QString trailer = q.value(9).toString();
		if (!trailer.isEmpty())
			trailerKeys.insert(id, trailer);
	}
}

void DatabaseManager::cleanupStalledJobs()
{
	QSqlQuery q(connection());
	// Find all jobs that were 'running' when the app last crashed
	q.exec("SELECT id, command_args_json FROM jobs WHERE status='running'");
	QList<QPair<qint64, QString>> stalled;
	while (q.next())
		stalled.append({q.value(0).toLongLong(), q.value(1).toString()});

	if (stalled.isEmpty()) return;

	for (const auto& [jobId, argsJson] : stalled) {
		// Parse the command args to find the temp output path (arg after "-o")
		const QJsonArray arr = QJsonDocument::fromJson(argsJson.toUtf8()).array();
		for (int i = 0; i + 1 < arr.size(); ++i) {
			if (arr.at(i).toString() == "-o") {
				const QString tmpPath = arr.at(i + 1).toString();
				if (!tmpPath.isEmpty())
					DriveActivityMonitor::touchPath(tmpPath, QStringLiteral("Startup: removing stalled remux temp file"));
				if (!tmpPath.isEmpty() && QFile::exists(tmpPath)) {
					QFile::remove(tmpPath);
					qDebug() << "Removed stalled temp file:" << tmpPath;
				}
				break;
			}
		}
	}

	// Reset all stalled jobs to failed
	QSqlQuery upd(connection());
	upd.exec("UPDATE jobs SET status='failed', result_code=-1 WHERE status='running'");
}

} // namespace Mc
