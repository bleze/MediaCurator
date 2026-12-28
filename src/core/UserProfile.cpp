#include "core/UserProfile.h"
#include "core/AppSettings.h"
#include "core/DatabaseManager.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <algorithm>

namespace Mc {

static const char* PREF_KEY = "user_profile_json";   // legacy DB key — read once for migration

static QStringList splitEditionVariants(const QString& entry)
{
	QStringList variants = entry.split(QLatin1Char('|'), Qt::SkipEmptyParts);
	for (QString& v : variants) v = v.trimmed();
	variants.removeAll(QString());
	return variants;
}

static bool editionVariantIn(const QString& variant, const QStringList& entries)
{
	for (const QString& e : entries) {
		if (splitEditionVariants(e).contains(variant, Qt::CaseInsensitive))
			return true;
	}
	return false;
}

// A saved token list fully replaces defaultEditionTokens(), so without this a
// default added in a later release (a new cut, or a new spelling of an existing
// one) never reaches a profile saved before it. knownDefaults is the default list
// the saved profile was last written against: only default variants absent from
// it are "new" and merged in, so anything the user deliberately removed stays gone.
// A new spelling joins whichever saved entry already shares a spelling with its
// default entry; a wholly new default entry is appended. A new spelling whose
// whole entry the user deleted is skipped.
static QStringList mergeNewEditionDefaults(QStringList saved, const QStringList& knownDefaults)
{
	for (const QString& defEntry : UserProfile::defaultEditionTokens()) {
		const QStringList defVariants = splitEditionVariants(defEntry);
		QStringList newVariants;
		for (const QString& v : defVariants) {
			if (!editionVariantIn(v, knownDefaults) && !editionVariantIn(v, saved))
				newVariants << v;
		}
		if (newVariants.isEmpty()) continue;

		if (newVariants.size() == defVariants.size()) {
			saved << defEntry;
			continue;
		}
		for (QString& entry : saved) {
			const QStringList savedVariants = splitEditionVariants(entry);
			const bool sameCut = std::any_of(defVariants.begin(), defVariants.end(), [&](const QString& v) {
				return savedVariants.contains(v, Qt::CaseInsensitive);
			});
			if (sameCut) {
				entry = (savedVariants + newVariants).join(QLatin1Char('|'));
				break;
			}
		}
	}
	return saved;
}

UserProfile::UserProfile(QObject* parent)
	: QObject(parent)
{}

void UserProfile::setUnderstoodLanguages(const QStringList& langs)
{
	if (m_understoodLanguages != langs) {
		m_understoodLanguages = langs;
		emit profileChanged();
	}
}

void UserProfile::setAlwaysKeepOriginalAudio(bool v)
{
	if (m_alwaysKeepOriginalAudio != v) {
		m_alwaysKeepOriginalAudio = v;
		emit profileChanged();
	}
}

void UserProfile::setKeepCommentaryIfUnderstood(bool v)
{
	if (m_keepCommentaryIfUnderstood != v) {
		m_keepCommentaryIfUnderstood = v;
		emit profileChanged();
	}
}

void UserProfile::setSkipSubtitleOnlyJobs(bool v)
{
	if (m_skipSubtitleOnlyJobs != v) {
		m_skipSubtitleOnlyJobs = v;
		emit profileChanged();
	}
}

void UserProfile::setStereoAsCommentaryHeuristic(bool v)
{
	if (m_stereoAsCommentaryHeuristic != v) {
		m_stereoAsCommentaryHeuristic = v;
		emit profileChanged();
	}
}

void UserProfile::setKeepForcedSubtitlesAlways(bool v)
{
	if (m_keepForcedSubtitlesAlways != v) {
		m_keepForcedSubtitlesAlways = v;
		emit profileChanged();
	}
}

void UserProfile::setSdhSubtitleMode(SdhSubtitleMode mode)
{
	if (m_sdhSubtitleMode != mode) {
		m_sdhSubtitleMode = mode;
		emit profileChanged();
	}
}

static QString sdhModeToString(UserProfile::SdhSubtitleMode mode)
{
	using M = UserProfile::SdhSubtitleMode;
	switch (mode) {
	case M::Keep:         return QStringLiteral("keep");
	case M::Remove:       return QStringLiteral("remove");
	case M::PreferSdh:    return QStringLiteral("prefer_sdh");
	case M::PreferNonSdh: return QStringLiteral("prefer_non_sdh");
	}
	return QStringLiteral("prefer_non_sdh");
}

static UserProfile::SdhSubtitleMode sdhModeFromString(const QString& s)
{
	if (s == QStringLiteral("keep"))       return UserProfile::SdhSubtitleMode::Keep;
	if (s == QStringLiteral("remove"))     return UserProfile::SdhSubtitleMode::Remove;
	if (s == QStringLiteral("prefer_sdh")) return UserProfile::SdhSubtitleMode::PreferSdh;
	return UserProfile::SdhSubtitleMode::PreferNonSdh;
}

void UserProfile::setKeepOriginalLanguageSubtitle(bool v)
{
	if (m_keepOriginalLanguageSub != v) {
		m_keepOriginalLanguageSub = v;
		emit profileChanged();
	}
}

void UserProfile::setMergeSidecarSubtitles(bool v)
{
	if (m_mergeSidecarSubtitles != v) {
		m_mergeSidecarSubtitles = v;
		emit profileChanged();
	}
}

void UserProfile::setRemoveMjpegCoverArt(bool v)
{
	if (m_removeMjpegCoverArt != v) {
		m_removeMjpegCoverArt = v;
		emit profileChanged();
	}
}

void UserProfile::setWriteJobLog(bool v)
{
	if (m_writeJobLog != v) {
		m_writeJobLog = v;
		emit profileChanged();
	}
}

void UserProfile::setShowClearLogos(bool v)
{
	if (m_showClearLogos != v) {
		m_showClearLogos = v;
		emit profileChanged();
	}
}

void UserProfile::setWriteNfoFiles(bool v)
{
	if (m_writeNfoFiles != v) {
		m_writeNfoFiles = v;
		emit profileChanged();
	}
}

void UserProfile::setDownloadSceneNfoEnabled(bool v)
{
	if (m_downloadSceneNfoEnabled != v) {
		m_downloadSceneNfoEnabled = v;
		emit profileChanged();
	}
}

void UserProfile::setAutoDownloadSceneNfo(bool v)
{
	if (m_autoDownloadSceneNfo != v) {
		m_autoDownloadSceneNfo = v;
		emit profileChanged();
	}
}

void UserProfile::setDeepDolbyVisionScanEnabled(bool v)
{
	if (m_deepDolbyVisionScanEnabled != v) {
		m_deepDolbyVisionScanEnabled = v;
		emit profileChanged();
	}
}

void UserProfile::setUseLocalStaging(bool v)
{
	if (m_useLocalStaging != v) {
		m_useLocalStaging = v;
		emit profileChanged();
	}
}

void UserProfile::setLocalStagingDir(const QString& dir)
{
	if (m_localStagingDir != dir) {
		m_localStagingDir = dir;
		emit profileChanged();
	}
}

void UserProfile::setTmdbApiKey(const QString& key)
{
	if (m_tmdbApiKey != key) {
		m_tmdbApiKey = key;
		emit profileChanged();
	}
}

void UserProfile::setOpenSubtitlesApiKey(const QString& key)
{
	if (m_openSubtitlesApiKey != key) {
		m_openSubtitlesApiKey = key;
		emit profileChanged();
	}
}

void UserProfile::setOpenSubtitlesUsername(const QString& username)
{
	if (m_openSubtitlesUsername != username) {
		m_openSubtitlesUsername = username;
		emit profileChanged();
	}
}

void UserProfile::setOpenSubtitlesPassword(const QString& password)
{
	if (m_openSubtitlesPassword != password) {
		m_openSubtitlesPassword = password;
		emit profileChanged();
	}
}

void UserProfile::setAutoDownloadSubtitles(bool v)
{
	if (m_autoDownloadSubtitles != v) {
		m_autoDownloadSubtitles = v;
		emit profileChanged();
	}
}

void UserProfile::setDetectSidecarSubtitleLanguage(bool v)
{
	if (m_detectSidecarSubtitleLanguage != v) {
		m_detectSidecarSubtitleLanguage = v;
		emit profileChanged();
	}
}

void UserProfile::setEditionTokens(const QStringList& tokens)
{
	if (m_editionTokens != tokens) {
		m_editionTokens = tokens;
		emit profileChanged();
	}
}

void UserProfile::setComputeSubtitleMovieHash(bool v)
{
	if (m_computeSubtitleMovieHash != v) {
		m_computeSubtitleMovieHash = v;
		emit profileChanged();
	}
}

void UserProfile::setSubtitleRetryCooldownDays(int days)
{
	days = qMax(0, days);
	if (m_subtitleRetryCooldownDays != days) {
		m_subtitleRetryCooldownDays = days;
		emit profileChanged();
	}
}

// static
QStringList UserProfile::defaultEditionTokens()
{
	// Not exhaustive — scene/P2P release naming isn't a governed standard and new
	// per-title edition names (e.g. "Snyder Cut") appear all the time. Deliberately
	// excludes PROPER/REPACK: those mark a corrected re-encode of the same cut, not
	// a different edit, so treating them as edition tokens would cause false mismatches.
	//
	// An entry may list several spellings of the same cut separated by '|' (e.g.
	// "Director's Cut|Directors Cut|DC") — matching any of them (for both
	// OpenSubtitles release-name matching and the library's "Group by Movie"
	// edition detection) resolves to the first spelling listed, so variant
	// spellings of the same cut aren't treated as two different editions.
	return {
		"Extended Cut|Extended|Extended Edition",
		"Theatrical|Theatrical Cut",
		"Unrated", "Uncut", "Uncensored", "Encore",
		"Director's Cut|Directors Cut|DC",
		"Special Edition|SE",
		"Ultimate Edition",
		"Collector's Edition|Collectors Edition",
		"Deluxe Edition", "Anniversary Edition",
		"Rich Mahogany|Rich Mahogany Edition",   // Anchorman's extended cut
		"Scratch Free",   // Planet Terror's clean (Grindhouse damage removed) cut
		"Remastered", "Restored", "Redux",
		"Final Cut", "Assembly Cut", "International Cut",
		"Alternate Cut|Alternative Cut",
		"Legacy Cut",    // Alien 3
		"German Cut",
		"Ulysses Cut",   // Waterworld's extended cut
		"Rogue Cut",     // X-Men: Days of Future Past's extended cut
		"Workprint", "Fan Edit",
		"IMAX|IMAX Enhanced",
	};
}

void UserProfile::setAudioFormatOrder(const QStringList& order)
{
	if (m_audioFormatOrder != order) {
		m_audioFormatOrder = order;
		emit profileChanged();
	}
}

void UserProfile::setDisabledAudioFormats(const QStringList& ids)
{
	if (m_disabledAudioFormats != ids) {
		m_disabledAudioFormats = ids;
		emit profileChanged();
	}
}

void UserProfile::setSubtitleFormatOrder(const QStringList& order)
{
	if (m_subtitleFormatOrder != order) {
		m_subtitleFormatOrder = order;
		emit profileChanged();
	}
}

void UserProfile::setDisabledSubtitleFormats(const QStringList& ids)
{
	if (m_disabledSubtitleFormats != ids) {
		m_disabledSubtitleFormats = ids;
		emit profileChanged();
	}
}

// static
QStringList UserProfile::defaultSubtitleFormatOrder()
{
	// Text formats first: player-rendered with TTF, scalable to any display resolution.
	// Image formats last: fixed-resolution bitmaps (PGS = 1080p BD, VobSub = 480p DVD).
	return {"srt", "ass", "vtt", "pgs", "vobsub"};
}

// static
QString UserProfile::subtitleFormatDisplayName(const QString& id)
{
	static const QHash<QString, QString> names = {
		{"pgs",    "PGS (Blu-ray image)"},
		{"vobsub", "VobSub (DVD image)"},
		{"ass",    "ASS / SSA (styled text)"},
		{"srt",    "SRT (plain text)"},
		{"vtt",    "WebVTT"},
	};
	return names.value(id, id);
}

// static
QStringList UserProfile::defaultAudioFormatOrder()
{
	return {"atmos", "truehd", "dtsx", "dtshdma", "dtshd_hra",
			"flac", "eac3", "opus", "dts", "ac3", "aac", "vorbis", "mp3"};
}

// static
QString UserProfile::audioFormatDisplayName(const QString& id)
{
	static const QHash<QString, QString> names = {
		{"atmos",     "Dolby Atmos"},
		{"truehd",    "TrueHD"},
		{"dtsx",      "DTS:X"},
		{"dtshdma",   "DTS-HD MA"},
		{"dtshd_hra", "DTS-HD HRA"},
		{"flac",      "FLAC / PCM"},
		{"dts",       "DTS"},
		{"eac3",      "DD+"},
		{"ac3",       "DD (AC3)"},
		{"aac",       "AAC"},
		{"opus",      "Opus"},
		{"vorbis",    "Vorbis"},
		{"mp3",       "MP3"},
	};
	return names.value(id, id);
}

// ── Serialization ─────────────────────────────────────────────────────────────

QJsonObject UserProfile::toJson() const
{
	QJsonObject o;
	o["understood_languages"]            = QJsonArray::fromStringList(m_understoodLanguages);
	o["always_keep_original_audio"]      = m_alwaysKeepOriginalAudio;
	o["keep_commentary_if_understood"]   = m_keepCommentaryIfUnderstood;
	o["skip_subtitle_only_jobs"]         = m_skipSubtitleOnlyJobs;
	o["stereo_as_commentary_heuristic"]  = m_stereoAsCommentaryHeuristic;
	o["keep_forced_subtitles_always"]    = m_keepForcedSubtitlesAlways;
	o["sdh_subtitle_mode"]               = sdhModeToString(m_sdhSubtitleMode);
	o["keep_original_language_subtitle"] = m_keepOriginalLanguageSub;
	o["merge_sidecar_subtitles"]         = m_mergeSidecarSubtitles;
	o["remove_mjpeg_cover_art"]          = m_removeMjpegCoverArt;
	o["audio_format_order"]              = QJsonArray::fromStringList(m_audioFormatOrder);
	o["disabled_audio_formats"]          = QJsonArray::fromStringList(m_disabledAudioFormats);
	o["subtitle_format_order"]           = QJsonArray::fromStringList(m_subtitleFormatOrder);
	o["disabled_subtitle_formats"]       = QJsonArray::fromStringList(m_disabledSubtitleFormats);
	o["write_job_log"]                   = m_writeJobLog;
	o["write_nfo_files"]                 = m_writeNfoFiles;
	o["download_scene_nfo_enabled"]      = m_downloadSceneNfoEnabled;
	o["auto_download_scene_nfo"]         = m_autoDownloadSceneNfo;
	o["deep_dolby_vision_scan_enabled"]  = m_deepDolbyVisionScanEnabled;
	o["show_clear_logos"]                = m_showClearLogos;
	o["use_local_staging"]               = m_useLocalStaging;
	o["local_staging_dir"]               = m_localStagingDir;
	o["tmdb_api_key"]                    = m_tmdbApiKey;
	o["opensubtitles_api_key"]           = m_openSubtitlesApiKey;
	o["opensubtitles_username"]          = m_openSubtitlesUsername;
	o["opensubtitles_password"]          = m_openSubtitlesPassword;
	o["auto_download_subtitles"]         = m_autoDownloadSubtitles;
	o["detect_sidecar_subtitle_language"] = m_detectSidecarSubtitleLanguage;
	o["edition_tokens_v2"]               = QJsonArray::fromStringList(m_editionTokens);
	o["edition_tokens_known_defaults"]   = QJsonArray::fromStringList(defaultEditionTokens());
	o["compute_subtitle_moviehash"]      = m_computeSubtitleMovieHash;
	o["subtitle_retry_cooldown_days"]    = m_subtitleRetryCooldownDays;
	return o;
}

bool UserProfile::fromJson(const QJsonObject& json)
{
	if (json.isEmpty()) return false;

	if (json.contains("understood_languages")) {
		QStringList langs;
		for (const auto& v : json["understood_languages"].toArray())
			langs << v.toString();
		m_understoodLanguages = langs;
	}
	m_alwaysKeepOriginalAudio         = json["always_keep_original_audio"].toBool(true);
	m_keepCommentaryIfUnderstood      = json["keep_commentary_if_understood"].toBool(true);
	m_skipSubtitleOnlyJobs            = json["skip_subtitle_only_jobs"].toBool(false);
	m_stereoAsCommentaryHeuristic     = json["stereo_as_commentary_heuristic"].toBool(true);
	m_keepForcedSubtitlesAlways       = json["keep_forced_subtitles_always"].toBool(true);
	if (json.contains("sdh_subtitle_mode")) {
		m_sdhSubtitleMode = sdhModeFromString(json["sdh_subtitle_mode"].toString());
	} else if (json.contains("keep_sdh_subtitles")) {
		// Backward compat: old bool → enum
		m_sdhSubtitleMode = json["keep_sdh_subtitles"].toBool(true)
			? SdhSubtitleMode::Keep
			: SdhSubtitleMode::Remove;
	} else {
		m_sdhSubtitleMode = SdhSubtitleMode::PreferNonSdh;
	}
	m_keepOriginalLanguageSub    = json["keep_original_language_subtitle"].toBool(false);
	m_mergeSidecarSubtitles      = json["merge_sidecar_subtitles"].toBool(true);
	m_removeMjpegCoverArt        = json["remove_mjpeg_cover_art"].toBool(true);
	m_writeJobLog                = json["write_job_log"].toBool(false);
	m_writeNfoFiles              = json["write_nfo_files"].toBool(false);
	m_downloadSceneNfoEnabled    = json["download_scene_nfo_enabled"].toBool(false);
	m_autoDownloadSceneNfo       = json["auto_download_scene_nfo"].toBool(false);
	m_deepDolbyVisionScanEnabled = json["deep_dolby_vision_scan_enabled"].toBool(false);
	m_showClearLogos             = json["show_clear_logos"].toBool(true);
	m_useLocalStaging            = json["use_local_staging"].toBool(false);
	m_localStagingDir            = json["local_staging_dir"].toString();
	m_tmdbApiKey                 = json["tmdb_api_key"].toString();
	m_openSubtitlesApiKey        = json["opensubtitles_api_key"].toString();
	m_openSubtitlesUsername      = json["opensubtitles_username"].toString();
	m_openSubtitlesPassword      = json["opensubtitles_password"].toString();
	m_autoDownloadSubtitles      = json["auto_download_subtitles"].toBool(false);
	m_detectSidecarSubtitleLanguage = json["detect_sidecar_subtitle_language"].toBool(false);
	m_computeSubtitleMovieHash   = json["compute_subtitle_moviehash"].toBool(false);
	m_subtitleRetryCooldownDays  = qMax(0, json["subtitle_retry_cooldown_days"].toInt(7));

	// Renamed from "edition_tokens" when synonym-grouping was introduced: a profile
	// saved under the old key predates '|'-grouped entries and proper casing, and
	// simply won't have this new key — it falls through to defaultEditionTokens()
	// (the member initializer) exactly like a first-ever launch, rather than
	// needing to detect/migrate the old value in place.
	if (json.contains("edition_tokens_v2")) {
		QStringList tokens;
		for (const auto& v : json["edition_tokens_v2"].toArray())
			tokens << v.toString();
		// Profiles saved before known-defaults tracking have no record of which
		// defaults they were built from; their own list is the best stand-in (it
		// started as the defaults of its day), so every later default merges in once.
		QStringList knownDefaults = tokens;
		if (json.contains("edition_tokens_known_defaults")) {
			knownDefaults.clear();
			for (const auto& v : json["edition_tokens_known_defaults"].toArray())
				knownDefaults << v.toString();
		}
		m_editionTokens = mergeNewEditionDefaults(tokens, knownDefaults);
	}

	if (json.contains("audio_format_order")) {
		QStringList order;
		for (const auto& v : json["audio_format_order"].toArray())
			order << v.toString();
		// Ensure any new formats added in later versions are appended at end
		for (const QString& id : defaultAudioFormatOrder())
			if (!order.contains(id)) order.append(id);
		m_audioFormatOrder = order;
	}
	if (json.contains("disabled_audio_formats")) {
		QStringList ids;
		for (const auto& v : json["disabled_audio_formats"].toArray())
			ids << v.toString();
		m_disabledAudioFormats = ids;
	}
	if (json.contains("subtitle_format_order")) {
		QStringList order;
		for (const auto& v : json["subtitle_format_order"].toArray())
			order << v.toString();
		for (const QString& id : defaultSubtitleFormatOrder())
			if (!order.contains(id)) order.append(id);
		m_subtitleFormatOrder = order;
	}
	if (json.contains("disabled_subtitle_formats")) {
		QStringList ids;
		for (const auto& v : json["disabled_subtitle_formats"].toArray())
			ids << v.toString();
		m_disabledSubtitleFormats = ids;
	}
	return true;
}

void UserProfile::save()
{
	AppSettings::instance().setProfileSection(toJson());
}

bool UserProfile::load()
{
	// Primary: settings.json "profile" section (new format).
	const QJsonObject profileJson = AppSettings::instance().profileSection();
	if (!profileJson.isEmpty() && fromJson(profileJson))
		return true;

	// Migration: old settings.json was a flat UserProfile object (pre-AppSettings
	// restructure). AppSettings already read the file; if the root contains a known
	// UserProfile key it's the old format — migrate it in place.
	const QJsonObject raw = AppSettings::instance().rawRoot();
	if (raw.contains(QStringLiteral("understood_languages"))) {
		if (fromJson(raw)) {
			save();   // re-saves under the "profile" key in new format
			return true;
		}
	}

	// Legacy: old DB-based storage (earliest format, before JSON file).
	const QString stored = DatabaseManager::instance().getPref(PREF_KEY);
	if (!stored.isEmpty()) {
		const QJsonDocument doc = QJsonDocument::fromJson(stored.toUtf8());
		if (!doc.isNull() && fromJson(doc.object())) {
			save();
			return true;
		}
	}

	return false;
}

} // namespace Mc
