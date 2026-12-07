#include "ui/McDriveActivityIndicator.h"
#include "core/DriveActivityMonitor.h"
#include "core/StorageGroupSettings.h"
#include "ui/McCardDelegate.h"

#include <QDateTime>
#include <QDir>
#include <QEasingCurve>
#include <QHelpEvent>
#include <QPainter>
#include <QPropertyAnimation>
#include <QToolTip>

namespace Mc {

McDriveActivityIndicator::McDriveActivityIndicator(QWidget* parent)
    : QWidget(parent)
{
	// Tooltip text depends on elapsed time, so it's computed fresh in event()
	// (QEvent::ToolTip) rather than set once here via setToolTip().

	m_fade = new QPropertyAnimation(this, "level", this);
	m_fade->setEasingCurve(QEasingCurve::Linear);

	// Resume mid-fade across a restart instead of always coming up idle —
	// the drive may well still be spinning from something touched just
	// before the app last closed (see DriveActivityMonitor::persist()).
	const auto current = DriveActivityMonitor::current();
	const auto last    = current.group >= 1 ? current : DriveActivityMonitor::loadPersisted();
	if (last.group >= 1) {
		m_activeGroup           = last.group;
		m_lastActivityMs        = last.epochMs;
		m_previousSessionReason = last.reason;
		m_previousSessionPath   = last.path;

		const qint64 totalMs   = qint64(StorageGroupSettings::spinDownMinutes(last.group)) * 60 * 1000;
		const qint64 elapsedMs = QDateTime::currentMSecsSinceEpoch() - last.epochMs;
		if (elapsedMs >= 0 && elapsedMs < totalMs) {
			const qreal level = 1.0 - double(elapsedMs) / double(totalMs);
			setLevel(level);
			m_fade->setStartValue(level);
			m_fade->setEndValue(0.0);
			m_fade->setDuration(int(totalMs - elapsedMs));
			m_fade->start();
		}
	}

	connect(&DriveActivityMonitor::instance(), &DriveActivityMonitor::activity,
	        this, &McDriveActivityIndicator::onActivity);
}

void McDriveActivityIndicator::setLevel(qreal level)
{
	m_level = level;
	update();
}

QSize McDriveActivityIndicator::sizeHint() const
{
	return { kIconSize + 6, kIconSize + 4 };
}

void McDriveActivityIndicator::onActivity(int group)
{
	m_activeGroup    = group;
	m_lastActivityMs = QDateTime::currentMSecsSinceEpoch();

	m_fade->stop();
	setLevel(1.0);
	m_fade->setStartValue(1.0);
	m_fade->setEndValue(0.0);
	m_fade->setDuration(StorageGroupSettings::spinDownMinutes(group) * 60 * 1000);
	m_fade->start();
}

bool McDriveActivityIndicator::event(QEvent* e)
{
	if (e->type() == QEvent::ToolTip) {
		auto* he = static_cast<QHelpEvent*>(e);
		QToolTip::showText(he->globalPos(), tooltipText(), this);
		return true;
	}
	return QWidget::event(e);
}

namespace {

QString elidedPath(const QString& path)
{
	constexpr int kMax = 90;
	QString p = QDir::toNativeSeparators(path);
	if (p.size() > kMax)
		p = p.left(kMax / 3) + QStringLiteral("…") + p.right(kMax - kMax / 3 - 1);
	return p;
}

} // namespace

QString McDriveActivityIndicator::tooltipText() const
{
	const QString base = tr("Drive activity — lights up when MediaCurator touches a storage"
	                        " drive, then fades over that group's configured spin-down time"
	                        " (Manage Folders…).");
	if (m_lastActivityMs <= 0)
		return base;

	const qint64 nowMs        = QDateTime::currentMSecsSinceEpoch();
	const bool   multiGroups  = StorageGroupSettings::multipleGroupsInUse();
	const auto   minutesAgo   = [nowMs](qint64 epochMs) {
		return int(qMax<qint64>(0, (nowMs - epochMs) / 60000));
	};
	const auto describe = [&](int group, qint64 epochMs, const QString& reason) {
		const QString what = reason.isEmpty() ? tr("(reason not recorded)") : reason;
		return multiGroups
		    ? tr("%1 — group %2, %n minute(s) ago", "", minutesAgo(epochMs)).arg(what).arg(group)
		    : tr("%1 — %n minute(s) ago", "", minutesAgo(epochMs)).arg(what);
	};

	QString text = base + QStringLiteral("\n\n");

	const QList<DriveActivityMonitor::LastActivity> recent = DriveActivityMonitor::recent();
	if (recent.isEmpty()) {
		// Nothing touched a drive this run — the glow (if any) is the fade
		// resumed from the previous session's last access.
		text += tr("No drive access this session — the indicator is continuing the fade"
		           " from the previous session.");
		text += QStringLiteral("\n") + tr("Last access then: %1")
		            .arg(describe(m_activeGroup, m_lastActivityMs, m_previousSessionReason));
		if (!m_previousSessionPath.isEmpty())
			text += QStringLiteral("\n    ") + elidedPath(m_previousSessionPath);
		return text;
	}

	const auto& last = recent.front();
	text += tr("Last access: %1").arg(describe(last.group, last.epochMs, last.reason));
	if (!last.path.isEmpty())
		text += QStringLiteral("\n    ") + elidedPath(last.path);

	if (recent.size() > 1) {
		text += QStringLiteral("\n\n") + tr("Earlier this session:");
		for (int i = 1; i < recent.size(); ++i)
			text += QStringLiteral("\n  • ") + describe(recent[i].group, recent[i].epochMs, recent[i].reason);
	}
	return text;
}

void McDriveActivityIndicator::paintEvent(QPaintEvent*)
{
	// Same blue used for a checked/toggled-on toolbar button (Job Queue,
	// Leaderboard — see setupToolBar()'s QToolButton:checked rule, which
	// also bakes in QPalette::Highlight once at startup as a fixed rgba()
	// string). Explicitly asking for the Active group here matches that —
	// plain palette().color(QPalette::Highlight) uses palette()'s *current*
	// color group, which Qt swaps to Inactive (a dimmed variant) whenever the
	// window loses focus, so the indicator would darken on its own for a
	// reason unrelated to drive activity.
	const QColor hot = palette().color(QPalette::Active, QPalette::Highlight);
	const QColor idle(90, 90, 90);
	const qreal  t = qBound(0.0, m_level, 1.0);
	const QColor tint(
	    int(idle.red()   + (hot.red()   - idle.red())   * t),
	    int(idle.green() + (hot.green() - idle.green()) * t),
	    int(idle.blue()  + (hot.blue()  - idle.blue())  * t));

	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing);
	p.setOpacity(0.45 + 0.55 * t);

	const qreal dpr = devicePixelRatioF();
	const QPixmap pm = McCardDelegate::renderSvgIcon(QStringLiteral(":/icons/storage_group.svg"),
	                                                  tint, kIconSize, dpr);
	if (!pm.isNull()) {
		const int x = (width()  - kIconSize) / 2;
		const int y = (height() - kIconSize) / 2;
		p.drawPixmap(x, y, pm);
	}
}

} // namespace Mc
