#include "McHotDamnUpdater.h"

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
#include <QSettings>
#include <QStandardPaths>
#include <QUrl>
#include <QVersionNumber>

#include <algorithm>

#ifdef Q_OS_WIN
#include <windows.h>
#include <shellapi.h>
#endif

namespace Mc {

namespace {
constexpr const char* kRepoUrl      = "https://github.com/bleze/MediaCurator";
constexpr const char* kNotesApiUrl  = "https://api.github.com/repos/bleze/MediaCurator/releases/tags/";
constexpr const char* kTagPrefix    = "hotdamn-v";
constexpr const char* kKeySkip      = "update/skipVersion";
constexpr const char* kKeySnoozeVersion = "update/snoozeVersion";
constexpr const char* kKeySnoozeUntil   = "update/snoozeUntil";
constexpr qint64      kSnoozeSecs       = 24 * 60 * 60;
constexpr int         kTimeoutMs      = 20000;
constexpr int         kNotesTimeoutMs = 8000;

QByteArray userAgent()
{
	return "HotDamn/" + QCoreApplication::applicationVersion().toLatin1();
}

QNetworkRequest makeRequest(const QString& url, int timeoutMs)
{
	QNetworkRequest req{ QUrl(url) };
	req.setHeader(QNetworkRequest::UserAgentHeader, userAgent());
	req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
	req.setTransferTimeout(timeoutMs);
	return req;
}

// The file the workflow attaches to a release.
QString installerUrlFor(const QString& version)
{
	return QStringLiteral("%1/releases/download/%2%3/HotDamn-Setup-%3.exe")
	    .arg(QLatin1String(kRepoUrl), QLatin1String(kTagPrefix), version);
}

// Whether the user already answered for this version: skipped it, or asked to be
// reminded later and that time has not come.
bool isSilenced(const QString& version)
{
	const QSettings settings;
	return settings.value(kKeySkip).toString() == version
	       || (settings.value(kKeySnoozeVersion).toString() == version
	           && QDateTime::currentSecsSinceEpoch() < settings.value(kKeySnoozeUntil, 0).toLongLong());
}

// GitHub answering with an error is not the same as GitHub being out of reach.
QString describeError(const QNetworkReply* reply)
{
	const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
	if (status >= 400)
		return McHotDamnUpdater::tr("GitHub returned an error (HTTP %1). Please try again later.").arg(status);
	return McHotDamnUpdater::tr("Couldn't reach GitHub (%1).").arg(reply->errorString());
}
} // namespace

McHotDamnUpdater& McHotDamnUpdater::instance()
{
	static McHotDamnUpdater s_instance;
	return s_instance;
}

McHotDamnUpdater::McHotDamnUpdater(QObject* parent)
	: QObject(parent)
{
	m_nam = new QNetworkAccessManager(this);
}

void McHotDamnUpdater::check(bool silent)
{
	if (m_busy) return;
	m_busy = true;
	// What "git ls-remote" reads: every tag in the repository, in one small reply.
	QNetworkReply* reply = m_nam->get(makeRequest(
		QLatin1String(kRepoUrl) + QStringLiteral(".git/info/refs?service=git-upload-pack"), kTimeoutMs));
	connect(reply, &QNetworkReply::finished, this, [this, reply, silent]() { onCheckFinished(reply, silent); });
}

void McHotDamnUpdater::onCheckFinished(QNetworkReply* reply, bool silent)
{
	m_busy = false;
	reply->deleteLater();
	if (reply->error() != QNetworkReply::NoError) {
		emit checkFailed(describeError(reply), silent);
		return;
	}

	// Only a plain X.Y.Z counts: it becomes part of a URL and a file name.
	static const QRegularExpression re(
		QStringLiteral("refs/tags/%1([0-9]+(?:\\.[0-9]+){1,3})$").arg(QLatin1String(kTagPrefix)),
		QRegularExpression::MultilineOption);
	const QVersionNumber current = QVersionNumber::fromString(QCoreApplication::applicationVersion());
	bool anyRelease = false;
	QStringList newer;
	auto matches = re.globalMatch(QString::fromLatin1(reply->readAll()));
	while (matches.hasNext()) {
		const QString version = matches.next().captured(1);
		anyRelease = true;
		if (QVersionNumber::fromString(version) > current)
			newer << version;
	}
	if (!anyRelease) {
		emit checkFailed(tr("No published release was found on GitHub."), silent);
		return;
	}
	std::sort(newer.begin(), newer.end(), [](const QString& a, const QString& b) {
		return QVersionNumber::fromString(a) > QVersionNumber::fromString(b);
	});

	m_busy = true;
	offerNewestPublished(newer, silent);
}

void McHotDamnUpdater::offerNewestPublished(QStringList versions, bool silent)
{
	if (versions.isEmpty()) {
		m_busy = false;
		emit upToDate(silent);
		return;
	}
	const QString version = versions.takeFirst();
	if (silent && isSilenced(version)) {
		m_busy = false;
		return;
	}

	// A tag exists some minutes before its release does, and for good if the
	// build failed. Only a version whose installer can be downloaded counts.
	QNetworkReply* reply = m_nam->head(makeRequest(installerUrlFor(version), kTimeoutMs));
	connect(reply, &QNetworkReply::finished, this, [this, reply, version, versions, silent]() {
		reply->deleteLater();
		if (reply->error() == QNetworkReply::NoError) {
			fetchNotes(version, silent);
		} else if (reply->error() == QNetworkReply::ContentNotFoundError) {
			offerNewestPublished(versions, silent);
		} else {
			m_busy = false;
			emit checkFailed(describeError(reply), silent);
		}
	});
}

void McHotDamnUpdater::fetchNotes(const QString& version, bool silent)
{
	// The one use of the rate-limited API. The notes are optional: any failure
	// just leaves them out.
	const QString tag = QLatin1String(kTagPrefix) + version;
	QNetworkRequest req = makeRequest(QLatin1String(kNotesApiUrl) + tag, kNotesTimeoutMs);
	req.setRawHeader("Accept", "application/vnd.github+json");
	QNetworkReply* reply = m_nam->get(req);
	connect(reply, &QNetworkReply::finished, this, [this, reply, version, tag, silent]() {
		m_busy = false;
		reply->deleteLater();
		QString notes;
		if (reply->error() == QNetworkReply::NoError)
			notes = QJsonDocument::fromJson(reply->readAll()).object().value(QStringLiteral("body")).toString();
		emit updateAvailable(version, QLatin1String(kRepoUrl) + QStringLiteral("/releases/tag/") + tag, notes,
		                     installerUrlFor(version), silent);
	});
}

void McHotDamnUpdater::skipVersion(const QString& version)
{
	QSettings().setValue(kKeySkip, version);
}

void McHotDamnUpdater::remindLater(const QString& version)
{
	QSettings settings;
	settings.setValue(kKeySnoozeVersion, version);
	settings.setValue(kKeySnoozeUntil, QDateTime::currentSecsSinceEpoch() + kSnoozeSecs);
}

void McHotDamnUpdater::download(const QString& installerUrl)
{
	if (m_downloadReply || installerUrl.isEmpty()) return;

	QNetworkRequest req{ QUrl(installerUrl) };
	req.setHeader(QNetworkRequest::UserAgentHeader, userAgent());
	req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
	m_downloadReply = m_nam->get(req);
	connect(m_downloadReply, &QNetworkReply::downloadProgress, this, &McHotDamnUpdater::downloadProgress);
	connect(m_downloadReply, &QNetworkReply::finished, this, [this, installerUrl]() {
		QNetworkReply* reply = m_downloadReply;
		m_downloadReply = nullptr;
		reply->deleteLater();
		if (reply->error() != QNetworkReply::NoError) {
			if (reply->error() != QNetworkReply::OperationCanceledError)
				emit downloadFailed(describeError(reply));
			return;
		}

		// The request URL, not reply->url(): GitHub redirects to a storage URL
		// whose path is not the file name.
		QString name = QFileInfo(QUrl(installerUrl).path()).fileName();
		if (name.isEmpty()) name = QStringLiteral("HotDamn-update.exe");
		const QString path = QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation)).filePath(name);
		QFile f(path);
		if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
			emit downloadFailed(tr("Could not save the installer to %1").arg(QDir::toNativeSeparators(path)));
			return;
		}
		f.write(reply->readAll());
		f.close();
		emit installerReady(path);
	});
}

void McHotDamnUpdater::cancelDownload()
{
	if (m_downloadReply) m_downloadReply->abort();
}

bool McHotDamnUpdater::launchInstaller(const QString& path)
{
#ifdef Q_OS_WIN
	// "runas": the installer writes to Program Files and HKLM, and only
	// ShellExecuteEx can raise the UAC prompt for a non-elevated caller.
	SHELLEXECUTEINFOW sei{};
	sei.cbSize = sizeof(sei);
	sei.lpVerb = L"runas";
	const std::wstring file = QDir::toNativeSeparators(path).toStdWString();
	sei.lpFile = file.c_str();
	sei.nShow  = SW_SHOWNORMAL;
	return ShellExecuteExW(&sei) != FALSE;
#else
	Q_UNUSED(path);
	return false;
#endif
}

} // namespace Mc
