#include "core/DriveActivityMonitor.h"
#include "core/AppSettings.h"
#include "core/StorageGroupSettings.h"

#include <QDateTime>
#include <QMutexLocker>

namespace Mc {

DriveActivityMonitor& DriveActivityMonitor::instance()
{
	static DriveActivityMonitor s;
	return s;
}

void DriveActivityMonitor::touch(int group, const QString& reason, const QString& path)
{
	auto& self = instance();
	bool emitSignal = false;
	{
		QMutexLocker lock(&self.m_mutex);
		self.m_current = { group, QDateTime::currentMSecsSinceEpoch(), reason, path };
		if (!self.m_recent.isEmpty() && self.m_recent.front().group == group
		    && self.m_recent.front().reason == reason) {
			self.m_recent.front() = self.m_current;
		} else {
			self.m_recent.prepend(self.m_current);
			if (self.m_recent.size() > kMaxRecent)
				self.m_recent.removeLast();
		}
		emitSignal = !self.m_everTouched || self.m_lastAccepted.hasExpired(kMinIntervalMs);
		if (emitSignal) {
			self.m_everTouched = true;
			self.m_lastAccepted.start();
		}
	}
	if (emitSignal)
		emit self.activity(group);
}

void DriveActivityMonitor::touchPath(const QString& filePath, const QString& reason)
{
	touch(StorageGroupSettings::groupForFilePath(filePath), reason, filePath);
}

DriveActivityMonitor::LastActivity DriveActivityMonitor::current()
{
	auto& self = instance();
	QMutexLocker lock(&self.m_mutex);
	return self.m_current;
}

QList<DriveActivityMonitor::LastActivity> DriveActivityMonitor::recent()
{
	auto& self = instance();
	QMutexLocker lock(&self.m_mutex);
	return self.m_recent;
}

void DriveActivityMonitor::persist()
{
	const LastActivity la = current();
	if (la.group <= 0)
		return;
	auto& settings = AppSettings::instance();
	settings.setValue(QStringLiteral("driveActivity/lastGroup"), la.group);
	settings.setValue(QStringLiteral("driveActivity/lastTouchMs"), la.epochMs);
	settings.setValue(QStringLiteral("driveActivity/lastReason"), la.reason);
	settings.setValue(QStringLiteral("driveActivity/lastPath"), la.path);
}

DriveActivityMonitor::LastActivity DriveActivityMonitor::loadPersisted()
{
	auto& settings = AppSettings::instance();
	LastActivity la;
	la.group   = settings.value(QStringLiteral("driveActivity/lastGroup"), 0).toInt();
	la.epochMs = settings.value(QStringLiteral("driveActivity/lastTouchMs"), 0).toLongLong();
	la.reason  = settings.value(QStringLiteral("driveActivity/lastReason")).toString();
	la.path    = settings.value(QStringLiteral("driveActivity/lastPath")).toString();
	return la;
}

} // namespace Mc
