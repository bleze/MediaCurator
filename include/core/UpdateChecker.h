#pragma once
#include <QObject>
#include <QString>

class QNetworkAccessManager;
class QNetworkReply;

namespace Mc {

/**
 * UpdateChecker — checks GitHub Releases for a newer published version.
 *
 * Reads the version from where this ordinary web page redirects to:
 *   HEAD https://github.com/bleze/MediaCurator/releases/latest
 *     -> .../releases/tag/vX.Y.Z  (never a draft or pre-release)
 * Not the REST API: without a login that allows 60 calls an hour per IP address,
 * shared with everything else behind it, so checks failed through no fault of
 * ours. The API is only asked for the release notes, and the update works
 * without them.
 *
 * Two call modes:
 *   check(silent=true)   — startup path. Always hits the network, but
 *   stays quiet if the latest release has been explicitly skipped by the
 *   user (skipVersion()) — so once dismissed, a given release won't be
 *   re-prompted on every launch, while the *next* release still will be.
 *   check(silent=false) — "Check for Updates…" menu path. Always hits the
 *   network and always reports a result, skip list notwithstanding.
 *
 * Every signal carries back the `silent` flag from the triggering call so a
 * single slot can decide whether a result should be surfaced to the user
 * (e.g. suppress "you're up to date" chatter for the silent startup check).
 */
class UpdateChecker : public QObject
{
	Q_OBJECT
public:
	static UpdateChecker& instance();

	void check(bool silent);

	// Persists tagName so silent checks stop reporting this release.
	// Manual checks ignore the skip list.
	void skipVersion(const QString& tagName);

	// Download installerUrl (a release asset from updateAvailable's installerUrl
	// param) and, once complete, emit installerReady(path) instead of launching
	// it immediately. The elevated installer will try to overwrite
	// MediaCurator.exe/its DLLs as soon as it starts — so the caller must fully
	// tear down (release those file locks) before calling launchInstaller(),
	// not just before closing the window.
	// See main.cpp: it calls launchInstaller() only after the main window has
	// been destroyed. Windows-only; no-op elsewhere.
	void downloadAndInstall(const QString& installerUrl);
	void cancelDownload();

	// Launches path elevated (normal NSIS wizard UI, not silent — see the
	// comment on the /S removal below for why). Public so the caller can defer
	// this until its own teardown has actually released its file locks, rather
	// than racing it the way emitting installerReady() and launching in the
	// same step used to.
	bool launchInstaller(const QString& path);

signals:
	// installerUrl is the release's Windows installer,
	// or empty if the release has no such asset (or on non-Windows platforms).
	void updateAvailable(QString version, QString htmlUrl, QString releaseNotes,
	                      QString installerUrl, bool silent);
	void upToDate(bool silent);
	void checkFailed(QString error, bool silent);

	void downloadProgress(qint64 received, qint64 total);
	void downloadFailed(QString error);
	// path is the downloaded installer, ready to hand to launchInstaller() once
	// the receiver has released its own file locks on the install directory.
	void installerReady(QString path);

private:
	explicit UpdateChecker(QObject* parent = nullptr);

	void onReplyFinished(QNetworkReply* reply, bool silent);
	void findInstaller(const QString& tagName, bool silent);
	void fetchNotes(const QString& tagName, const QString& installerUrl, bool silent);

	QNetworkAccessManager* m_nam           = nullptr;
	QNetworkReply*         m_downloadReply = nullptr;
	bool                   m_busy          = false;
};

} // namespace Mc
