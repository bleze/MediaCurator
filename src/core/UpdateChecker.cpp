#include "core/UpdateChecker.h"
#include "core/AppSettings.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTextStream>
#include <QVersionNumber>

#ifdef Q_OS_WIN
#include <windows.h>
#include <shellapi.h>
#endif

namespace Mc {

namespace {
constexpr const char* kRepoUrl     = "https://github.com/bleze/MediaCurator";
constexpr const char* kNotesApiUrl = "https://api.github.com/repos/bleze/MediaCurator/releases/tags/";
constexpr int         kTimeoutMs      = 20000;
constexpr int         kNotesTimeoutMs = 8000;

QNetworkRequest makeRequest(const QString& url, int timeoutMs)
{
	QNetworkRequest req{ QUrl(url) };
	req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("MediaCurator"));
	req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
	req.setTransferTimeout(timeoutMs);
	return req;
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

// The release tag at the end of a .../releases/tag/<tag> URL. Empty unless it is
// a plain vX.Y.Z: it goes on to become part of a URL and a file name.
QString releaseTagFromUrl(const QUrl& url)
{
	static const QRegularExpression re(QStringLiteral("/releases/tag/(v[0-9]+(?:\\.[0-9]+){1,3})$"));
	return re.match(url.path()).captured(1);
}

// GitHub answering with an error is not the same as GitHub being out of reach.
QString describeError(const QNetworkReply* reply)
{
	const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
	if (status >= 400)
		return UpdateChecker::tr("GitHub returned an error (HTTP %1). Please try again later.").arg(status);
	return UpdateChecker::tr("Couldn't reach GitHub (%1).").arg(reply->errorString());
}
} // namespace

UpdateChecker& UpdateChecker::instance()
{
	static UpdateChecker s_instance;
	return s_instance;
}

UpdateChecker::UpdateChecker(QObject* parent)
	: QObject(parent)
{
	m_nam = new QNetworkAccessManager(this);
}

void UpdateChecker::check(bool silent)
{
	if (m_busy)
		return;

	m_busy = true;
	QNetworkReply* reply = m_nam->head(makeRequest(QLatin1String(kRepoUrl) + QStringLiteral("/releases/latest"), kTimeoutMs));
	connect(reply, &QNetworkReply::finished, this, [this, reply, silent] {
		onReplyFinished(reply, silent);
	});
}

void UpdateChecker::onReplyFinished(QNetworkReply* reply, bool silent)
{
	m_busy = false;
	reply->deleteLater();

	if (reply->error() != QNetworkReply::NoError) {
		emit checkFailed(describeError(reply), silent);
		return;
	}

	// The URL all redirects ended at, so a renamed repository still works.
	const QString tagName = releaseTagFromUrl(reply->url());
	if (tagName.isEmpty()) {
		emit checkFailed(tr("No published release was found on GitHub."), silent);
		return;
	}

	const QVersionNumber latest  = QVersionNumber::fromString(tagName.mid(1));
	const QVersionNumber current = QVersionNumber::fromString(QCoreApplication::applicationVersion());

	if (QVersionNumber::compare(latest, current) <= 0) {
		emit upToDate(silent);
		return;
	}

	if (silent) {
		const QString skipped = AppSettings::instance().value("update/skipVersion").toString();
		if (skipped == tagName)
			return;
	}

	m_busy = true;
	findInstaller(tagName, silent);
}

void UpdateChecker::findInstaller(const QString& tagName, bool silent)
{
	// The name CPack gives the Windows installer (cmake/Packaging.cmake).
	const QString installerUrl = QStringLiteral("%1/releases/download/%2/MediaCurator-%3-win64.exe")
	                                 .arg(QLatin1String(kRepoUrl), tagName, tagName.mid(1));
	QNetworkReply* reply = m_nam->head(makeRequest(installerUrl, kTimeoutMs));
	connect(reply, &QNetworkReply::finished, this, [this, reply, tagName, installerUrl, silent] {
		reply->deleteLater();
		// Without the file the update is still announced, just not installable
		// from here.
		fetchNotes(tagName, reply->error() == QNetworkReply::NoError ? installerUrl : QString(), silent);
	});
}

void UpdateChecker::fetchNotes(const QString& tagName, const QString& installerUrl, bool silent)
{
	// The one use of the rate-limited API. The notes are optional: any failure
	// just leaves them out.
	QNetworkRequest req = makeRequest(QLatin1String(kNotesApiUrl) + tagName, kNotesTimeoutMs);
	req.setRawHeader("Accept", "application/vnd.github+json");
	QNetworkReply* reply = m_nam->get(req);
	connect(reply, &QNetworkReply::finished, this, [this, reply, tagName, installerUrl, silent] {
		m_busy = false;
		reply->deleteLater();
		QString notes;
		if (reply->error() == QNetworkReply::NoError)
			notes = QJsonDocument::fromJson(reply->readAll()).object().value(QStringLiteral("body")).toString();
		emit updateAvailable(tagName, QLatin1String(kRepoUrl) + QStringLiteral("/releases/tag/") + tagName,
		                     notes, installerUrl, silent);
	});
}

void UpdateChecker::skipVersion(const QString& tagName)
{
	AppSettings::instance().setValue("update/skipVersion", tagName);
}

void UpdateChecker::downloadAndInstall(const QString& installerUrl)
{
	if (m_downloadReply || installerUrl.isEmpty())
		return;

	QNetworkRequest req{QUrl(installerUrl)};
	req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("MediaCurator"));
	req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
	                 QNetworkRequest::NoLessSafeRedirectPolicy);

	m_downloadReply = m_nam->get(req);
	connect(m_downloadReply, &QNetworkReply::downloadProgress,
	        this, &UpdateChecker::downloadProgress);
	connect(m_downloadReply, &QNetworkReply::finished, this, [this, installerUrl] {
		QNetworkReply* reply = m_downloadReply;
		m_downloadReply = nullptr;
		reply->deleteLater();

		if (reply->error() != QNetworkReply::NoError) {
			if (reply->error() != QNetworkReply::OperationCanceledError)
				emit downloadFailed(describeError(reply));
			return;
		}

		// Use the original request URL, not reply->url(): GitHub's
		// browser_download_url redirects to a signed storage URL whose path
		// is an opaque object key, not the asset's filename.
		const QString assetName = QFileInfo(QUrl(installerUrl).path()).fileName();
		const QString savePath  = QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation))
		                              .filePath(assetName.isEmpty()
		                                            ? QStringLiteral("MediaCurator-update.exe")
		                                            : assetName);

		QFile f(savePath);
		if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
			emit downloadFailed(tr("Could not save the installer to %1").arg(savePath));
			return;
		}
		f.write(reply->readAll());
		f.close();

		// Don't launch yet — the caller needs to release its own file locks
		// first (see the comment on downloadAndInstall()). It calls
		// launchInstaller() itself once that's actually done.
		emit installerReady(savePath);
	});
}

void UpdateChecker::cancelDownload()
{
	if (m_downloadReply) m_downloadReply->abort();
}

bool UpdateChecker::launchInstaller(const QString& path)
{
#ifdef Q_OS_WIN
	SHELLEXECUTEINFOW sei{};
	sei.cbSize = sizeof(sei);
	sei.fMask  = SEE_MASK_NOCLOSEPROCESS;
	// The installer writes to Program Files and touches PATH, so it needs
	// elevation. Only ShellExecuteEx (not QProcess/CreateProcess) can trigger
	// the UAC consent prompt for a non-elevated caller.
	sei.lpVerb = L"runas";
	const std::wstring filePath = path.toStdWString();
	sei.lpFile       = filePath.c_str();
	// Deliberately NOT /S. ShellExecuteExW returns as soon as the elevated
	// installer process exists, and it starts overwriting
	// MediaCurator.exe/its DLLs before the wizard's first page even shows. A
	// silent install can't prompt when a file is still locked, so it silently
	// skips/no-ops and reports success, leaving the old version in place with
	// no visible error. The caller is responsible for calling launchInstaller()
	// only after this process has actually released those locks (see
	// downloadAndInstall()'s comment) — that's what closes this race; the
	// wizard UI here is a second line of defense so a lock that somehow
	// survives that shows a blocking "close the application and click Retry"
	// prompt instead of another silent partial install.
	sei.lpParameters = nullptr;
	sei.nShow        = SW_SHOWNORMAL;

	logRestartDebug(QStringLiteral("launchInstaller: ShellExecuteExW(runas) for %1").arg(path));
	if (!ShellExecuteExW(&sei)) {
		const DWORD err = GetLastError();
		logRestartDebug(QStringLiteral("launchInstaller: ShellExecuteExW failed, error=%1").arg(err));
		if (err == ERROR_CANCELLED)
			emit downloadFailed(tr("Update cancelled — the elevation prompt was declined."));
		else
			emit downloadFailed(tr("Could not launch the installer (error %1). "
			                        "You can run it manually from %2.").arg(err).arg(path));
		return false;
	}
	logRestartDebug(QStringLiteral("launchInstaller: elevated installer process started (hProcess=%1)")
	                    .arg(sei.hProcess != nullptr ? "valid" : "null"));
	if (sei.hProcess) CloseHandle(sei.hProcess);

	// Do NOT wait on or relaunch after the installer here. This process no
	// longer exists by the time the install actually finishes (main() returns
	// and exits right after this call), and there is nothing left to relaunch
	// with anyway: CPACK_NSIS_MUI_FINISHPAGE_RUN (cmake/Packaging.cmake)
	// already checks "Run MediaCurator.exe" by default on the wizard's finish
	// page, which NSIS executes from inside the installer itself the instant
	// the user clicks Finish — deterministic, no PID-tracking required.
	//
	// A prior version of this function tried to track the installer's PID
	// (via GetProcessId(sei.hProcess)) with Wait-Process in a detached
	// PowerShell helper, then relaunched the app itself once that PID exited.
	// Debug logs (2026-07-27) showed that PID exiting near-instantly — long
	// before the wizard was actually done — so the helper relaunched the app
	// while the installer was still open, handing MediaCurator.exe's file
	// lock right back to the installer mid-copy and stepping on the finish
	// page's own relaunch. Whatever process ShellExecuteExW's "runas" verb
	// handed back a handle for, it wasn't the long-lived wizard process, so
	// watching it was never reliable. Let the finish page be the only
	// relaunch path instead of duplicating it.
	return true;
#else
	Q_UNUSED(path);
	emit downloadFailed(tr("Automatic install isn't supported on this platform."));
	return false;
#endif
}

} // namespace Mc
