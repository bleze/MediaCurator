#include "ui/McCardDelegate.h"
#include "core/DriveActivityMonitor.h"
#include "ui/McFileListModel.h"
#include "ui/McJobListModel.h"
#include "ui/McLanguageFlags.h"
#include "classifier/RegexClassifier.h"
#include "core/DolbyVisionInfo.h"
#include "core/StorageGroupSettings.h"
#include "engine/TrackDecision.h"

#include <QAbstractItemView>
#include <cmath>
#include <QApplication>
#include <QScrollBar>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QFileInfo>
#include <QFontMetrics>
#include <QFile>
#include <QHelpEvent>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QRegularExpression>
#include <QSvgRenderer>
#include <QPixmap>
#include <QPixmapCache>
#include <QStyle>
#include <QStyleOption>
#include <QStyleOptionButton>
#include <QTimer>
#include <QToolTip>
#include <QtConcurrent>
#include <QtMath>
#include <algorithm>

namespace Mc {

// Raw fanart pixmaps, height-cropped and width-capped (see capFanartRaw).  Never
// evicted — populated on download so paint() never decodes a JPEG from disk
// during active downloads.
static QHash<QString, QPixmap> s_fanartRawCache;

// Last fully smooth-scaled fanart pixmap per path, kept regardless of the width
// it was scaled for. paint()'s fanartKey is width-keyed so the "real" cache
// entry is invalidated on every pixel of an interactive resize; without this
// fallback that meant a fresh Qt::SmoothTransformation per visible card on
// every single paint tick of the drag. While m_resizeRelayoutTimer is pending
// (see McCardDelegate::eventFilter's QEvent::Resize case), paint() draws this
// stale-but-cheap pixmap instead of rescaling, accepting a few px of edge
// mismatch until relayoutVisibleRows() settles and triggers one real rescale.
static QHash<QString, QPixmap> s_fanartLastScaled;

// Backdrops now download at TMDB's "original" size (PosterManager, since the
// 2026-07-24 fanart-quality change), which can be 3840px+ wide. paint() smooth-
// scales this raw pixmap to the card's width on every resize tick (its
// QPixmapCache key includes option.rect.width(), so it can't survive a resize
// drag), so an uncapped source turned that into visible jank. Capping width
// here keeps that per-tick scale cheap regardless of the source resolution;
// 1920 is comfortably wider than any real card ever gets, even at high DPI.
constexpr int kMaxFanartRawWidth = 1920;

static QPixmap capFanartRaw(QPixmap raw)
{
	if (raw.isNull())
		return raw;
	if (raw.height() > 300) {
		const int y = (raw.height() - 300) / 2;
		raw = raw.copy(0, y, raw.width(), 300);
	}
	if (raw.width() > kMaxFanartRawWidth)
		raw = raw.scaledToWidth(kMaxFanartRawWidth, Qt::SmoothTransformation);
	return raw;
}

// Version counter per path: incremented each time a new raw pixmap is stored so
// that the derived scaled entries in QPixmapCache (keyed by path+version+width) are
// automatically invalidated without needing a wildcard-remove API.
static QHash<QString, int> s_fanartVersions;

static QSet<QString> s_asyncImagePending;

static void requestAsyncFanart(const QString& path, QWidget* viewport)
{
	if (path.isEmpty() || s_asyncImagePending.contains(path) || !viewport)
		return;
	s_asyncImagePending.insert(path);
	(void)QtConcurrent::run([path, viewport]() {
		const QPixmap raw = capFanartRaw(QPixmap(path));
		QMetaObject::invokeMethod(viewport, [path, raw, viewport]() {
			s_asyncImagePending.remove(path);
			if (!raw.isNull()) {
				s_fanartRawCache.insert(path, raw);
				s_fanartVersions[path]++;
			}
			viewport->update();
		}, Qt::QueuedConnection);
	});
}

static void requestAsyncPoster(const QString& path, int posterVersion, int targetWidth,
                               QWidget* viewport)
{
	const QString cacheKey = QStringLiteral("poster:%1:%2").arg(path).arg(posterVersion);
	if (path.isEmpty() || s_asyncImagePending.contains(cacheKey) || !viewport)
		return;
	s_asyncImagePending.insert(cacheKey);
	(void)QtConcurrent::run([path, cacheKey, posterVersion, targetWidth, viewport]() {
		const QPixmap src(path);
		QPixmap pm;
		if (!src.isNull())
			pm = src.scaledToWidth(targetWidth, Qt::SmoothTransformation);
		QMetaObject::invokeMethod(viewport, [cacheKey, pm, viewport]() {
			s_asyncImagePending.remove(cacheKey);
			if (!pm.isNull())
				QPixmapCache::insert(cacheKey, pm);
			viewport->update();
		}, Qt::QueuedConnection);
	});
}

// Loads an SVG resource, injects a fill color into the root element (same
// logic as SvgIcon.cpp's recolorSvg), and renders it to a cached QPixmap.
// Used by drawBadge for the SDH closed-caption icon.
QPixmap McCardDelegate::renderSvgIcon(const QString& resourcePath,
                                       const QColor& color, int targetH, qreal dpr)
{
	const QString key = QStringLiteral("svgicon_%1_%2_%3_%4")
	                    .arg(resourcePath, color.name())
	                    .arg(targetH).arg(qRound(dpr * 100));
	QPixmap cached;
	if (QPixmapCache::find(key, &cached)) return cached;

	QFile f(resourcePath);
	if (!f.open(QIODevice::ReadOnly)) return {};
	QString svg = QString::fromUtf8(f.readAll());

	const int svgStart = svg.indexOf(QLatin1String("<svg"));
	const int tagEnd   = svg.indexOf(QLatin1Char('>'), svgStart);
	if (svgStart >= 0 && tagEnd >= 0) {
		QString tag = svg.mid(svgStart, tagEnd - svgStart + 1);
		static const QRegularExpression fillAttr(R"(\s+fill="[^"]*")");
		tag.remove(fillAttr);
		tag.insert(4, QStringLiteral(R"( fill="%1")").arg(color.name()));
		svg = svg.left(svgStart) + tag + svg.mid(tagEnd + 1);
	}

	const int pxSize = qCeil(targetH * dpr);
	QPixmap pm(pxSize, pxSize);
	pm.setDevicePixelRatio(dpr);
	pm.fill(Qt::transparent);
	QPainter ep(&pm);
	QSvgRenderer(svg.toUtf8()).render(&ep, QRectF(0, 0, targetH, targetH));
	QPixmapCache::insert(key, pm);
	return pm;
}

namespace {
QFont groupChipFont(const QFont& baseFont)
{
	QFont f = baseFont;
	f.setPointSizeF(baseFont.pointSizeF() * 0.78);
	f.setBold(true);
	return f;
}
constexpr int kGroupChipPad     = 5;
constexpr int kGroupChipIconGap = 3;
} // namespace

int McCardDelegate::groupChipWidth(int group, const QFont& baseFont)
{
	const QFontMetrics fm(groupChipFont(baseFont));
	const int textW = fm.horizontalAdvance(QString::number(group));
	return kGroupChipPad + kFlagH + kGroupChipIconGap + textW + kGroupChipPad;
}

void McCardDelegate::drawGroupChip(QPainter* painter, int x, int y, int h, int group,
                                   const QFont& baseFont, qreal dpr, double opacity)
{
	const QFont   groupFont = groupChipFont(baseFont);
	const QString groupText = QString::number(group);
	const int     textW     = QFontMetrics(groupFont).horizontalAdvance(groupText);
	const int     iconSize  = kFlagH;
	const int     w         = kGroupChipPad + iconSize + kGroupChipIconGap + textW + kGroupChipPad;
	const QRect   chipRect(x, y, w, h);

	const QColor groupColor = StorageGroupSettings::colorForGroup(group);
	QColor bg       = groupColor.darker(160);
	QColor iconTint = groupColor;
	QColor textTint = Qt::white;
	if (opacity < 1.0) {
		// Dim background, icon, and number all toward black together, rather
		// than toward whatever sits behind the chip (a real alpha blend washes
		// out against an unknown — e.g. alternating table row — backdrop) and
		// rather than leaving icon/text at full strength (which read as "on"
		// even with a darker background). Stays fully opaque so the "off"
		// state reads as uniformly darker.
		const double f = 0.35 + 0.65 * opacity;
		bg       = QColor(int(bg.red()       * f), int(bg.green()       * f), int(bg.blue()       * f));
		iconTint = QColor(int(iconTint.red() * f), int(iconTint.green() * f), int(iconTint.blue() * f));
		textTint = QColor(int(255 * f),             int(255 * f),             int(255 * f));
	}

	painter->save();
	painter->setRenderHint(QPainter::Antialiasing);
	painter->setPen(Qt::NoPen);
	painter->setBrush(bg);
	painter->drawRoundedRect(chipRect, 3, 3);

	const QPixmap iconPm = renderSvgIcon(QStringLiteral(":/icons/storage_group.svg"),
	                                      iconTint, iconSize, dpr);
	if (!iconPm.isNull()) {
		const int iy = chipRect.top() + (chipRect.height() - iconSize) / 2;
		painter->drawPixmap(chipRect.left() + kGroupChipPad, iy, iconPm);
	}
	painter->setFont(groupFont);
	painter->setPen(textTint);
	painter->drawText(QRect(chipRect.left() + kGroupChipPad + iconSize + kGroupChipIconGap, chipRect.top(),
	                        textW, chipRect.height()),
	                  Qt::AlignVCenter | Qt::AlignLeft, groupText);
	painter->restore();
}

// Reads a handful of cues from around the middle of a subtitle sidecar file
// (stripped of SRT/VTT sequence numbers and timestamps) — used in the badge
// tooltip when the track has no detected language. The middle of the file is
// sampled rather than the start, since openers (studio cards, "subtitles by…"
// credits, karaoke-style song lyrics) tend to be unrepresentative filler.
static QStringList subtitlePreviewCues(const QString& path, int maxCues = 3)
{
	// Image-based sidecars (VobSub's .sub, matching ScanWorker's
	// extractSubtitleSampleText()) have no dialogue text to sample — reading their
	// binary MPEG2 image data as UTF-8 and running it through the cue parser below
	// just produces garbage lines in the tooltip.
	const QString ext = QFileInfo(path).suffix().toLower();
	if (ext != QLatin1String("srt") && ext != QLatin1String("ass") &&
	    ext != QLatin1String("ssa") && ext != QLatin1String("vtt"))
		return {};

	Mc::DriveActivityMonitor::touchPath(path, QStringLiteral("Reading subtitle preview (tooltip)"));
	QFile f(path);
	if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return {};

	constexpr qint64 kWindow = 16384;
	const qint64      size    = f.size();
	qint64            start   = 0;
	if (size > kWindow) {
		start = qBound<qint64>(0, size / 2 - kWindow / 2, size - kWindow);
	}
	f.seek(start);
	QString text = QString::fromUtf8(f.read(kWindow));

	// Strip SRT/VTT markup (<i>, <b>, <font color=...>, VTT voice tags) and ASS/SSA
	// override blocks ({\an8}, {\pos(...)}) — this is a plain-text tooltip preview,
	// not a renderer, and leaving the raw tags in looks broken rather than styled.
	static const QRegularExpression markupTag(QStringLiteral("<[^>]*>"));
	static const QRegularExpression assOverride(QStringLiteral(R"(\{[^}]*\})"));
	text.remove(markupTag);
	text.remove(assOverride);

	// We likely landed mid-cue; drop the partial fragment up to the next cue
	// boundary (a blank line) so the first cue we parse is a whole one.
	if (start > 0) {
		static const QRegularExpression blankLine(QStringLiteral(R"(\r?\n\s*\r?\n)"));
		const auto match = blankLine.match(text);
		if (match.hasMatch()) text = text.mid(match.capturedEnd());
	}

	static const QRegularExpression seqNumLine(QStringLiteral(R"(^\d+$)"));
	static const QRegularExpression timecodeLine(QStringLiteral(R"(-->|^WEBVTT|^NOTE)"));

	QStringList cues;
	QString     cue;
	for (const QString& rawLine : text.split(QRegularExpression(QStringLiteral("\r\n|\n|\r")))) {
		const QString line = rawLine.trimmed();
		if (line.isEmpty()) {
			if (!cue.isEmpty()) { cues << cue; cue.clear(); }
			if (cues.size() >= maxCues) break;
			continue;
		}
		if (seqNumLine.match(line).hasMatch())   continue;
		if (timecodeLine.match(line).hasMatch()) continue;
		if (!cue.isEmpty()) cue += QLatin1Char(' ');
		cue += line;
	}
	if (!cue.isEmpty() && cues.size() < maxCues) cues << cue;

	for (QString& c : cues) {
		if (c.length() > 140) c = c.left(137) + QStringLiteral("...");
	}
	return cues;
}

void McCardDelegate::prefetchFanart(const QString& path, QPixmap raw)
{
	s_fanartVersions[path]++;          // bump → old QPixmapCache entries become unreachable
	s_fanartRawCache.insert(path, capFanartRaw(std::move(raw)));
}

void McCardDelegate::prefetchVisibleArtwork() const
{
	if (!m_view || !m_view->model() || !m_view->viewport())
		return;

	const QRect visible  = m_view->viewport()->rect();
	const int   posterW  = posterColumnWidth();
	const int   rowCount = m_view->model()->rowCount();

	// Anchor the walk at the first visible row via indexAt() instead of scanning
	// every row in the model — with setUniformItemSizes(false), visualRect() on a
	// row far from the viewport can force the view to compute layout for every
	// preceding row to get there, so walking all ~thousands of rows every call (on
	// every pageReady/metaReady/scroll tick) made that layout cost, not just the
	// artwork decode, a real contributor to UI-thread stalls.
	//
	// The *end* of the range is found by walking forward from that anchor and
	// checking each row's own visualRect(), not via indexAt(bottomRight): while the
	// model is actively growing (pages still loading in the background),
	// indexAt(bottomRight) can answer against stale/incomplete layout and under-
	// shoot the true last visible row — silently skipping rows that are genuinely
	// on screen. Walking forward with a small miss-tolerance keeps this bounded
	// (stops shortly after leaving the viewport) without depending on indexAt()
	// being right at the far edge.
	const QModelIndex firstIdx = m_view->indexAt(visible.topLeft());
	const int firstRow = firstIdx.isValid() ? firstIdx.row() : 0;

	int lastRow = firstRow;
	int misses  = 0;
	for (int row = firstRow; row < rowCount; ++row) {
		const QModelIndex idx = m_view->model()->index(row, 0);
		if (idx.isValid() && m_view->visualRect(idx).intersects(visible)) {
			lastRow = row;
			misses  = 0;
		} else if (++misses > 2) {
			break;
		}
	}

	// Decodes synchronously here (unlike paint()'s on-demand path), but only across
	// the handful of rows actually in the viewport — bounded above via indexAt() —
	// so an already-downloaded poster/fanart pops in on the very first paint instead
	// of a grey placeholder for one async round-trip. That's cheap for a viewport's
	// worth of rows; it was only expensive when this used to walk every row in the
	// model. Callers that can fire in bursts (per-file poster/fanart-ready signals,
	// per-page load batches) should go through scheduleArtworkPrefetch() instead of
	// calling this directly, so those bursts coalesce into one pass.
	bool changed = false;
	for (int row = firstRow; row <= lastRow; ++row) {
		const QModelIndex idx = m_view->model()->index(row, 0);
		if (!idx.isValid() || !m_view->visualRect(idx).intersects(visible))
			continue;

		const CardData d = fetchData(idx);

		if (!d.fanartPath.isEmpty() && !s_fanartRawCache.contains(d.fanartPath)) {
			const QPixmap raw = capFanartRaw(QPixmap(d.fanartPath));
			if (!raw.isNull()) {
				s_fanartRawCache.insert(d.fanartPath, raw);
				s_fanartVersions[d.fanartPath]++;
				changed = true;
			}
		}

		if (!d.posterPath.isEmpty()) {
			const QString cacheKey = QStringLiteral("poster:%1:%2")
			                             .arg(d.posterPath).arg(d.posterVersion);
			QPixmap pm;
			if (!QPixmapCache::find(cacheKey, &pm)) {
				const QPixmap src(d.posterPath);
				if (!src.isNull()) {
					pm = src.scaledToWidth(posterW, Qt::SmoothTransformation);
					QPixmapCache::insert(cacheKey, pm);
					changed = true;
				}
			}
		}
	}

	if (changed)
		m_view->viewport()->update();
}

void McCardDelegate::scheduleArtworkPrefetch()
{
	// Throttle, not debounce: only (re)start the timer if it isn't already pending.
	// Callers here (per-file poster/fanart-ready signals, per-page load batches) can
	// fire in tight bursts during startup — calling start() unconditionally on an
	// already-running singleShot timer restarts its countdown each time, so a
	// sustained burst could push the first real prefetch off indefinitely, leaving
	// visible rows without a poster for the whole burst. Firing on the leading edge
	// and ignoring re-triggers until it's actually run guarantees a prefetch at least
	// every ~40ms. The scroll-bar path below intentionally keeps true debounce (wait
	// for scrolling to settle) since it calls start() directly, not through here.
	if (m_artworkPrefetchTimer && !m_artworkPrefetchTimer->isActive())
		m_artworkPrefetchTimer->start();
}

// Pulsing colors used by the running-job size bar. Computed directly from wall-clock
// time (instead of a QVariantAnimation) so the value never depends on how reliably
// Qt's animation driver ticks — only on when we choose to read it. Both segments share
// the same phase so they breathe in sync.
static QColor pulseBetween(qint64 nowMs, const QColor& light, const QColor& dark)
{
	constexpr qint64 kPeriodMs = 2000;
	const double      phase    = (nowMs % kPeriodMs) / double(kPeriodMs); // 0..1
	const double      s        = (1.0 + qCos(2.0 * M_PI * phase)) / 2.0; // 1 at phase 0/1, 0 at 0.5
	return QColor(
	    qRound(dark.red()   + (light.red()   - dark.red())   * s),
	    qRound(dark.green() + (light.green() - dark.green()) * s),
	    qRound(dark.blue()  + (light.blue()  - dark.blue())  * s));
}

static QColor pulseBlue(qint64 nowMs)
{
	return pulseBetween(nowMs, QColor(0x64, 0xb4, 0xf0), QColor(0x10, 0x50, 0xb0));
}

static QColor pulseRed(qint64 nowMs)
{
	return pulseBetween(nowMs, QColor(0x5a, 0xe8, 0x5a), QColor(0x14, 0x8f, 0x14));
}

McCardDelegate::McCardDelegate(Mode mode, QObject* parent)
	: QStyledItemDelegate(parent), m_mode(mode)
{
	if (auto* view = qobject_cast<QAbstractItemView*>(parent)) {
		m_view = view;
		view->viewport()->installEventFilter(this);

		m_resizeRelayoutTimer = new QTimer(this);
		m_resizeRelayoutTimer->setSingleShot(true);
		m_resizeRelayoutTimer->setInterval(120);
		connect(m_resizeRelayoutTimer, &QTimer::timeout, this, &McCardDelegate::relayoutVisibleRows);

		if (auto* sb = view->verticalScrollBar()) {
			// Scrolling brings rows into view that may hold a size cached at
			// some earlier, no-longer-current width (see relayoutVisibleRows())
			// — same debounced relayout as a resize settling.
			connect(sb, &QScrollBar::valueChanged, this, [this]() {
				if (m_resizeRelayoutTimer)
					m_resizeRelayoutTimer->start();
			});
		}

		if (m_mode == Mode::Library) {
			m_artworkPrefetchTimer = new QTimer(this);
			m_artworkPrefetchTimer->setSingleShot(true);
			m_artworkPrefetchTimer->setInterval(40);
			connect(m_artworkPrefetchTimer, &QTimer::timeout, this, [this]() {
				prefetchVisibleArtwork();
			});
			if (auto* sb = view->verticalScrollBar()) {
				connect(sb, &QScrollBar::valueChanged, this, [this]() {
					if (m_artworkPrefetchTimer)
						m_artworkPrefetchTimer->start();
				});
			}
		}
	}
	if (m_mode == Mode::JobQueue) {
		// Fixed-cadence repaint heartbeat for the pulse/size-bar animations. Only the
		// rows with a job actually running are invalidated — not the whole viewport —
		// so this stays cheap even with many cards visible; redrawing every card's
		// poster/badges/text 30 times a second was the real source of the jerkiness,
		// not the animation timing itself.
		m_animTimer = new QTimer(this);
		m_animTimer->setTimerType(Qt::PreciseTimer);
		connect(m_animTimer, &QTimer::timeout, this, [this]() {
			if (!m_view) return;
			QAbstractItemModel* model = m_view->model();
			if (!model) return;
			const int rows = model->rowCount();
			for (int row = 0; row < rows; ++row) {
				const QModelIndex idx = model->index(row, 0);
				if (idx.data(McJobListModel::StatusRole).toString() == QLatin1String("running"))
					m_view->update(idx);
			}
		});
		m_animTimer->start(33);
	}
}

// ── Collections ────────────────────────────────────────────────────────────────

int McCardDelegate::collectionBannerH(const QModelIndex& index) const
{
	if (m_mode != Mode::Library || !index.isValid()) return 0;
	return index.data(McFileListModel::CollectionBannerRole).toString().isEmpty() ? 0 : kCollectionBannerH;
}

int McCardDelegate::collectionFooterH(const QModelIndex& index) const
{
	if (m_mode != Mode::Library || !index.isValid()) return 0;
	return index.data(McFileListModel::CollectionFooterRole).toBool() ? kCollectionFooterH : 0;
}

void McCardDelegate::paintCollectionBackdrop(QPainter* painter, const QRect& band, const CardData& d,
                                             const QStyleOptionViewItem& option) const
{
	const QPalette& pal = option.palette;
	const qreal dpr = painter->device()->devicePixelRatioF();
	const bool darkTheme = pal.color(QPalette::Window).lightnessF() < 0.5;
	const QColor base = pal.color(QPalette::Window);

	painter->save();
	painter->setClipRect(band);
	painter->fillRect(band, base.darker(darkTheme ? 140 : 110));

	// This card's fanart, cropped to the band from its upper third (where the
	// interesting part of a backdrop usually is).
	QPixmap raw = s_fanartRawCache.value(d.fanartPath);
	if (raw.isNull() && !d.fanartPath.isEmpty() && m_view && m_view->viewport())
		requestAsyncFanart(d.fanartPath, m_view->viewport());
	if (!raw.isNull()) {
		const QString key = QStringLiteral("colbanner:%1:%2:%3:%4")
		                        .arg(d.fanartPath).arg(band.width()).arg(band.height()).arg(dpr);
		QPixmap bg;
		if (!QPixmapCache::find(key, &bg)) {
			const QSize dev(qRound(band.width() * dpr), qRound(band.height() * dpr));
			const QPixmap scaled = raw.scaledToWidth(dev.width(), Qt::SmoothTransformation);
			const int y = qBound(0, scaled.height() / 3 - dev.height() / 2, qMax(0, scaled.height() - dev.height()));
			bg = scaled.copy(0, y, dev.width(), qMin(dev.height(), scaled.height()));
			bg.setDevicePixelRatio(dpr);
			QPixmapCache::insert(key, bg);
		}
		painter->setOpacity(0.55);
		painter->drawPixmap(band.topLeft(), bg);
		painter->setOpacity(1.0);
	}

	// Legibility gradient: solid behind the posters/text, clearing to the right.
	QLinearGradient shade(band.topLeft(), band.topRight());
	QColor c0 = base.darker(darkTheme ? 160 : 105); c0.setAlpha(240);
	QColor c1 = c0; c1.setAlpha(170);
	QColor c2 = c0; c2.setAlpha(30);
	shade.setColorAt(0.0, c0);
	shade.setColorAt(0.35, c1);
	shade.setColorAt(1.0, c2);
	painter->fillRect(band, shade);

	// Same thin separator the cards use, so the band sits in the list like a row.
	painter->setPen(QPen(pal.color(QPalette::Mid), 1));
	painter->drawLine(band.bottomLeft(), band.bottomRight());
	painter->restore();
}

void McCardDelegate::paintCollectionFooter(QPainter* painter, const QRect& footer, const CardData& d,
                                           const QStyleOptionViewItem& option) const
{
	paintCollectionBackdrop(painter, footer, d, option);
	// Top edge too — the card above it has no separator of its own here.
	painter->save();
	painter->setPen(QPen(option.palette.color(QPalette::Mid), 1));
	painter->drawLine(footer.topLeft(), footer.topRight());
	painter->restore();
}

void McCardDelegate::paintCollectionBanner(QPainter* painter, const QRect& banner, const CardData& d,
                                           const QStyleOptionViewItem& option) const
{
	const QPalette& pal = option.palette;
	const qreal dpr = painter->device()->devicePixelRatioF();
	const bool darkTheme = pal.color(QPalette::Window).lightnessF() < 0.5;

	paintCollectionBackdrop(painter, banner, d, option);

	painter->save();
	painter->setClipRect(banner);

	// Poster strip — every film in the collection, slightly overlapping.
	painter->setRenderHint(QPainter::Antialiasing, true);
	painter->setRenderHint(QPainter::SmoothPixmapTransform, true);
	const int thumbH = banner.height() - 14;
	const int thumbW = thumbH * 2 / 3;
	const int step   = thumbW - qMax(4, thumbW / 5);
	int x = banner.left() + kPadH + 4;
	const int ty = banner.top() + 6;
	const int maxThumbs = 10;
	for (int i = 0; i < d.collectionBannerPosters.size() && i < maxThumbs; ++i) {
		const QString& path = d.collectionBannerPosters.at(i);
		const QString key = QStringLiteral("colthumb:%1:%2:%3").arg(path).arg(thumbH).arg(dpr);
		QPixmap thumb;
		if (!QPixmapCache::find(key, &thumb)) {
			const QImage img(path);   // small cached TMDB poster on local disk
			if (img.isNull()) continue;
			thumb = QPixmap::fromImage(img.scaled(QSize(qRound(thumbW * dpr), qRound(thumbH * dpr)),
			                                      Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation));
			thumb.setDevicePixelRatio(dpr);
			QPixmapCache::insert(key, thumb);
		}
		const QRect r(x, ty, thumbW, thumbH);
		// Soft shadow, then the poster with a thin edge.
		painter->setPen(Qt::NoPen);
		painter->setBrush(QColor(0, 0, 0, 110));
		painter->drawRoundedRect(r.translated(2, 2), 3, 3);
		QPainterPath clip;
		clip.addRoundedRect(QRectF(r), 3, 3);
		painter->save();
		painter->setClipPath(clip, Qt::IntersectClip);
		painter->drawPixmap(r, thumb, QRectF(0, 0, thumb.width(), thumb.height()));
		painter->restore();
		painter->setBrush(Qt::NoBrush);
		painter->setPen(QPen(QColor(255, 255, 255, darkTheme ? 60 : 120), 1));
		painter->drawRoundedRect(QRectF(r).adjusted(0.5, 0.5, -0.5, -0.5), 3, 3);
		x += step;
	}
	if (!d.collectionBannerPosters.isEmpty())
		x += thumbW - step + 12;

	// Name + stats, two lines.
	QFont nameFont = option.font;
	nameFont.setBold(true);
	nameFont.setPointSizeF(option.font.pointSizeF() * 1.35);
	QFont infoFont = option.font;
	infoFont.setPointSizeF(option.font.pointSizeF() * 0.85);
	const QFontMetrics nfm(nameFont), ifm(infoFont);
	const int textH = nfm.height() + ifm.height();
	const int top   = banner.top() + (banner.height() - 2 - textH) / 2;
	const int avail = banner.right() - kPadH - x;
	const QColor textColor = darkTheme ? QColor(0xf2, 0xf2, 0xf2) : pal.color(QPalette::WindowText);
	painter->setFont(nameFont);
	painter->setPen(textColor);
	painter->drawText(x, top + nfm.ascent(), nfm.elidedText(d.collectionBanner, Qt::ElideRight, avail));
	painter->setFont(infoFont);
	QColor infoColor = textColor; infoColor.setAlpha(170);
	painter->setPen(infoColor);
	painter->drawText(x, top + nfm.height() + ifm.ascent(),
	                  ifm.elidedText(d.collectionBannerInfo, Qt::ElideRight, avail));
	painter->restore();
}

// ── Clear logo ─────────────────────────────────────────────────────────────────

// Mean perceived lightness (CIE L*, 0-1) of a logo's visible pixels, sampled on
// a coarse grid. Luma weights applied to gamma-encoded RGB rate saturated reds
// as dark (pure red ~0.21) and gave red logos a white halo on dark cards; L*
// puts that red at ~0.53, where it reads fine without one.
static double logoLuminance(const QImage& img)
{
	const auto toLinear = [](double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); };
	double sum = 0.0;
	int    n   = 0;
	const int stepX = qMax(1, img.width() / 64), stepY = qMax(1, img.height() / 32);
	for (int y = 0; y < img.height(); y += stepY) {
		for (int x = 0; x < img.width(); x += stepX) {
			const QColor c = img.pixelColor(x, y);
			if (c.alpha() < 128) continue;
			const double lum = 0.2126 * toLinear(c.redF()) + 0.7152 * toLinear(c.greenF())
			                 + 0.0722 * toLinear(c.blueF());
			sum += lum > 0.008856 ? (116.0 * std::cbrt(lum) - 16.0) / 100.0 : lum * 9.033;
			++n;
		}
	}
	return n > 0 ? sum / n : 0.5;
}

QPixmap McCardDelegate::clearLogoPixmap(const QString& path, const QSize& box,
                                        const QColor& background, qreal dpr)
{
	if (path.isEmpty() || box.width() < 8 || box.height() < 8) return {};
	const bool darkBg = background.lightnessF() < 0.5;
	const QString key = QStringLiteral("clearlogo:%1:%2x%3:%4:%5")
	                        .arg(path).arg(box.width()).arg(box.height()).arg(dpr).arg(darkBg);
	QPixmap pm;
	if (QPixmapCache::find(key, &pm)) return pm;

	// Raw decode cached separately so a resize only re-scales. Local, small PNGs
	// (TMDB w500) — loaded on the paint thread like the poster cache's first hit.
	static QHash<QString, QImage> s_raw;
	auto it = s_raw.find(path);
	if (it == s_raw.end()) {
		QImage raw(path);
		if (!raw.isNull()) raw = raw.convertToFormat(QImage::Format_ARGB32_Premultiplied);
		it = s_raw.insert(path, raw);
	}
	return clearLogoPixmapFromImage(path, *it, box, background, dpr);
}

QPixmap McCardDelegate::clearLogoPixmapFromImage(const QString& cacheId, const QImage& raw, const QSize& box,
                                                 const QColor& background, qreal dpr)
{
	if (raw.isNull() || box.width() < 8 || box.height() < 8) return {};
	const bool darkBg = background.lightnessF() < 0.5;
	const QString key = QStringLiteral("clearlogo:%1:%2x%3:%4:%5")
	                        .arg(cacheId).arg(box.width()).arg(box.height()).arg(dpr).arg(darkBg);
	QPixmap pm;
	if (QPixmapCache::find(key, &pm)) return pm;
	const QImage img = raw.format() == QImage::Format_ARGB32_Premultiplied
	                       ? raw : raw.convertToFormat(QImage::Format_ARGB32_Premultiplied);
	const QImage* it = &img;

	// Halo only when the logo would otherwise vanish: a light logo on a light
	// card, or a dark one on a dark card.
	const double lum = logoLuminance(*it);
	const bool needHalo = darkBg ? lum < 0.35 : lum > 0.65;
	const int  halo     = needHalo ? qMax(1, qRound(2 * dpr)) : 0;

	const QSize devBox(qRound(box.width() * dpr) - 2 * halo, qRound(box.height() * dpr) - 2 * halo);
	if (devBox.width() < 4 || devBox.height() < 4) return {};
	const QImage scaled = it->scaled(devBox, Qt::KeepAspectRatio, Qt::SmoothTransformation);

	QImage out(scaled.width() + 2 * halo, scaled.height() + 2 * halo, QImage::Format_ARGB32_Premultiplied);
	out.fill(Qt::transparent);
	{
		QPainter p(&out);
		if (halo > 0) {
			QImage sil = scaled;
			{
				QPainter sp(&sil);
				sp.setCompositionMode(QPainter::CompositionMode_SourceIn);
				sp.fillRect(sil.rect(), darkBg ? QColor(255, 255, 255) : QColor(0, 0, 0));
			}
			p.setOpacity(0.45);
			for (int dy = -halo; dy <= halo; ++dy)
				for (int dx = -halo; dx <= halo; ++dx)
					if (dx != 0 || dy != 0)
						p.drawImage(halo + dx, halo + dy, sil);
			p.setOpacity(1.0);
		}
		p.drawImage(halo, halo, scaled);
	}
	pm = QPixmap::fromImage(out);
	pm.setDevicePixelRatio(dpr);
	QPixmapCache::insert(key, pm);
	return pm;
}

// ── Data fetching ──────────────────────────────────────────────────────────────

McCardDelegate::CardData McCardDelegate::fetchData(const QModelIndex& index) const
{
	CardData d;
	if (m_mode == Mode::Library) {
		const auto file    = index.data(McFileListModel::FileRole).value<FileRecord>();
		d.filename         = file.filename;
		d.filePath         = file.path;
		d.sizeBytes        = file.sizeBytes;
		d.durationSec      = file.durationSec;
		d.posterPath       = index.data(McFileListModel::PosterRole).toString();
		d.posterVersion    = index.data(McFileListModel::PosterVersionRole).toInt();
		d.imdbId           = index.data(McFileListModel::ImdbRole).toString();
		d.tmdbId           = index.data(McFileListModel::TmdbRole).toInt();
		d.hasSceneNfo      = file.hasSceneNfo;
		d.rating           = index.data(McFileListModel::RatingRole).toDouble();
		d.displayTitle      = index.data(McFileListModel::DisplayTitleRole).toString();
		d.displayYear       = index.data(McFileListModel::DisplayYearRole).toInt();
		d.premiereDate      = index.data(McFileListModel::PremiereDateRole).toString();
		d.digitalDate       = index.data(McFileListModel::DigitalDateRole).toString();
		d.physicalDate      = index.data(McFileListModel::PhysicalDateRole).toString();
		d.edition           = file.edition;
		d.mediaType         = file.mediaType;
		d.containerTitle    = index.data(McFileListModel::ContainerTitleRole).toString();
		d.folderCount       = index.data(McFileListModel::FolderCountRole).toInt();
		d.originalLanguage  = file.originalLanguage;
		d.storageGroup      = index.data(McFileListModel::StorageGroupRole).toInt();
		d.fanartPath        = index.data(McFileListModel::FanartRole).toString();
		// Non-terminal job status (proposed/queued/running), empty if this file has
		// no active job. Reuses the Job Queue's own status pill — see below.
		d.status            = index.data(McFileListModel::JobStatusRole).toString();
		d.allStreams         = index.data(McFileListModel::StreamsRole).value<QList<StreamRecord>>();
		d.videoStreams       = index.data(McFileListModel::VideoStreamsRole).value<QList<StreamRecord>>();
		d.audioStreams       = index.data(McFileListModel::AudioStreamsRole).value<QList<StreamRecord>>();
		d.subtitleStreams    = index.data(McFileListModel::SubtitleStreamsRole).value<QList<StreamRecord>>();
		d.removedIndices    = index.data(McFileListModel::OverridesRole).value<QSet<int>>();
		d.isGroupCard       = index.data(McFileListModel::IsGroupCardRole).toBool();
		d.isGroupRedundant  = index.data(McFileListModel::GroupIsRedundantRole).toBool();
		d.groupMembers      = index.data(McFileListModel::GroupMembersRole).value<GroupMemberList>();
		d.trailerKey        = index.data(McFileListModel::TrailerKeyRole).toString();
		d.logoPath          = index.data(McFileListModel::LogoPathRole).toString();
		d.collectionName    = index.data(McFileListModel::CollectionNameRole).toString();
		d.collectionMember  = index.data(McFileListModel::CollectionMemberRole).toBool();
		d.collectionBanner  = index.data(McFileListModel::CollectionBannerRole).toString();
		if (!d.collectionBanner.isEmpty()) {
			d.collectionBannerInfo    = index.data(McFileListModel::CollectionBannerInfoRole).toString();
			d.collectionBannerPosters = index.data(McFileListModel::CollectionBannerPostersRole).toStringList();
		}
		d.collectionFooter  = d.collectionMember && index.data(McFileListModel::CollectionFooterRole).toBool();
		if (const auto* m = qobject_cast<const McFileListModel*>(index.model()))
			d.checked = m->isChecked(file.id);
	} else {
		d.jobId            = index.data(McJobListModel::JobIdRole).toLongLong();
		d.filename         = index.data(McJobListModel::FilenameRole).toString();
		d.filePath         = index.data(McJobListModel::FilePathRole).toString();
		d.sizeBytes        = index.data(McJobListModel::FileSizeRole).toLongLong();
		d.posterPath       = index.data(McJobListModel::PosterRole).toString();
		d.posterVersion    = index.data(McJobListModel::PosterVersionRole).toInt();
		d.imdbId           = index.data(McJobListModel::ImdbIdRole).toString();
		d.tmdbId           = index.data(McJobListModel::TmdbIdRole).toInt();
		d.hasSceneNfo      = index.data(McJobListModel::HasSceneNfoRole).toBool();
		d.rating           = index.data(McJobListModel::RatingRole).toDouble();
		d.status           = index.data(McJobListModel::StatusRole).toString();
		d.savedBytes       = index.data(McJobListModel::SavedRole).toLongLong();
		d.durationSec      = index.data(McJobListModel::DurationRole).toDouble();
		d.progress         = index.data(McJobListModel::ProgressRole).toInt();
		d.outputSizeBytes  = index.data(McJobListModel::OutputSizeRole).toLongLong();
		d.phaseLabel       = index.data(McJobListModel::PhaseLabelRole).toString();
		d.toggleable        = (d.status == QLatin1String("proposed") || d.status == QLatin1String("queued") || d.status == QLatin1String("failed"));
		d.originalLanguage  = index.data(McJobListModel::OriginalLanguageRole).toString();
		d.storageGroup      = index.data(McJobListModel::StorageGroupRole).toInt();
		d.displayTitle      = index.data(McJobListModel::DisplayTitleRole).toString();
		d.displayYear       = index.data(McJobListModel::DisplayYearRole).toInt();
		d.mediaType         = index.data(McJobListModel::MediaTypeRole).toString();
		d.edition           = index.data(McJobListModel::EditionRole).toString();
		d.containerTitle    = index.data(McJobListModel::ContainerTitleRole).toString();
		d.fanartPath        = index.data(McJobListModel::FanartRole).toString();
		d.logoPath          = index.data(McJobListModel::LogoPathRole).toString();
		d.allStreams         = index.data(McJobListModel::AllStreamsRole).value<QList<StreamRecord>>();
		// Job Queue has no dedicated VideoStreamsRole (unlike McFileListModel) —
		// derive it from allStreams so the 4K badge (hasVideo4K()) works here too.
		for (const auto& s : d.allStreams)
			if (s.codecType == QLatin1String("video")) d.videoStreams << s;
		const auto kept    = index.data(McJobListModel::KeptStreamsRole).value<QList<StreamRecord>>();
		QSet<int> keptIdx;
		for (const auto& s : kept) keptIdx.insert(s.streamIndex);
		for (const auto& s : d.allStreams)
			if (!keptIdx.contains(s.streamIndex)) d.removedIndices.insert(s.streamIndex);
		d.flagChangesJson   = index.data(McJobListModel::FlagChangesRole).toString();
		d.finishedAt        = index.data(McJobListModel::FinishedAtRole).toLongLong();
		d.trailerKey        = index.data(McJobListModel::TrailerKeyRole).toString();
	}
	return d;
}

// ── Static helpers ─────────────────────────────────────────────────────────────

QString McCardDelegate::formatDuration(double sec)
{
	if (sec <= 0) return {};
	const int t = static_cast<int>(sec);
	const int h = t / 3600, m = (t % 3600) / 60, s = t % 60;
	return h > 0
		? QStringLiteral("%1:%2:%3").arg(h).arg(m, 2, 10, QChar('0')).arg(s, 2, 10, QChar('0'))
		: QStringLiteral("%1:%2").arg(m).arg(s, 2, 10, QChar('0'));
}

QString McCardDelegate::formatSize(qint64 bytes)
{
	const double gb = bytes / 1073741824.0;
	if (gb >= 1.0) return QStringLiteral("%1 GB").arg(gb, 0, 'f', 2);
	return QStringLiteral("%1 MB").arg(bytes / 1048576.0, 0, 'f', 1);
}

QString McCardDelegate::codecLabel(const StreamRecord& s)
{
	const QString n = s.codecName.toLower();
	if (n == "h264")                    return "H.264";
	if (n == "hevc")                    return "H.265";
	if (n == "av1")                     return "AV1";
	if (n == "vp9")                     return "VP9";
	if (n == "vp8")                     return "VP8";
	if (n == "mpeg4")                   return "MPEG-4";
	if (n == "mpeg2video")              return "MPEG-2";
	if (n == "dts") {
		const QString p = s.codecProfile.toLower();
		const QString t = s.title.toLower();
		if (p.contains("dts:x") || p.contains(":x") || t.contains("dts:x") || t.contains("dts-x"))
			return "DTS:X";
		if (p.contains("ma") || t.contains("master audio") || t.contains("dts-hd ma"))
			return "DTS-HD MA";
		if (p.contains("hra") || t.contains("hra"))
			return "DTS-HD HRA";
		return "DTS";
	}
	if (n == "truehd") {
		const QString p = s.codecProfile.toLower();
		const QString t = s.title.toLower();
		return (p.contains("atmos") || t.contains("atmos")) ? "TrueHD Atmos" : "TrueHD";
	}
	if (n == "eac3") {
		const QString p = s.codecProfile.toLower();
		const QString t = s.title.toLower();
		return (p.contains("atmos") || t.contains("atmos")) ? "DD+ Atmos" : "DD+";
	}
	if (n == "ac3")                     return "DD";
	if (n == "aac")                     return "AAC";
	if (n == "mp3")                     return "MP3";
	if (n == "flac")                    return "FLAC";
	if (n == "opus")                    return "Opus";
	if (n == "vorbis")                  return "Vorbis";
	if (n.startsWith("pcm_"))           return "PCM";
	if (n == "subrip" || n == "srt")    return "SRT";
	if (n == "ass"    || n == "ssa")    return "ASS";
	if (n == "hdmv_pgs_subtitle")       return "PGS";
	if (n == "dvd_subtitle")            return "VobSub";
	if (n == "webvtt")                  return "VTT";
	return s.codecName.toUpper();
}

QString McCardDelegate::channelStr(int ch)
{
	switch (ch) {
	case 1: return "1.0";
	case 2: return "2.0";
	case 6: return "5.1";
	case 7: return "6.1";
	case 8: return "7.1";
	default: return ch > 0 ? QString::number(ch) + "ch" : QString();
	}
}

// Same threshold McFileListModel::computeDerived() uses for the library's "4K"
// quick-filter pill — real stream resolution, not a filename guess, so it's
// reliable enough to show as its own badge (unlike edition/3D, which are both
// filename heuristics).
static bool hasVideo4K(const QList<StreamRecord>& videoStreams)
{
	// Width threshold has margin below the nominal 3840 — see McFileListModel::
	// computeDerived()'s matching check for why (scope-ratio letterbox cropping).
	for (const StreamRecord& s : videoStreams)
		if (s.width >= 3600 || s.height >= 2160) return true;
	return false;
}

static bool isCommentaryTrack(const StreamRecord& s)
{
	if (s.isCommentary || s.trackType == QLatin1String("commentary"))
		return true;
	return s.title.contains(QLatin1String("comment"),  Qt::CaseInsensitive)
	    || s.title.contains(QLatin1String("komment"),  Qt::CaseInsensitive)
	    || s.title.contains(QLatin1String("director"), Qt::CaseInsensitive);
}

// Matches RegexClassifier's SDH detection: hearing_impaired disposition flag OR
// title keywords ("sdh", "hearing", "cc") — same logic used by RuleEngine.
static bool streamIsSDH(const StreamRecord& s)
{
	if (s.codecType != QLatin1String("subtitle")) return false;
	if (s.isHearingImpaired) return true;
	const QString lt = s.title.toLower();
	return lt.contains(QLatin1String("sdh"))
	    || lt.contains(QLatin1String("hearing"))
	    || lt.contains(QLatin1String("cc"));
}

QString McCardDelegate::buildBadgeText(const StreamRecord& s, bool isOriginal)
{
	QString t = codecLabel(s);
	if (s.codecType == "video") {
		if (s.width > 0)
			t += QStringLiteral("  %1\xC3\x97%2").arg(s.width).arg(s.height);
		if (!s.hdrFormat.isEmpty()) {
			t += "  " + s.hdrFormat;
			if (s.hdrFormat == QLatin1String("DolbyVision")) {
				const QString dv = DolbyVisionInfo::label(s.dvProfile, s.dvBlCompatId,
				                                           s.dvElPresent, s.dvElType, /*compact=*/true);
				if (!dv.isEmpty()) t += " " + dv;
			}
			if (s.maxCll > 0 || s.maxFall > 0)
				t += QString(" (%1/%2)").arg(s.maxCll).arg(s.maxFall);
		}
	} else if (s.codecType == "audio") {
		const QString ch = channelStr(s.channels);
		if (!ch.isEmpty()) t += "  " + ch;
		// Language is shown as a flag icon when mapped; fall back to the code
		if (!s.language.isEmpty() && s.language != "und"
		    && McLanguageFlags::countryForLanguage(s.language).isEmpty())
			t += "  " + s.language.toUpper();
		if (s.isDefault)        t += "  \xE2\x98\x85"; // ★
		if (isOriginal)         t += "  \xE2\x97\x8E"; // ◎
		if (isCommentaryTrack(s)) t += "  \xE2\x9C\x8E"; // ✎
	} else if (s.codecType == "subtitle") {
		if (!s.language.isEmpty() && s.language != "und"
		    && McLanguageFlags::countryForLanguage(s.language).isEmpty())
			t += "  " + s.language.toUpper();
		if (s.isForced)           t += "  \xE2\x97\x8F";
		if (s.isDefault)          t += "  \xE2\x98\x85"; // ★
		if (isOriginal)           t += "  \xE2\x97\x8E"; // ◎
		if (isCommentaryTrack(s)) t += "  \xE2\x9C\x8E"; // ✎
		// A cleared externalPath means the sidecar was merged into the container
		// and the standalone file deleted — it's no longer a sidecar, so no marker.
		if (s.isExternal && !s.externalPath.isEmpty())
			t += "  \xE2\x86\x93"; // ↓ = sidecar file
		// isHearingImpaired (🦻) is drawn as a pixmap in drawBadge — not embedded in text.
	}
	return t;
}

int McCardDelegate::badgeWidthFor(const StreamRecord& s, bool isOriginal, const QFontMetrics& fm)
{
	int w = fm.horizontalAdvance(buildBadgeText(s, isOriginal)) + 2 * kBadgePad;
	if (s.codecType != QLatin1String("video")
	    && !McLanguageFlags::countryForLanguage(s.language).isEmpty())
		w += kFlagW + kFlagGap;
	if (streamIsSDH(s))
		w += kFlagH + kFlagGap; // SDH icon drawn as pixmap on the right side of the badge
	return w;
}

QColor McCardDelegate::badgeColor(const QString& codecType)
{
	if (codecType == "video")    return { 0xa0, 0x50, 0x00 };
	if (codecType == "audio")    return { 0x10, 0x6a, 0xc0 };
	if (codecType == "subtitle") return { 0x1a, 0x86, 0x4a };
	if (codecType == "edition")  return { 0x50, 0x50, 0x58 };
	return { 0x60, 0x60, 0x60 };
}

QColor McCardDelegate::statusColor(const QString& status)
{
	if (status == "proposed")     return { 0x88, 0x88, 0x88 };
	if (status == "queued")       return { 0xc0, 0x80, 0x00 };
	if (status == "running")      return { 0x10, 0x6a, 0xc0 };
	if (status == "done")         return { 0x1a, 0x86, 0x4a };
	if (status == "failed")       return { 0xcc, 0x22, 0x22 };
	if (status == "cancelled")    return { 0x88, 0x88, 0x88 };
	if (status == "needs_review") return { 0xb8, 0x60, 0x00 };
	if (status == "source")       return { 0x44, 0x72, 0x98 };
	if (status == "output")       return { 0x1a, 0x86, 0x4a };
	return { 0x60, 0x60, 0x60 };
}

QString McCardDelegate::statusLabel(const QString& status)
{
	if (status == "proposed")     return "Proposed";
	if (status == "queued")       return "Queued";
	if (status == "running")      return "Running\xE2\x80\xA6";
	if (status == "done")         return "Done";
	if (status == "failed")       return "Failed";
	if (status == "cancelled")    return "Cancelled";
	if (status == "needs_review") return "Review\xE2\x80\xA6";
	if (status == "source")       return "Source File";
	if (status == "output")       return "Remux File";
	return status;
}

// ── Geometry helpers ───────────────────────────────────────────────────────────

QRect McCardDelegate::checkboxRect(const QRect& headerRow)
{
	return QRect(headerRow.left(), headerRow.top() + (headerRow.height() - kCheckW) / 2,
	             kCheckW, kCheckW);
}

void McCardDelegate::drawCheckbox(QPainter* painter, const QRect& r, bool checked,
                                    bool hovered, const QPalette& pal)
{
	painter->save();
	painter->setRenderHint(QPainter::Antialiasing);
	if (checked) {
		painter->setPen(Qt::NoPen);
		painter->setBrush(pal.color(QPalette::Highlight));
		painter->drawRoundedRect(r, 3, 3);
		QPen tick(pal.color(QPalette::HighlightedText), 1.6);
		painter->setPen(tick);
		painter->setBrush(Qt::NoBrush);
		const QPointF p1(r.left() + r.width() * 0.22, r.top() + r.height() * 0.55);
		const QPointF p2(r.left() + r.width() * 0.42, r.top() + r.height() * 0.76);
		const QPointF p3(r.left() + r.width() * 0.80, r.top() + r.height() * 0.26);
		painter->drawLine(p1, p2);
		painter->drawLine(p2, p3);
	} else {
		painter->setBrush(hovered ? pal.color(QPalette::Highlight).lighter(180) : Qt::NoBrush);
		painter->setPen(QPen(pal.color(QPalette::Mid), 1.2));
		painter->drawRoundedRect(QRectF(r).adjusted(0.5, 0.5, -0.5, -0.5), 3, 3);
	}
	painter->restore();
}

QRect McCardDelegate::playButtonRect(const QRect& contentRect, bool hasTrailer)
{
	const int bY = contentRect.top() + kFolderH + kFolderGap + (kHeaderH - kPlayBtnW) / 2;
	const int xOffset = hasTrailer ? (kPlayBtnW + kBadgeGap) : 0;
	return QRect(contentRect.right() - kPlayBtnW - xOffset, bY, kPlayBtnW, kPlayBtnW);
}

QRect McCardDelegate::trailerButtonRect(const QRect& contentRect)
{
	// Always the outer (rightmost) slot when present — play shifts left instead.
	const int bY = contentRect.top() + kFolderH + kFolderGap + (kHeaderH - kPlayBtnW) / 2;
	return QRect(contentRect.right() - kPlayBtnW, bY, kPlayBtnW, kPlayBtnW);
}

QRect McCardDelegate::imdbButtonRect(const QRect& contentRect)
{
	// Sits in the title row, just left of the (fixed-width-reserved) rating —
	// vertically centered against the row's nominal height even though the button
	// itself is slightly taller (kImdbBtnW=24 vs kFolderH=20); a couple of px of
	// visual overflow top/bottom is preferable to growing every row's layout math.
	const int y = contentRect.top() + (kFolderH - kImdbBtnW) / 2;
	return QRect(contentRect.right() - kRatingReserveW - kImdbBtnW, y, kImdbBtnW, kImdbBtnW);
}

QRect McCardDelegate::tmdbButtonRect(const QRect& contentRect, bool hasImdb)
{
	const int y = contentRect.top() + (kFolderH - kImdbBtnW) / 2;
	const int xOffset = hasImdb ? (kImdbBtnW + kBadgeGap) : 0;
	return QRect(contentRect.right() - kRatingReserveW - kImdbBtnW - xOffset, y, kImdbBtnW, kImdbBtnW);
}

QRect McCardDelegate::nfoButtonRect(const QRect& contentRect, bool hasImdb, bool hasTmdb)
{
	const int y = contentRect.top() + (kFolderH - kImdbBtnW) / 2;
	int xOffset = 0;
	if (hasImdb) xOffset += kImdbBtnW + kBadgeGap;
	if (hasTmdb) xOffset += kImdbBtnW + kBadgeGap;
	return QRect(contentRect.right() - kRatingReserveW - kImdbBtnW - xOffset, y, kImdbBtnW, kImdbBtnW);
}

int McCardDelegate::rightButtonsReserve(bool hasImdb, bool hasTmdb)
{
	const int count = (hasImdb ? 1 : 0) + (hasTmdb ? 1 : 0);
	if (count == 0) return 0;
	return count * kImdbBtnW + (count - 1) * kBadgeGap + kBadgeGap;
}

int McCardDelegate::badgeRowCount(const QList<StreamRecord>& group, int areaW, const QFontMetrics& fm)
{
	if (group.isEmpty()) return 0;
	int rows = 1, x = 0;
	for (const auto& s : group) {
		const int bW = badgeWidthFor(s, s.isOriginal, fm);
		if (x > 0 && x + bW > areaW) { rows++; x = 0; }
		x += bW + kBadgeGap;
	}
	return rows;
}

McCardDelegate::GroupCardLayout McCardDelegate::layoutGroupCard(const QRect& contentRect,
                                                                 const GroupMemberList& members,
                                                                 const QFontMetrics& fm)
{
	GroupCardLayout layout;
	layout.members.reserve(members.size());
	int y = contentRect.top() + kFolderH + kFolderGap;
	const int areaW = contentRect.width();   // IMDb/TMDB live in the shared title row now, not here

	for (int i = 0; i < members.size(); ++i) {
		const auto& gm = members.at(i);
		GroupMemberLayout ml;
		ml.headerRect = QRect(contentRect.left(), y, contentRect.width(), kHeaderH);
		ml.badgeRows  = badgeRowCount(gm.videoStreams, areaW, fm)
		              + badgeRowCount(gm.audioStreams, areaW, fm)
		              + badgeRowCount(gm.subtitleStreams, areaW, fm);
		ml.blockH     = kHeaderH + kSepGap + ml.badgeRows * (kBadgeH + kRowGap);
		layout.members.append(ml);
		y += ml.blockH;
	}
	layout.totalContentH = y - (contentRect.top() + kFolderH + kFolderGap);
	return layout;
}

QRect McCardDelegate::groupMemberPlayButtonRect(const QRect& headerRect, bool hasTrailer)
{
	const int xOffset = hasTrailer ? (kPlayBtnW + kBadgeGap) : 0;
	return QRect(headerRect.right() - kPlayBtnW - xOffset,
	            headerRect.top() + (headerRect.height() - kPlayBtnW) / 2, kPlayBtnW, kPlayBtnW);
}

QRect McCardDelegate::groupMemberTrailerButtonRect(const QRect& headerRect)
{
	// Always the outer (rightmost) slot when present — play shifts left instead.
	return QRect(headerRect.right() - kPlayBtnW,
	            headerRect.top() + (headerRect.height() - kPlayBtnW) / 2, kPlayBtnW, kPlayBtnW);
}

void McCardDelegate::drawImdbTmdbButtons(QPainter* painter, const QRect& content,
                                          bool hasImdb, bool hasTmdb) const
{
	if (hasImdb) {
		const QRect ir = imdbButtonRect(content);
		QPixmap logo;
		if (!QPixmapCache::find("imdb_logo", &logo)) {
			logo = QPixmap(":/icons/imdb.png").scaled(
			    ir.width(), ir.height(), Qt::KeepAspectRatio, Qt::SmoothTransformation);
			QPixmapCache::insert("imdb_logo", logo);
		}
		painter->save();
		painter->setRenderHint(QPainter::Antialiasing);
		// imdb.png is a plain square-cornered asset — clip to a rounded rect so it
		// matches the rounding every other button/badge/pill in the app uses.
		QPainterPath clip;
		clip.addRoundedRect(ir, 4, 4);
		painter->setClipPath(clip, Qt::IntersectClip);
		painter->setOpacity(ir.contains(m_lastMousePos) ? 1.0 : 0.75);
		const int ox = ir.left() + (ir.width()  - logo.width())  / 2;
		const int oy = ir.top()  + (ir.height() - logo.height()) / 2;
		painter->drawPixmap(ox, oy, logo);
		painter->restore();
	}

	if (hasTmdb) {
		const QRect btnRect = tmdbButtonRect(content, hasImdb);
		// tmdb.svg's <rect>/<text> carry their own explicit fill colors, so the
		// color renderSvgIcon injects on the root <svg> tag is inert here — this
		// renders the icon in its real brand colors, not a recolored silhouette.
		const QPixmap logo = renderSvgIcon(QStringLiteral(":/icons/tmdb.svg"), Qt::white,
		                                    btnRect.height(), painter->device()->devicePixelRatioF());
		painter->save();
		painter->setOpacity(btnRect.contains(m_lastMousePos) ? 1.0 : 0.75);
		painter->drawPixmap(btnRect, logo);
		painter->restore();
	}
}

void McCardDelegate::drawNfoButton(QPainter* painter, const QRect& content,
                                    bool hasImdb, bool hasTmdb, const QFont& baseFont) const
{
	const QRect btnRect = nfoButtonRect(content, hasImdb, hasTmdb);

	// "NFO" doesn't naturally fit a kImdbBtnW-wide square at the app's normal
	// text size (unlike the IMDb/TMDB logos, which just scale to the box) — so
	// shrink from the base size down to a legibility floor until it does,
	// rather than fixing one point size that'd be wrong at some DPI/zoom.
	static const QString kText = QStringLiteral("NFO");
	QFont font = baseFont;
	font.setBold(true);
	font.setPointSizeF(qMin(baseFont.pointSizeF(), 9.0));
	const int maxTextW = btnRect.width() - 4;
	while (font.pointSizeF() > 5.5 && QFontMetrics(font).horizontalAdvance(kText) > maxTextW)
		font.setPointSizeF(font.pointSizeF() - 0.5);

	painter->save();
	painter->setOpacity(btnRect.contains(m_lastMousePos) ? 1.0 : 0.75);
	painter->setRenderHint(QPainter::Antialiasing);
	painter->setPen(Qt::NoPen);
	painter->setBrush(badgeColor(QStringLiteral("edition")));
	painter->drawRoundedRect(btnRect, 4, 4);
	painter->setFont(font);
	painter->setPen(Qt::white);
	painter->drawText(btnRect.adjusted(0, -1, 0, -1), Qt::AlignCenter, kText);
	painter->restore();
}

// ── Badge drawing ──────────────────────────────────────────────────────────────

int McCardDelegate::drawBadge(QPainter* p, int x, int y, int h,
                               const QString& text, const QColor& bg, const QFont& font,
                               bool removed, bool hasTip, const QColor& cardBg, bool hovered,
                               const QString& flagLang,
                               const QMap<QString, bool>& streamFlags,
                               bool isSDH)
{
	const qreal dpr     = p->device()->devicePixelRatioF();
	const QPixmap flagPm = McLanguageFlags::flag(flagLang, kFlagH, dpr);
	const bool hasFlag = !flagPm.isNull();
	const int sdhW     = isSDH ? (kFlagH + kFlagGap) : 0;
	const int  w = QFontMetrics(font).horizontalAdvance(text) + 2 * kBadgePad
	             + (hasFlag ? kFlagW + kFlagGap : 0)
	             + sdhW;
	const QRect r(x, y, w, h);

	p->save();
	p->setRenderHint(QPainter::Antialiasing);

	const QColor actualBg = removed
		? (hovered ? bg.darker(150) : bg.darker(180))
		: (hovered ? bg.lighter(130) : bg);
	p->setBrush(actualBg);

	if (hasTip && cardBg.isValid()) {
		const qreal luma = 0.299 * cardBg.redF()
		                 + 0.587 * cardBg.greenF()
		                 + 0.114 * cardBg.blueF();
		QColor border = actualBg.lighter(luma < 0.5 ? 210 : 165);
		p->setPen(QPen(border, 1));
		p->drawRoundedRect(QRectF(r).adjusted(0.5, 0.5, -0.5, -0.5), 3, 3);
	} else {
		p->setPen(Qt::NoPen);
		p->drawRoundedRect(r, 3, 3);
	}

	int textLeft = r.left() + kBadgePad;
	if (hasFlag) {
		const QRect fr(textLeft, r.top() + (h - kFlagH) / 2, kFlagW, kFlagH);
		if (removed) p->setOpacity(0.4);
		p->drawPixmap(fr, flagPm);
		if (removed) p->setOpacity(1.0);
		textLeft += kFlagW + kFlagGap;
	}

	p->setFont(font);
	// Build set of flag chars to highlight in gold (pending additions, value=true)
	// Removed tracks always render all-white — no point highlighting a removed track's flags.
	static const QHash<QString, QChar> kFlagChar = [] {
		QHash<QString, QChar> m;
		m.insert(QStringLiteral("default"),    QChar(0x2605)); // ★
		m.insert(QStringLiteral("original"),   QChar(0x25CE)); // ◎
		m.insert(QStringLiteral("commentary"), QChar(0x270E)); // ✎
		m.insert(QStringLiteral("forced"),     QChar(0x25CF)); // ●
		return m;
	}();
	static const QColor kFlagAddedColor(0xFF, 0xB8, 0x00); // gold

	QSet<QChar> goldChars;
	if (!removed) {
		for (auto it = streamFlags.constBegin(); it != streamFlags.constEnd(); ++it) {
			if (it.value()) { // value=true means flag is being added
				const QChar c = kFlagChar.value(it.key());
				if (!c.isNull()) goldChars.insert(c);
			}
		}
	}

	const int textRectW = r.right() - kBadgePad - sdhW - textLeft + 1;
	const QColor normalColor = removed ? QColor(0xff, 0xff, 0xff, 90) : Qt::white;
	static const QChar kStarChar(0x2605); // ★ — glyph sits low in its em box; nudge up 1px

	if (goldChars.isEmpty() && !text.contains(kStarChar)) {
		p->setPen(normalColor);
		p->drawText(QRect(textLeft, r.top(), textRectW, h), Qt::AlignVCenter | Qt::AlignLeft, text);
	} else {
		// Draw text in segments: color pending-add flag chars gold, and nudge the
		// default-flag star up 1px to correct its low optical position.
		const QFontMetrics fm(font);
		int xOff     = 0;
		int segStart = 0;

		const auto flushSegment = [&](int end) {
			if (end <= segStart) return;
			const QString seg = text.mid(segStart, end - segStart);
			p->setPen(normalColor);
			p->drawText(QRect(textLeft + xOff, r.top(), textRectW - xOff, h),
			            Qt::AlignVCenter | Qt::AlignLeft, seg);
			xOff += fm.horizontalAdvance(seg);
			segStart = end;
		};

		for (int i = 0; i < text.size(); ++i) {
			if (text[i] == kStarChar) {
				flushSegment(i);
				const QString ch = text.mid(i, 1);
				p->setPen(goldChars.contains(text[i]) ? kFlagAddedColor : normalColor);
				p->drawText(QRect(textLeft + xOff, r.top() - 1, textRectW - xOff, h),
				            Qt::AlignVCenter | Qt::AlignLeft, ch);
				xOff += fm.horizontalAdvance(ch);
				segStart = i + 1;
			} else if (goldChars.contains(text[i])) {
				flushSegment(i);
				const QString ch = text.mid(i, 1);
				p->setPen(kFlagAddedColor);
				p->drawText(QRect(textLeft + xOff, r.top(), textRectW - xOff, h),
				            Qt::AlignVCenter | Qt::AlignLeft, ch);
				xOff += fm.horizontalAdvance(ch);
				segStart = i + 1;
			}
		}
		flushSegment(text.size()); // flush any trailing normal chars
	}

	// SDH icon (closed-caption) — rendered from SVG so it scales and dims correctly.
	// Must come before the strikethrough line so the line renders on top.
	if (isSDH) {
		const QPixmap sdhPm = renderSvgIcon(
		    QStringLiteral(":/icons/closed_caption.svg"), Qt::white, kFlagH, dpr);
		if (!sdhPm.isNull()) {
			const QRect sr(r.right() - kBadgePad - kFlagH,
			               r.top() + (h - kFlagH) / 2, kFlagH, kFlagH);
			if (removed) p->setOpacity(0.4);
			p->drawPixmap(sr, sdhPm);
			if (removed) p->setOpacity(1.0);
		}
	}

	if (removed) {
		const int mid = r.top() + r.height() / 2;
		p->setRenderHint(QPainter::Antialiasing, false);
		p->setPen(QPen(QColor(0xe8, 0x30, 0x30, 180), 2));
		p->drawLine(r.left() + 3, mid, r.right() - 3, mid);
	}

	p->restore();
	return w;
}

int McCardDelegate::drawEditionBadges(QPainter* p, int x, int y, int h,
                                       const QString& editionField, const QFont& font)
{
	int advanced = 0;
	const QStringList tokens = editionField.split(QStringLiteral(" & "), Qt::SkipEmptyParts);
	for (const QString& token : tokens) {
		// 3D is a format dimension detected via the same edition mechanism (see
		// EditionDetector's comment), not a narrative cut — color it like the
		// 4K badge/toolbar pill (badgeColor("video")) instead of the edition grey.
		const QColor color = token.startsWith(QLatin1String("3D"))
		                          ? badgeColor(QStringLiteral("video"))
		                          : badgeColor(QStringLiteral("edition"));
		advanced += drawBadge(p, x + advanced, y, h, token, color, font) + kBadgeGap;
	}
	return advanced;
}

QPixmap McCardDelegate::badgePixmap(const QString& text, const QString& codecType,
                                     const QFont& baseFont, qreal dpr,
                                     const QString& flagLang, bool removed)
{
	QFont f = baseFont;
	f.setPointSizeF(baseFont.pointSizeF() * 0.82); // same scale the card views use

	const QFontMetrics fm(f);
	int w = fm.horizontalAdvance(text) + 2 * kBadgePad;
	if (!McLanguageFlags::countryForLanguage(flagLang).isEmpty())
		w += kFlagW + kFlagGap;

	QPixmap pm(qCeil(w * dpr), qCeil(kBadgeH * dpr));
	pm.setDevicePixelRatio(dpr);
	pm.fill(Qt::transparent);
	QPainter p(&pm);
	drawBadge(&p, 0, 0, kBadgeH, text, badgeColor(codecType), f,
	          removed, false, {}, false, flagLang);
	p.end();
	return pm;
}

int McCardDelegate::drawBadgeRow(QPainter* p, QRect rowRect,
                                  const QList<StreamRecord>& tracks,
                                  const QSet<int>& removedIndices,
                                  const QFont& badgeFont,
                                  const QColor& cardBg,
                                  int hoveredStreamIndex,
                                  const QString& flagChangesJson) const
{
	if (tracks.isEmpty()) return 0;

	QList<StreamRecord> sorted = tracks;
	std::sort(sorted.begin(), sorted.end(), [](const StreamRecord& a, const StreamRecord& b) {
		return a.streamIndex < b.streamIndex;
	});

	// Parse pending flag changes: streamIndex → {flagName → newValue}
	QHash<int, QMap<QString, bool>> pendingChanges;
	if (!flagChangesJson.isEmpty()) {
		const QJsonArray arr = QJsonDocument::fromJson(flagChangesJson.toUtf8()).array();
		for (const QJsonValue& v : arr) {
			const QJsonObject o = v.toObject();
			pendingChanges[o[QLatin1String("streamIndex")].toInt()]
			              [o[QLatin1String("flag")].toString()] = o[QLatin1String("value")].toBool();
		}
	}

	const QColor      color = badgeColor(sorted.first().codecType);
	const QFontMetrics fm(badgeFont);
	const int maxX = rowRect.left() + rowRect.width();
	int       x    = rowRect.left();
	int       row  = 0;

	for (int i = 0; i < sorted.size(); ++i) {
		const StreamRecord& s = sorted.at(i);

		// Apply pending flag changes to a copy so the badge text reflects desired state
		// even when allStreams still holds the original DB values (e.g. after restart).
		StreamRecord displayS = s;
		const auto   pcIt     = pendingChanges.constFind(s.streamIndex);
		if (pcIt != pendingChanges.constEnd()) {
			for (auto fc = pcIt->constBegin(); fc != pcIt->constEnd(); ++fc) {
				const bool v = fc.value();
				if      (fc.key() == QLatin1String("default"))  displayS.isDefault  = v;
				else if (fc.key() == QLatin1String("forced"))   displayS.isForced   = v;
				else if (fc.key() == QLatin1String("original")) displayS.isOriginal = v;
			}
		}

		const QString text    = buildBadgeText(displayS, displayS.isOriginal);
		const int     bW      = badgeWidthFor(displayS, displayS.isOriginal, fm);
		const bool    removed = removedIndices.contains(s.streamIndex);
		const bool    isHov   = (s.streamIndex == hoveredStreamIndex);
		const bool    hasTip  = !displayS.title.isEmpty() || displayS.isDefault || displayS.isForced
		                     || displayS.isOriginal || displayS.isCommentary || displayS.isHearingImpaired;
		const bool    isLast  = (i == sorted.size() - 1);
		const bool    isSDH   = streamIsSDH(displayS);

		if (x > rowRect.left() && x + bW > maxX) {
			row++;
			x = rowRect.left();
		}
		const int bY = rowRect.top() + row * (kBadgeH + kRowGap);
		x += drawBadge(p, x, bY, kBadgeH, text, color, badgeFont,
		               removed, hasTip, cardBg, isHov,
		               s.codecType == QLatin1String("video") ? QString() : s.language,
		               pendingChanges.value(s.streamIndex),
		               isSDH);
		if (!isLast) x += kBadgeGap;
	}
	return row + 1;
}

// ── Interactive helpers ────────────────────────────────────────────────────────

bool McCardDelegate::hitTestInteractive(const QPoint& pos, const QRect& itemRect,
                                          bool hasImdb, bool hasTmdb,
                                          const QModelIndex& index, bool hasNfo) const
{
	const QRect content = itemRect.adjusted(leftContentInset(), topPad(index), -kPadH, -bottomPad(index));
	if (index.isValid() && index.data(McFileListModel::IsGroupCardRole).toBool()) {
		if (hasImdb && imdbButtonRect(titleRow(content, index)).contains(pos)) return true;
		if (hasTmdb && tmdbButtonRect(titleRow(content, index), hasImdb).contains(pos)) return true;
		const bool hasTrailer = !index.data(McFileListModel::TrailerKeyRole).toString().isEmpty();
		const auto members = index.data(McFileListModel::GroupMembersRole).value<GroupMemberList>();
		QFont badgeFont = m_view ? m_view->font() : QFont{};
		badgeFont.setPointSizeF(badgeFont.pointSizeF() * 0.82);
		const auto layout = layoutGroupCard(content, members, QFontMetrics(badgeFont));
		for (const auto& ml : layout.members) {
			if (groupMemberPlayButtonRect(ml.headerRect, hasTrailer).contains(pos)) return true;
			if (hasTrailer && groupMemberTrailerButtonRect(ml.headerRect).contains(pos)) return true;
			if (m_mode == Mode::Library && checkboxRect(ml.headerRect).contains(pos)) return true;
		}
		return false;
	}
	const QString trailerKey = m_mode == Mode::Library
		? index.data(McFileListModel::TrailerKeyRole).toString()
		: index.data(McJobListModel::TrailerKeyRole).toString();
	const bool hasTrailer = !trailerKey.isEmpty();
	if (playButtonRect(content, hasTrailer).contains(pos)) return true;
	if (hasImdb && imdbButtonRect(titleRow(content, index)).contains(pos)) return true;
	if (hasTmdb && tmdbButtonRect(titleRow(content, index), hasImdb).contains(pos)) return true;
	if (hasNfo && nfoButtonRect(titleRow(content, index), hasImdb, hasTmdb).contains(pos)) return true;
	if (m_mode == Mode::Library) {
		const QRect hdr(content.left(), content.top() + kFolderH + kFolderGap, content.width(), kHeaderH);
		if (checkboxRect(hdr).contains(pos)) return true;
	}
	if (hasTrailer && trailerButtonRect(content).contains(pos)) return true;
	return false;
}

int McCardDelegate::hitTestBadgeStreamAt(const QPoint& pos, const QRect& content, int startY,
                                          const QList<StreamRecord>& tracks, const QFontMetrics& fm) const
{
	const int badgeAreaW = content.width();
	int y = startY;

	for (const QString& type : {QStringLiteral("video"), QStringLiteral("audio"), QStringLiteral("subtitle")}) {
		QList<StreamRecord> group;
		for (const auto& s : tracks)
			if (s.codecType == type) group << s;
		if (group.isEmpty()) continue;
		std::sort(group.begin(), group.end(), [](const StreamRecord& a, const StreamRecord& b) {
			return a.streamIndex < b.streamIndex;
		});

		int numRows = 1, rx = 0;
		for (const auto& s : group) {
			const int bW = badgeWidthFor(s, s.isOriginal, fm);
			if (rx > 0 && rx + bW > badgeAreaW) { numRows++; rx = 0; }
			rx += bW + kBadgeGap;
		}
		const int typeH = numRows * kBadgeH + (numRows - 1) * kRowGap;

		if (type != QStringLiteral("video")) {
			const QRect typeRect(content.left(), y, badgeAreaW, typeH);
			if (typeRect.contains(pos)) {
				int x = content.left(), row = 0;
				for (const auto& s : group) {
					const int bW = badgeWidthFor(s, s.isOriginal, fm);
					if (x > content.left() && x + bW > content.left() + badgeAreaW)
						{ row++; x = content.left(); }
					const int by = y + row * (kBadgeH + kRowGap);
					if (QRect(x, by, bW, kBadgeH).contains(pos))
						return s.streamIndex;
					x += bW + kBadgeGap;
				}
				return -1;
			}
		}
		y += typeH + kRowGap;
	}
	return -1;
}

int McCardDelegate::hitTestBadgeStream(const QPoint& pos, const QRect& itemRect,
                                        const QList<StreamRecord>& tracks,
                                        const QFont& baseFont,
                                        bool hasImdb,
                                        bool hasTmdb,
                                        const QModelIndex& index) const
{
	const QRect content = itemRect.adjusted(leftContentInset(), topPad(index), -kPadH, -bottomPad(index));
	QFont badgeFont = baseFont;
	badgeFont.setPointSizeF(baseFont.pointSizeF() * 0.82);
	const QFontMetrics fm(badgeFont);
	// Full width — IMDb/TMDB live in the title row now, not here (hasImdb/hasTmdb
	// kept in the signature for API compatibility with existing callers).
	Q_UNUSED(hasImdb);
	Q_UNUSED(hasTmdb);

	const int startY = content.top() + kFolderH + kFolderGap + kHeaderH + kSepGap;
	return hitTestBadgeStreamAt(pos, content, startY, tracks, fm);
}

qint64 McCardDelegate::hitTestGroupMember(const QPoint& pos, const QRect& itemRect,
                                           const QModelIndex& index) const
{
	if (!index.data(McFileListModel::IsGroupCardRole).toBool()) return -1;
	const QRect content = itemRect.adjusted(leftContentInset(), topPad(index), -kPadH, -bottomPad(index));
	const auto members = index.data(McFileListModel::GroupMembersRole).value<GroupMemberList>();
	QFont badgeFont = m_view ? m_view->font() : QFont{};
	badgeFont.setPointSizeF(badgeFont.pointSizeF() * 0.82);
	const auto layout = layoutGroupCard(content, members, QFontMetrics(badgeFont));
	for (int i = 0; i < layout.members.size() && i < members.size(); ++i) {
		const auto& ml = layout.members.at(i);
		const QRect blockRect(ml.headerRect.left(), ml.headerRect.top(), ml.headerRect.width(), ml.blockH);
		if (blockRect.contains(pos))
			return members[i].fileId;
	}
	return -1;
}

McCardDelegate::GroupMemberBadgeHit McCardDelegate::hitTestGroupMemberBadgeStream(
    const QPoint& pos, const QRect& itemRect, const QModelIndex& index) const
{
	GroupMemberBadgeHit result;
	if (!index.data(McFileListModel::IsGroupCardRole).toBool()) return result;

	const QRect content = itemRect.adjusted(leftContentInset(), topPad(index), -kPadH, -bottomPad(index));
	const auto  members = index.data(McFileListModel::GroupMembersRole).value<GroupMemberList>();
	QFont badgeFont = m_view ? m_view->font() : QFont{};
	badgeFont.setPointSizeF(badgeFont.pointSizeF() * 0.82);
	const QFontMetrics fm(badgeFont);
	const auto layout = layoutGroupCard(content, members, fm);

	for (int i = 0; i < layout.members.size() && i < members.size(); ++i) {
		const auto& ml = layout.members.at(i);
		const QRect blockRect(ml.headerRect.left(), ml.headerRect.top(), ml.headerRect.width(), ml.blockH);
		if (!blockRect.contains(pos)) continue;

		// Matches paint()'s own "by = row.bottom() + kSepGap" for this member's
		// first badge row (see the isGroupCard branch below) — this member's own
		// track badges, not the card-shared streams the caller might otherwise
		// pass in.
		const int startY = ml.headerRect.bottom() + kSepGap;
		const auto& gm = members.at(i);
		QList<StreamRecord> tracks = gm.videoStreams;
		tracks += gm.audioStreams;
		tracks += gm.subtitleStreams;

		result.fileId      = gm.fileId;
		result.streamIndex = hitTestBadgeStreamAt(pos, content, startY, tracks, fm);
		return result;
	}
	return result;
}

bool McCardDelegate::editorEvent(QEvent*, QAbstractItemModel*, const QStyleOptionViewItem&, const QModelIndex&)
{
	return false;
}

bool McCardDelegate::eventFilter(QObject* obj, QEvent* event)
{
	if (!m_view || obj != m_view->viewport()) return false;

	switch (event->type()) {
	case QEvent::MouseButtonPress: {
		const auto* me = static_cast<const QMouseEvent*>(event);
		if (me->button() != Qt::LeftButton) break;
		// Use the event's own position rather than a later-polled QCursor::pos() —
		// if handlePress ends up doing slow synchronous work (e.g. a badge toggle
		// that rewrites the job's mkvmerge args), the pointer may have moved on by
		// the time anything downstream asks where it is "now".
		const QPoint       pos = me->position().toPoint();
		const QModelIndex  cur = m_view->indexAt(pos);
		if (cur.isValid())
			handlePress(pos, m_view->visualRect(cur), m_view->font(), cur);
		break;
	}
	case QEvent::MouseMove: {
		const auto*  me  = static_cast<const QMouseEvent*>(event);
		const QPoint pos = me->position().toPoint();
		m_lastMousePos = pos;

		const QModelIndex cur = m_view->indexAt(pos);
		if (QPersistentModelIndex(cur) != m_lastHoveredIndex) {
			if (m_lastHoveredIndex.isValid())
				m_view->viewport()->update(m_view->visualRect(m_lastHoveredIndex));
			m_lastHoveredIndex = QPersistentModelIndex(cur);
		}
		if (cur.isValid()) {
			m_view->viewport()->update(m_view->visualRect(cur));
			const bool hasImdb = m_mode == Mode::Library
				? !cur.data(McFileListModel::ImdbRole).toString().isEmpty()
				: !cur.data(McJobListModel::ImdbIdRole).toString().isEmpty();
			const bool hasTmdb = m_mode == Mode::Library
				? cur.data(McFileListModel::TmdbRole).toInt() > 0
				: cur.data(McJobListModel::TmdbIdRole).toInt() > 0;
			const bool hasNfo = m_mode == Mode::Library
				? cur.data(McFileListModel::FileRole).value<FileRecord>().hasSceneNfo
				: cur.data(McJobListModel::HasSceneNfoRole).toBool();

			bool overInteractive = hitTestInteractive(pos, m_view->visualRect(cur), hasImdb, hasTmdb, cur, hasNfo)
			                    || hitTestChips(pos, m_view->visualRect(cur), cur) != ChipHit::None;
			if (!overInteractive && m_mode == Mode::JobQueue
			    && (cur.data(McJobListModel::StatusRole).toString() == QLatin1String("proposed")
			        || cur.data(McJobListModel::StatusRole).toString() == QLatin1String("queued")
			        || cur.data(McJobListModel::StatusRole).toString() == QLatin1String("failed"))) {
				const auto streams = cur.data(McJobListModel::AllStreamsRole).value<QList<StreamRecord>>();
				overInteractive = (hitTestBadgeStream(pos, m_view->visualRect(cur),
				                                      streams, m_view->font(), hasImdb, hasTmdb) >= 0);
			}
			m_view->viewport()->setCursor(overInteractive ? Qt::PointingHandCursor : Qt::ArrowCursor);
		} else {
			m_view->viewport()->setCursor(Qt::ArrowCursor);
		}
		break;
	}
	case QEvent::Leave:
		m_lastMousePos = QPoint(-1, -1);
		if (m_lastHoveredIndex.isValid()) {
			m_view->viewport()->update(m_view->visualRect(m_lastHoveredIndex));
			m_lastHoveredIndex = QPersistentModelIndex();
		}
		m_view->viewport()->setCursor(Qt::ArrowCursor);
		break;

	case QEvent::Resize: {
		// Badge wrapping (and thus each card's required height) depends on the
		// viewport width — sizeHint() already knows how to recompute for a new
		// width, but nothing re-queries it on a bare resize (only model changes
		// normally trigger that), so without this the cached heights go stale and
		// the last badge row gets clipped after narrowing the window.
		const int w = m_view->viewport()->width();
		if (w != m_lastResizeWidth) {
			m_lastResizeWidth = w;
			if (m_resizeRelayoutTimer) m_resizeRelayoutTimer->start();
		}
		break;
	}

	default: break;
	}
	return false;
}

qint64 McCardDelegate::itemIdFor(const QModelIndex& index) const
{
	return m_mode == Mode::Library ? index.data(McFileListModel::FileIdRole).toLongLong()
	                               : index.data(McJobListModel::JobIdRole).toLongLong();
}

McCardDelegate::ChipHit McCardDelegate::hitTestChips(const QPoint& pos, const QRect& itemRect,
                                                     const QModelIndex& index) const
{
	if (m_mode != Mode::Library || !index.isValid()) return ChipHit::None;
	const auto it = m_chipRects.constFind(itemIdFor(index));
	if (it == m_chipRects.cend()) return ChipHit::None;
	if (!it->collection.isNull() && it->collection.translated(itemRect.topLeft()).contains(pos))
		return ChipHit::Collection;
	if (!it->status.isNull() && it->status.translated(itemRect.topLeft()).contains(pos))
		return ChipHit::Status;
	return ChipHit::None;
}

bool McCardDelegate::handlePress(const QPoint& pos, const QRect& itemRect,
                                  const QFont& viewFont, const QModelIndex& index)
{
	if (!index.isValid()) return false;
	switch (hitTestChips(pos, itemRect, index)) {
	case ChipHit::Collection: emit collectionChipClicked(index); return true;
	case ChipHit::Status:     emit statusPillClicked(index);     return true;
	case ChipHit::None:       break;
	}
	const QRect content = itemRect.adjusted(leftContentInset(), topPad(index), -kPadH, -bottomPad(index));

	if (index.data(McFileListModel::IsGroupCardRole).toBool()) {
		const bool hasImdb = !index.data(McFileListModel::ImdbRole).toString().isEmpty();
		const bool hasTmdb = index.data(McFileListModel::TmdbRole).toInt() > 0;
		if (hasImdb && imdbButtonRect(titleRow(content, index)).contains(pos)) {
			emit imdbPageRequested(index);
			return true;
		}
		if (hasTmdb && tmdbButtonRect(titleRow(content, index), hasImdb).contains(pos)) {
			emit tmdbPageRequested(index);
			return true;
		}

		// One trailer per movie, shared by every edition — a click on any member's
		// trailer icon opens the same YouTube link, so this re-emits trailerRequested
		// with the card's own index rather than needing a per-member variant.
		const bool hasTrailer = !index.data(McFileListModel::TrailerKeyRole).toString().isEmpty();

		const auto members = index.data(McFileListModel::GroupMembersRole).value<GroupMemberList>();
		QFont badgeFont = viewFont;
		badgeFont.setPointSizeF(badgeFont.pointSizeF() * 0.82);
		const auto layout = layoutGroupCard(content, members, QFontMetrics(badgeFont));
		for (int i = 0; i < layout.members.size() && i < members.size(); ++i) {
			const QRect& headerRow = layout.members.at(i).headerRect;
			if (m_mode == Mode::Library && checkboxRect(headerRow).contains(pos)) {
				emit checkToggleRequested(members[i].fileId);
				return true;
			}
			if (hasTrailer && groupMemberTrailerButtonRect(headerRow).contains(pos)) {
				emit trailerRequested(index);
				return true;
			}
			if (groupMemberPlayButtonRect(headerRow, hasTrailer).contains(pos)) {
				emit groupMemberPlayRequested(index, members[i].fileId);
				return true;
			}
		}
		return false;   // no card-level play button on a mega card
	}

	if (m_mode == Mode::Library) {
		const QRect hdr(content.left(), content.top() + kFolderH + kFolderGap, content.width(), kHeaderH);
		if (checkboxRect(hdr).contains(pos)) {
			emit checkToggleRequested(index.data(McFileListModel::FileIdRole).toLongLong());
			return true;
		}
	}

	const QString trailerKey = m_mode == Mode::Library
		? index.data(McFileListModel::TrailerKeyRole).toString()
		: index.data(McJobListModel::TrailerKeyRole).toString();
	const bool hasTrailer = !trailerKey.isEmpty();
	if (hasTrailer && trailerButtonRect(content).contains(pos)) {
		emit trailerRequested(index);
		return true;
	}

	if (playButtonRect(content, hasTrailer).contains(pos)) {
		emit playRequested(index);
		return true;
	}

	const bool hasImdb = m_mode == Mode::Library
		? !index.data(McFileListModel::ImdbRole).toString().isEmpty()
		: !index.data(McJobListModel::ImdbIdRole).toString().isEmpty();
	if (hasImdb && imdbButtonRect(titleRow(content, index)).contains(pos)) {
		emit imdbPageRequested(index);
		return true;
	}

	const bool hasTmdb = m_mode == Mode::Library
		? index.data(McFileListModel::TmdbRole).toInt() > 0
		: index.data(McJobListModel::TmdbIdRole).toInt() > 0;
	if (hasTmdb && tmdbButtonRect(titleRow(content, index), hasImdb).contains(pos)) {
		emit tmdbPageRequested(index);
		return true;
	}

	// No mega-card equivalent (see drawNfoButton) — this only ever fires for a
	// single-file row, in either Library or Job Queue mode.
	const bool hasNfo = m_mode == Mode::Library
		? index.data(McFileListModel::FileRole).value<FileRecord>().hasSceneNfo
		: index.data(McJobListModel::HasSceneNfoRole).toBool();
	if (hasNfo && nfoButtonRect(titleRow(content, index), hasImdb, hasTmdb).contains(pos)) {
		emit nfoViewRequested(index);
		return true;
	}

	if (m_mode == Mode::JobQueue
	    && (index.data(McJobListModel::StatusRole).toString() == QLatin1String("proposed")
	        || index.data(McJobListModel::StatusRole).toString() == QLatin1String("queued")
	        || index.data(McJobListModel::StatusRole).toString() == QLatin1String("failed"))) {
		const auto streams   = index.data(McJobListModel::AllStreamsRole).value<QList<StreamRecord>>();
		const int  streamIdx = hitTestBadgeStream(pos, itemRect, streams, viewFont, hasImdb, hasTmdb, index);
		if (streamIdx >= 0) {
			emit streamToggleRequested(index, streamIdx);
			return true;
		}
	}

	return false;
}

bool McCardDelegate::helpEvent(QHelpEvent* event, QAbstractItemView* view,
                                const QStyleOptionViewItem& option,
                                const QModelIndex& index)
{
	if (event->type() != QEvent::ToolTip)
		return QStyledItemDelegate::helpEvent(event, view, option, index);

	switch (hitTestChips(event->pos(), option.rect, index)) {
	case ChipHit::Collection:
		QToolTip::showText(event->globalPos(), tr("Show in Group by Collection"), view);
		return true;
	case ChipHit::Status:
		QToolTip::showText(event->globalPos(), tr("Show in job queue"), view);
		return true;
	case ChipHit::None:
		break;
	}

	// Clear logo → the text title it replaced (stylized logos can be hard to read).
	if (const auto it = m_chipRects.constFind(itemIdFor(index));
	    it != m_chipRects.cend() && !it->logo.isNull()
	    && it->logo.translated(option.rect.topLeft()).contains(event->pos())) {
		QToolTip::showText(event->globalPos(), it->logoTitle, view);
		return true;
	}

	const QRect content = option.rect.adjusted(leftContentInset(), topPad(index), -kPadH, -bottomPad(index));
	const CardData d = fetchData(index);

	// IMDb button tooltip
	if (!d.imdbId.isEmpty() && imdbButtonRect(titleRow(content, index)).contains(event->pos())) {
		QToolTip::showText(event->globalPos(), tr("Open IMDb page — %1").arg(d.imdbId), view);
		return true;
	}

	// TMDB button tooltip
	if (d.tmdbId > 0 && tmdbButtonRect(titleRow(content, index), !d.imdbId.isEmpty()).contains(event->pos())) {
		QToolTip::showText(event->globalPos(), tr("Open TMDB page — %1").arg(d.tmdbId), view);
		return true;
	}

	// NFO viewer button tooltip
	if (d.hasSceneNfo
	    && nfoButtonRect(titleRow(content, index), !d.imdbId.isEmpty(), d.tmdbId > 0).contains(event->pos())) {
		QToolTip::showText(event->globalPos(), tr("View scene NFO"), view);
		return true;
	}

	// Trailer button tooltip
	if (!d.trailerKey.isEmpty() && trailerButtonRect(content).contains(event->pos())) {
		QToolTip::showText(event->globalPos(), tr("Play trailer on YouTube"), view);
		return true;
	}

	// Play button tooltip
	if (playButtonRect(content, !d.trailerKey.isEmpty()).contains(event->pos())) {
		QToolTip::showText(event->globalPos(), tr("Play in default player"), view);
		return true;
	}

	// Storage-group chip tooltip — mirrors the chip's position/size in paint().
	if (m_showGroupBadge) {
		const QRect hdr(content.left(), content.top() + kFolderH + kFolderGap,
		                content.width(), kHeaderH);
		const QRect playBtn = playButtonRect(content, !d.trailerKey.isEmpty());

		const int   chipW = groupChipWidth(d.storageGroup, option.font);
		const QRect chipRect(playBtn.left() - kBadgeGap - chipW,
		                     hdr.top() + (hdr.height() - kBadgeH) / 2, chipW, kBadgeH);
		if (chipRect.contains(event->pos())) {
			QToolTip::showText(event->globalPos(), tr("Storage group %1").arg(d.storageGroup), view);
			return true;
		}
	}

	// Status pill tooltip (Job Queue only) — shows when the job last left
	// "running": Done → completed time, Failed/Cancelled → when that happened,
	// needs_review → when it was flagged. Proposed/Queued/Running have no
	// terminal timestamp yet, so they fall through with no tooltip.
	// Geometry mirrors the pill's position/size in paint() exactly, since
	// that's the only place it's otherwise computed.
	if (m_mode == Mode::JobQueue) {
		const QRect hdr(content.left(), content.top() + kFolderH + kFolderGap,
		                content.width(), kHeaderH);
		const QRect playBtn = playButtonRect(content, !d.trailerKey.isEmpty());
		int rightEdgeForFilename = playBtn.left() - kBadgeGap;
		if (m_showGroupBadge)
			rightEdgeForFilename -= groupChipWidth(d.storageGroup, option.font) + kBadgeGap;

		// Mirrors the duration/size block paint() draws before the status pill —
		// see there for why it's positioned here.
		{
			QString metaText;
			if (d.durationSec > 0) metaText = formatDuration(d.durationSec);
			if (d.sizeBytes    > 0) metaText += (metaText.isEmpty() ? QString() : QStringLiteral("  ")) + formatSize(d.sizeBytes);
			if (!metaText.isEmpty()) {
				QFont metaFont = option.font;
				metaFont.setPointSizeF(option.font.pointSizeF() * 0.80);
				rightEdgeForFilename -= QFontMetrics(metaFont).horizontalAdvance(metaText) + 8;
			}
		}

		QFont pillFont = option.font;
		pillFont.setPointSizeF(option.font.pointSizeF() * 0.80);
		QString pillText = statusLabel(d.status);
		if (d.status == QLatin1String("running") && d.progress > 0) {
			const QString phase = d.phaseLabel.isEmpty() ? tr("Running") : d.phaseLabel;
			pillText = QStringLiteral("%1 %2%\xE2\x80\xA6").arg(phase).arg(d.progress);
		}
		const bool isPending = (d.status == QLatin1String("proposed")
		                     || d.status == QLatin1String("queued")
		                     || d.status == QLatin1String("source")
		                     || d.status == QLatin1String("running"));
		const qint64 displaySavedBytes = isPending && d.sizeBytes > 0
			? estimateSavingBytes(d.allStreams, d.removedIndices, d.sizeBytes, d.durationSec)
			: d.status == QLatin1String("done") ? d.savedBytes : 0;
		if (displaySavedBytes > 0) {
			const QString prefix = isPending ? QStringLiteral("~-") : QStringLiteral("-");
			const double  gb     = displaySavedBytes / 1073741824.0;
			const QString saved  = gb >= 1.0
				? QStringLiteral("%1%2 GB").arg(prefix).arg(gb, 0, 'f', 2)
				: QStringLiteral("%1%2 MB").arg(prefix).arg(displaySavedBytes / 1048576.0, 0, 'f', 1);
			pillText += QStringLiteral("  %1").arg(saved);
		}
		const int  pillW = QFontMetrics(pillFont).horizontalAdvance(pillText) + 2 * kBadgePad;
		const int  pillX = rightEdgeForFilename - pillW;
		const int  pillY = hdr.top() + (hdr.height() - kBadgeH) / 2;
		const QRect pillRect(pillX, pillY, pillW, kBadgeH);

		if (pillRect.contains(event->pos())) {
			QString tip;
			if (d.finishedAt > 0) {
				const QString when = QLocale().toString(
					QDateTime::fromSecsSinceEpoch(d.finishedAt), QLocale::ShortFormat);
				if (d.status == QLatin1String("done"))
					tip = tr("Completed %1").arg(when);
				else if (d.status == QLatin1String("failed"))
					tip = tr("Failed %1").arg(when);
				else if (d.status == QLatin1String("cancelled"))
					tip = tr("Cancelled %1").arg(when);
				else if (d.status == QLatin1String("needs_review"))
					tip = tr("Flagged for review %1").arg(when);
			}
			if (!tip.isEmpty())
				QToolTip::showText(event->globalPos(), tip, view);
			else
				QToolTip::hideText();
			return true;
		}
	}

	QFont badgeFont = option.font;
	badgeFont.setPointSizeF(option.font.pointSizeF() * 0.82);
	const QFontMetrics fm(badgeFont);
	// Full width — IMDb/TMDB live in the title row now, not here.
	const int badgeAreaW = content.width();

	int y = content.top() + kFolderH + kFolderGap + kHeaderH + kSepGap;

	for (const QString& type : {QStringLiteral("video"), QStringLiteral("audio"), QStringLiteral("subtitle")}) {
		const QList<StreamRecord>& group = (type=="video" ? d.videoStreams : type=="audio" ? d.audioStreams : d.subtitleStreams);
		const auto& g = group.isEmpty() ? [&]() -> const QList<StreamRecord>& {
			static thread_local QList<StreamRecord> fb; fb.clear();
			for (const auto& s : d.allStreams) if (s.codecType == type) fb << s;
			return fb;
		}() : group;
		if (g.isEmpty()) continue;

		int numRows = 1, rx = 0;
		for (const auto& s : g) {
			const int bW = badgeWidthFor(s, s.isOriginal, fm);
			if (rx > 0 && rx + bW > badgeAreaW) { numRows++; rx = 0; }
			rx += bW + kBadgeGap;
		}
		const int typeH = numRows * kBadgeH + (numRows - 1) * kRowGap;
		const QRect typeRect(content.left(), y, badgeAreaW, typeH);

		if (typeRect.contains(event->pos())) {
			int x = content.left(), row = 0;
			for (const auto& s : g) {
				const int bW = badgeWidthFor(s, s.isOriginal, fm);
				if (x > content.left() && x + bW > content.left() + badgeAreaW)
					{ row++; x = content.left(); }
				const int by = y + row * (kBadgeH + kRowGap);
				if (QRect(x, by, bW, kBadgeH).contains(event->pos())) {
					static const RegexClassifier clf;
					const auto cls = clf.classify(s.title, s.language, s.codecName);
					QStringList lines;
					if (!s.title.isEmpty())  lines << s.title;
					if (!s.language.isEmpty() && s.language != QLatin1String("und"))
						lines << tr("Language: %1 (%2)")
						         .arg(McLanguageFlags::displayName(s.language), s.language);
					else if (s.codecType == QLatin1String("subtitle") && s.isExternal
					         && !s.externalPath.isEmpty()) {
						const QStringList cues = subtitlePreviewCues(s.externalPath);
						if (cues.isEmpty()) {
							lines << tr("No language detected \xE2\x80\x94 right-click to set");
						} else {
							lines << tr("No language detected \xE2\x80\x94 right-click to set")
							      << QString()
							      << QStringLiteral("\xE2\x80\xA6");
							for (const QString& cue : cues)
								lines << QStringLiteral("\xE2\x80\x9C%1\xE2\x80\x9D").arg(cue);
							lines << QStringLiteral("\xE2\x80\xA6");
						}
					}
					// Job Queue only: surface a pending "set language" change queued
					// via the Library view's badge menu, before the job actually runs.
					if (!d.flagChangesJson.isEmpty()) {
						const QJsonArray changes =
							QJsonDocument::fromJson(d.flagChangesJson.toUtf8()).array();
						for (const QJsonValue& v : changes) {
							const QJsonObject o = v.toObject();
							if (o[QLatin1String("streamIndex")].toInt() == s.streamIndex
							        && o[QLatin1String("flag")].toString() == QLatin1String("language")) {
								lines << tr("Pending: language will be set to %1")
								         .arg(McLanguageFlags::displayName(
								             o[QLatin1String("value")].toString()));
								break;
							}
						}
					}
					if (s.isDefault)         lines << tr("\xE2\x98\x85  Default track");
					if (s.isForced)          lines << tr("\xE2\x97\x8F  Forced");
					if (s.isOriginal)        lines << tr("\xE2\x97\x8E  Original-language track");
					if (s.isCommentary)      lines << tr("\xE2\x9C\x8E  Commentary");
					const bool isSdhFlag = streamIsSDH(s);
					if (isSdhFlag) lines << tr("SDH subtitle");
					if (s.codecType == QLatin1String("video") && !s.hdrFormat.isEmpty()) {
						QString hdr = s.hdrFormat;
						if (s.hdrFormat == QLatin1String("DolbyVision")) {
							const QString dv = DolbyVisionInfo::label(s.dvProfile, s.dvBlCompatId, s.dvElPresent, s.dvElType);
							if (!dv.isEmpty()) hdr += ", " + dv;
						}
						if (s.maxCll > 0 || s.maxFall > 0)
							hdr += QString("  MaxCLL %1 / MaxFALL %2 nits").arg(s.maxCll).arg(s.maxFall);
						lines << tr("HDR: %1").arg(hdr);
						if (!s.masteringDisplay.isEmpty())
							lines << tr("Mastering display: %1").arg(s.masteringDisplay);
					}
					// Skip types already conveyed by a flag line above (Forced/Commentary/SDH) —
					// restating them here would just repeat the same fact a third time.
					const bool clsAlreadyShown =
					    (cls.type == TrackType::Forced && s.isForced)
					    || (cls.type == TrackType::Commentary && s.isCommentary)
					    || ((cls.type == TrackType::Sdh || cls.type == TrackType::HearingImpaired) && isSdhFlag);
					if (cls.type != TrackType::Main && !clsAlreadyShown) {
						QString typeName;
						switch (cls.type) {
						case TrackType::Commentary:      typeName = tr("Commentary");       break;
						case TrackType::Sdh:             typeName = tr("SDH");              break;
						case TrackType::HearingImpaired: typeName = tr("Hearing impaired"); break;
						case TrackType::Forced:          typeName = tr("Forced subtitle");  break;
						case TrackType::Signs:           typeName = tr("Signs / songs");    break;
						default: break;
						}
						if (!typeName.isEmpty())
							lines << tr("%1  (%2% confidence)").arg(typeName).arg(qRound(cls.confidence * 100));
					}
					if (!lines.isEmpty())
						QToolTip::showText(event->globalPos(), lines.join('\n'), view);
					else
						QToolTip::hideText();
					return true;
				}
				x += bW + kBadgeGap;
			}
		}
		y += typeH + kRowGap;
	}

	// Job queue: hover over the exposed-green sliver of the live size bar (the part of
	// mkvmerge's progress not yet covered by the blue output-bytes-written extent) →
	// show bytes reclaimed so far. The bar itself is only 3px tall, so pad the hit area
	// vertically to make it easy to land on.
	if (m_mode == Mode::JobQueue && d.status == QLatin1String("running") && d.progress > 0 && d.sizeBytes > 0) {
		const QRect barRect(option.rect.left(), option.rect.bottom() - 2, option.rect.width(), 3);
		if (barRect.adjusted(0, -6, 0, 6).contains(event->pos())) {
			const double redTarget  = qBound(0.0, d.progress / 100.0, 1.0);
			const double blueTarget = qBound(0.0, double(d.outputSizeBytes) / double(d.sizeBytes), 1.0);
			const int    blueW      = static_cast<int>(barRect.width() * blueTarget);
			const int    redW       = static_cast<int>(barRect.width() * redTarget);
			if (event->pos().x() >= barRect.left() + blueW && event->pos().x() <= barRect.left() + redW) {
				const qint64 savedSoFar = qMax<qint64>(0, qint64(d.sizeBytes * redTarget) - d.outputSizeBytes);
				QToolTip::showText(event->globalPos(),
				                    tr("~%1 reclaimed so far").arg(formatSize(savedSoFar)), view);
				return true;
			}
		}
	}

	QToolTip::hideText();
	return true;
}

// ── sizeHint ──────────────────────────────────────────────────────────────────

QSize McCardDelegate::sizeHint(const QStyleOptionViewItem& option,
                                const QModelIndex& index) const
{
	// No "is this cache entry for the current width" check here: with
	// setUniformItemSizes(false), Qt's own scrollbar-range bookkeeping queries
	// sizeHint() for the *entire* model (not just visible rows) whenever it
	// needs to recompute total content height — which happens right after any
	// resize settles. A per-lookup width check would make literally every
	// cached row a miss the instant the viewport width changes even slightly
	// (every entry was necessarily cached at the old width), turning that
	// internal full-list walk into a synchronous, multi-second recompute of
	// every card's badge-wrap height. Serving a stale cached height is fine —
	// paint() always draws with the live width regardless of what sizeHint()
	// returns — so relayoutVisibleRows() alone owns invalidation (visible rows
	// + a small buffer, debounced until resize or scroll actually settles).
	const qint64 itemId = (m_mode == Mode::Library)
	    ? index.data(McFileListModel::FileIdRole).toLongLong()
	    : index.data(McJobListModel::JobIdRole).toLongLong();
	const int w = m_view ? m_view->viewport()->width() : option.rect.width();
	const auto cached = m_sizeCache.constFind(itemId);
	if (cached != m_sizeCache.constEnd() && (!m_clearLogos || m_logoExtraCache.contains(itemId)))
		return *cached;

	const CardData d = fetchData(index);

	{
		QFont badgeFont = option.font;
		badgeFont.setPointSizeF(option.font.pointSizeF() * 0.82);
		if (badgeFont != m_badgeFont) {
			m_badgeFont = badgeFont;
			m_badgeFm   = QFontMetrics(badgeFont);
		}
	}
	const QFontMetrics& fm = m_badgeFm;
	const int totalContentW = w - leftContentInset() - kPadH;

	if (d.isGroupCard) {
		// Mega card: title row, then per-member header + real track-badge rows —
		// see layoutGroupCard() (shared with paint() and hit-testing). IMDb/TMDB
		// live in the shared title row now, so they don't factor in here.
		const QRect pseudoContent(0, 0, totalContentW, 0);
		const auto  layout = layoutGroupCard(pseudoContent, d.groupMembers, fm);
		const int banner  = collectionBannerH(index);
		const int footer  = collectionFooterH(index);
		const int natural = kPadV + banner + kFolderH + kFolderGap + layout.totalContentH + kPadBottom + footer;
		// A multi-version mega card outgrows minRowH(), leaving no slack for the
		// logo band — so reserve the full band here, or its logo shrinks to the
		// plain title row while single-file cards get the full-size one.
		const int logoReserve = (m_clearLogos && !d.logoPath.isEmpty())
		    ? kLogoBandMaxExtra - qMax(0, kRowGap + kPadBottom - kPosterGap) : 0;
		const int h = qMax(natural + logoReserve, minRowH() + banner + footer);
		const QSize result{w, h};
		m_sizeCache.insert(itemId, result);
		m_logoExtraCache.insert(itemId, d.logoPath.isEmpty() ? 0 : logoExtraFor(h, natural));
		return result;
	}

	// IMDb/TMDB live in the title row now (not here), so track badges get the full width.
	const int badgeAreaW = totalContentW;

	// Job Queue's CardData only ever pre-populates videoStreams (fetchData derives
	// it from allStreams for the 4K badge) — audioStreams/subtitleStreams are always
	// empty there. paint()'s drawGroup() falls back to building each TYPE from
	// allStreams independently whenever that type's pre-group is empty; mirror that
	// exactly here, per type, rather than an all-or-nothing switch — a card-wide
	// "any pre-group non-empty → trust all three" check (the previous approach)
	// left Job Queue cards' audio/subtitle rows silently uncounted (videoStreams
	// alone made the check pass), undersizing the row so paint()'s real audio/
	// subtitle badges spilled past what the list view allocated for it.
	int totalRows = 0;
	const QList<StreamRecord>* preGroups[3] = { &d.videoStreams, &d.audioStreams, &d.subtitleStreams };
	const QString               types[3]    = { QStringLiteral("video"), QStringLiteral("audio"),
	                                            QStringLiteral("subtitle") };
	for (int t = 0; t < 3; ++t) {
		QList<StreamRecord> fallback;
		const QList<StreamRecord>* groupPtr = preGroups[t];
		if (groupPtr->isEmpty() && !d.allStreams.isEmpty()) {
			for (const auto& s : d.allStreams)
				if (s.codecType == types[t]) fallback << s;
			groupPtr = &fallback;
		}
		const auto& group = *groupPtr;
		if (group.isEmpty()) continue;
		int rows = 1, x = 0;
		for (const auto& s : group) {
			const int bW = badgeWidthFor(s, s.isOriginal, fm);
			if (x > 0 && x + bW > badgeAreaW) { rows++; x = 0; }
			x += bW + kBadgeGap;
		}
		totalRows += rows;
	}

	// Each group advances y by rows*(kBadgeH+kRowGap), including a trailing kRowGap.
	// Use the same formula so sizeHint matches what paint actually draws.
	// Enforce a minimum of 3 track rows so cards never shrink below a consistent
	// floor; cards with more rows than 3 simply grow to show them all.
	const int trackH = qMax(totalRows, 3) * (kBadgeH + kRowGap);
	const int banner  = collectionBannerH(index);
	const int footer  = collectionFooterH(index);
	const int natural = kPadV + banner + kFolderH + kFolderGap + kHeaderH + kSepGap + trackH + kPadBottom + footer;
	const int h       = qMax(natural, minRowH() + banner + footer);
	const QSize result{w, h};
	m_sizeCache.insert(itemId, result);
	m_logoExtraCache.insert(itemId, d.logoPath.isEmpty() ? 0 : logoExtraFor(h, natural));
	return result;
}

int McCardDelegate::logoExtraFor(int cardH, int naturalH)
{
	// The slack below the content, plus the amount the bottom margin (trailing
	// row gap + kPadBottom) exceeds the gap left of the badges (kPosterGap) — so
	// a logo card's margin under its last badge row matches the one on its left.
	const int bottomExcess = qMax(0, kRowGap + kPadBottom - kPosterGap);
	if (cardH - naturalH <= 0) return 0;
	return qBound(0, cardH - naturalH + bottomExcess, kLogoBandMaxExtra);
}

int McCardDelegate::logoExtra(const QModelIndex& index) const
{
	if (!m_clearLogos || !index.isValid()) return 0;
	const qint64 itemId = (m_mode == Mode::Library)
	    ? index.data(McFileListModel::FileIdRole).toLongLong()
	    : index.data(McJobListModel::JobIdRole).toLongLong();
	auto it = m_logoExtraCache.constFind(itemId);
	if (it == m_logoExtraCache.constEnd() && m_view) {
		// Not laid out yet — sizeHint() computes and caches it.
		QStyleOptionViewItem opt;
		opt.font = m_view->font();
		opt.rect = QRect(0, 0, m_view->viewport()->width(), 0);
		sizeHint(opt, index);
		it = m_logoExtraCache.constFind(itemId);
	}
	return it == m_logoExtraCache.constEnd() ? 0 : *it;
}

void McCardDelegate::clearSizeCache()   { m_sizeCache.clear(); m_logoExtraCache.clear(); }
void McCardDelegate::invalidateSizeCacheFor(qint64 itemId) { m_sizeCache.remove(itemId); m_logoExtraCache.remove(itemId); }

int McCardDelegate::posterColumnWidth() const
{
	return m_tmdbConfigured ? kPosterW : 0;
}

int McCardDelegate::leftContentInset() const
{
	const int col = posterColumnWidth();
	return col > 0 ? col + kPosterGap : kPadH;
}

void McCardDelegate::relayoutVisibleRows()
{
	// Do NOT clear the whole m_sizeCache here, and do NOT let sizeHint() gate
	// cache hits on the current width (see its comment) — with
	// setUniformItemSizes(false), Qt's own scrollbar-range bookkeeping needs
	// every row's height, so whenever it walks the full list after receiving
	// even one sizeHintChanged, a wiped/width-invalidated cache means it hits
	// a miss (and a slow badge-width recompute) for every one of potentially
	// thousands of rows — that full-table walk happening inside Qt's own
	// internals, after this function returns, is what the multi-second stall
	// after restoring from maximized actually was. Only entries for the rows
	// we're about to explicitly relayout are removed here; every other
	// (possibly stale) entry stays cached so Qt's internal walk gets a fast
	// hit for it. Far-off-screen rows self-correct the moment they actually
	// scroll into view, since the scrollbar's valueChanged also debounces into
	// a call to this same function (see the constructor) — not via sizeHint()
	// noticing a width mismatch on its own.
	if (!m_view) return;

	QAbstractItemModel* model = m_view->model();
	if (!model || model->rowCount() == 0) return;

	const QRect viewportRect = m_view->viewport()->rect();
	const QModelIndex topIdx    = m_view->indexAt(viewportRect.topLeft());
	const QModelIndex bottomIdx = m_view->indexAt(viewportRect.bottomLeft());
	const int topRow    = topIdx.isValid()    ? topIdx.row()    : 0;
	const int bottomRow = bottomIdx.isValid() ? bottomIdx.row() : model->rowCount() - 1;

	constexpr int kBuffer = 5;
	const int firstRow = qMax(0, topRow - kBuffer);
	const int lastRow  = qMin(model->rowCount() - 1, bottomRow + kBuffer);
	for (int row = firstRow; row <= lastRow; ++row) {
		const QModelIndex idx = model->index(row, 0);
		const qint64 itemId = (m_mode == Mode::Library)
		    ? idx.data(McFileListModel::FileIdRole).toLongLong()
		    : idx.data(McJobListModel::JobIdRole).toLongLong();
		m_sizeCache.remove(itemId);
		emit sizeHintChanged(idx);
	}

	m_view->viewport()->update();
}

void McCardDelegate::setTmdbConfigured(bool configured)
{
	if (m_tmdbConfigured == configured) return;
	m_tmdbConfigured = configured;
	m_sizeCache.clear();
	if (!m_view) return;
	if (QAbstractItemModel* model = m_view->model()) {
		for (int row = 0; row < model->rowCount(); ++row)
			emit sizeHintChanged(model->index(row, 0));
	}
	m_view->viewport()->update();
}

void McCardDelegate::setClearLogosEnabled(bool enabled)
{
	if (m_clearLogos == enabled) return;
	m_clearLogos = enabled;
	// Heights don't change, but every card's layout does — same relayout as setTmdbConfigured.
	m_sizeCache.clear();
	m_logoExtraCache.clear();
	if (!m_view) return;
	if (QAbstractItemModel* model = m_view->model()) {
		for (int row = 0; row < model->rowCount(); ++row)
			emit sizeHintChanged(model->index(row, 0));
	}
	m_view->viewport()->update();
}

void McCardDelegate::setMultiGroupBadgeEnabled(bool enabled)
{
	if (m_showGroupBadge == enabled) return;
	m_showGroupBadge = enabled;
	// No size-cache invalidation needed — the chip doesn't change card height.
	if (m_view) m_view->viewport()->update();
}

void McCardDelegate::setFanartOpacity(double opacity)
{
	opacity = qBound(0.0, opacity, 1.0);
	if (qFuzzyCompare(m_fanartOpacity + 1.0, opacity + 1.0)) return;
	m_fanartOpacity = opacity;
	if (m_view) m_view->viewport()->update();
}

void McCardDelegate::setActiveDateSortOrder(int order)
{
	if (m_activeDateSortOrder == order) return;
	m_activeDateSortOrder = order;
	// No size-cache invalidation — the title row's height is fixed regardless of
	// whether the date label is drawn; only the paint needs to change.
	if (m_view) m_view->viewport()->update();
}

// ── paint ─────────────────────────────────────────────────────────────────────

void McCardDelegate::paint(QPainter* painter, const QStyleOptionViewItem& option,
                            const QModelIndex& index) const
{
	const CardData d = fetchData(index);
	const bool hasImdb = !d.imdbId.isEmpty();
	const bool hasTmdb = d.tmdbId > 0;

	painter->save();

	// ── Background ────────────────────────────────────────────────────────────
	const bool      sel = option.state & QStyle::State_Selected;
	const QPalette& pal = option.palette;
	const QColor    bg  = sel
		? pal.color(QPalette::Highlight)
		: (index.row() % 2 == 0
			? pal.color(QPalette::Base)
			: pal.color(QPalette::AlternateBase));

	painter->fillRect(option.rect, bg);
	painter->setPen(QPen(pal.color(QPalette::Mid), 1));
	painter->drawLine(option.rect.bottomLeft(), option.rect.bottomRight());

	// ── Fanart backdrop (dimmed background) ───────────────────────────────────
	if (!d.fanartPath.isEmpty()) {
		QPixmap fanart;
		const QString fanartKey = QStringLiteral("fanart:%1:%2:%3")
		                              .arg(d.fanartPath)
		                              .arg(s_fanartVersions.value(d.fanartPath, 0))
		                              .arg(option.rect.width());
		const bool resizing = m_resizeRelayoutTimer && m_resizeRelayoutTimer->isActive();
		if (!QPixmapCache::find(fanartKey, &fanart)) {
			if (resizing) {
				fanart = s_fanartLastScaled.value(d.fanartPath);
			} else {
				QPixmap raw = s_fanartRawCache.value(d.fanartPath);
				if (raw.isNull() && m_view && m_view->viewport())
					requestAsyncFanart(d.fanartPath, m_view->viewport());
				if (!raw.isNull()) {
					fanart = raw.scaled(option.rect.size(), Qt::KeepAspectRatioByExpanding,
					                    Qt::SmoothTransformation);
					QPixmapCache::insert(fanartKey, fanart);
					s_fanartLastScaled.insert(d.fanartPath, fanart);
				}
			}
		}
		if (!fanart.isNull()) {
			painter->save();
			painter->setClipRect(option.rect);
			// Mega cards are much taller, so the backdrop already shows far more of
			// the image than a normal row's "sliver" crop — bumped further here since
			// it's meant to read as the card's dominant visual, not a subtle wash.
			painter->setOpacity(d.isGroupCard ? qBound(0.0, m_fanartOpacity * 6.0, 0.45) : m_fanartOpacity);
			const int ox = (fanart.width()  - option.rect.width())  / 2;
			const int oy = (fanart.height() - option.rect.height()) / 2;
			painter->drawPixmap(option.rect.left() - ox, option.rect.top() - oy, fanart);
			painter->restore();
		}
	}

	// ── Poster column ─────────────────────────────────────────────────────────
	// Collapsed to 0 when TMDB isn't configured, since no poster will ever
	// arrive — see setTmdbConfigured.
	const int   bannerH  = d.collectionBanner.isEmpty() ? 0 : kCollectionBannerH;
	const int   footerH  = d.collectionFooter ? kCollectionFooterH : 0;
	const QRect cardRect = option.rect.adjusted(0, bannerH, 0, -footerH);
	const QRect posterRect(cardRect.left(), cardRect.top(),
	                       posterColumnWidth(), cardRect.height());
	if (m_tmdbConfigured && !d.posterPath.isEmpty()) {
		QPixmap pm;
		// Cache keyed by path+version only — NOT card height — so poster survives
		// resize events where badge reflow changes card height (avoids disk re-read
		// and SmoothTransformation re-scale on every resize).
		const QString cacheKey = QStringLiteral("poster:%1:%2")
		                             .arg(d.posterPath).arg(d.posterVersion);
		if (!QPixmapCache::find(cacheKey, &pm)) {
			if (m_view && m_view->viewport())
				requestAsyncPoster(d.posterPath, d.posterVersion, posterRect.width(),
				                   m_view->viewport());
		}
		if (!pm.isNull()) {
			const int px = posterRect.left();
			const int py = posterRect.top();
			// Clip to card bounds so tall posters (natural height > card height)
			// don't bleed into the adjacent card above/below.
			painter->save();
			painter->setClipRect(posterRect);
			painter->drawPixmap(px, py, pm);
			painter->restore();
		}
	} else if (m_tmdbConfigured) {
		// TMDB is configured but this file has no poster yet (still fetching, or no
		// match) — draw a subtle placeholder so the card stays aligned with the rest
		// of the list instead of leaving a poster-shaped blank.
		painter->save();
		painter->setPen(Qt::NoPen);
		QColor ph = pal.color(QPalette::Mid);
		ph.setAlpha(60);
		painter->fillRect(posterRect, ph);
		painter->restore();
	}


	// ── Content area ─────────────────────────────────────────────────────────
	const QRect content = option.rect.adjusted(leftContentInset(), topPad(index), -kPadH, -bottomPad(index));
	const QColor textColor = sel ? pal.color(QPalette::HighlightedText) : pal.color(QPalette::Text);
	const QColor dimColor  = sel ? textColor.darker(140) : pal.color(QPalette::PlaceholderText);

	{
		const int posterColW = posterColumnWidth();
		painter->setClipRect(QRect(option.rect.left() + posterColW, option.rect.top(),
		                           option.rect.width() - posterColW, option.rect.height()));
	}

	// ── Collection banner + member stripe (Group by Collection) ──────────────
	if (d.collectionMember) {
		painter->save();
		painter->setClipRect(option.rect);
		if (bannerH > 0)
			paintCollectionBanner(painter, QRect(option.rect.left(), option.rect.top(), option.rect.width(), bannerH),
			                      d, option);
		if (footerH > 0)
			paintCollectionFooter(painter, QRect(option.rect.left(), option.rect.bottom() + 1 - footerH,
			                                     option.rect.width(), footerH), d, option);
		painter->restore();
	}

	// ── Folder / title row: smart title (left) | media chip | IMDb/TMDB | rating ─
	{
		const QRect folderRect(content.left(), content.top() - titleShift(index), content.width(), kFolderH);

		// Smart title priority: displayTitle > containerTitle (if not filename-like) > folder name
		const QString stemmed    = QFileInfo(d.filePath).completeBaseName();
		const QString folderName = QFileInfo(d.filePath).dir().dirName();
		QString smartTitle;
		if (!d.displayTitle.isEmpty()) {
			smartTitle = (d.displayYear > 0)
			    ? d.displayTitle + QStringLiteral(" (") + QString::number(d.displayYear) + QStringLiteral(")")
			    : d.displayTitle;
		} else if (!d.containerTitle.isEmpty()
		           && d.containerTitle.compare(stemmed, Qt::CaseInsensitive) != 0) {
			smartTitle = d.containerTitle;
		} else {
			smartTitle = folderName;
		}

		QFont starFont = option.font;
		QFont numFont  = option.font;
		numFont.setBold(true);
		numFont.setPointSizeF(option.font.pointSizeF() * 0.80);
		QFont tenFont = option.font;
		tenFont.setPointSizeF(option.font.pointSizeF() * 0.70);
		QFont metaFont = option.font;
		metaFont.setPointSizeF(option.font.pointSizeF() * 0.80);

		const bool hasRating = (d.rating > 0.0);

		// Draw right-side elements from right → left, tracking the right edge
		int rightEdge = folderRect.right();
		const int midY = folderRect.top() + folderRect.height() / 2;

		// Rating: ★ X.X/10
		if (hasRating) {
			const QString starText  = QStringLiteral("\xe2\x98\x85");
			const QString scoreText = QStringLiteral("%1").arg(d.rating, 0, 'f', 1);
			const QString tenText   = QStringLiteral("/10");
			const QFontMetrics tenFm(tenFont), numFm(numFont), starFm(starFont);
			const int tenW     = tenFm.horizontalAdvance(tenText);
			const int scoreW   = numFm.horizontalAdvance(scoreText);
			const int starW    = starFm.horizontalAdvance(starText);
			const int numBase  = midY + numFm.ascent()  / 2;
			const int starBase = midY + starFm.ascent() / 2;

			int x = rightEdge - tenW;
			painter->save();
			painter->setFont(tenFont);
			painter->setPen(sel ? dimColor : pal.color(QPalette::PlaceholderText));
			painter->drawText(x, numBase, tenText);
			x -= scoreW;
			painter->setFont(numFont);
			painter->setPen(sel ? textColor : pal.color(QPalette::Text));
			painter->drawText(x, numBase, scoreText);
			x -= starW + 3;
			painter->setFont(starFont);
			painter->setPen(sel ? QColor(0xF5, 0xC5, 0x18).darker(110) : QColor(0xF5, 0xC5, 0x18));
			painter->drawText(x, starBase, starText);
			painter->restore();

			rightEdge = x - 8;  // gap between rating and meta text
		}

		// Shared text baseline for the media chip (rating uses the same
		// midY + ascent/2 convention above).
		const QFontMetrics metaFm(metaFont);
		const int metaBase = midY + metaFm.ascent() / 2;

		// IMDb/TMDB buttons — sit in the title row now (duration/size moved to the
		// filename/play row below; see there). imdbButtonRect()/tmdbButtonRect()
		// anchor from contentRect alone (needed for hit-testing), so rightEdge is
		// pulled in to whichever of them is leftmost rather than recomputed here.
		if (hasImdb || hasTmdb) {
			drawImdbTmdbButtons(painter, titleRow(content, index), hasImdb, hasTmdb);
			int buttonsLeft = content.right();
			if (hasImdb) buttonsLeft = qMin(buttonsLeft, imdbButtonRect(titleRow(content, index)).left());
			if (hasTmdb) buttonsLeft = qMin(buttonsLeft, tmdbButtonRect(titleRow(content, index), hasImdb).left());
			rightEdge = qMin(rightEdge, buttonsLeft - 8);
		}
		if (d.hasSceneNfo) {
			drawNfoButton(painter, titleRow(content, index), hasImdb, hasTmdb, option.font);
			rightEdge = qMin(rightEdge, nfoButtonRect(titleRow(content, index), hasImdb, hasTmdb).left() - 8);
		}

		// Media category chip (Movie / TV / Doc / Misc) — skip for unknown.
		// Colours match the filter-bar pills (MediaTypes::badgeColor).
		const QString mt = MediaTypes::normalize(d.mediaType);
		QString typeLabel;
		if (mt == QLatin1String(MediaTypes::Movie))
			typeLabel = QStringLiteral("Movie");
		else if (mt == QLatin1String(MediaTypes::Tv))
			typeLabel = QStringLiteral("TV");
		else if (mt == QLatin1String(MediaTypes::Documentary))
			typeLabel = QStringLiteral("Doc");
		else if (mt == QLatin1String(MediaTypes::Misc))
			typeLabel = QStringLiteral("Misc");
		const QColor typeColor = MediaTypes::badgeColor(mt);
		if (!typeLabel.isEmpty() && typeColor.isValid()) {
			QFont chipFont = option.font;
			// Match metaFont size so glyph metrics line up with duration/size.
			chipFont.setPointSizeF(option.font.pointSizeF() * 0.80);
			chipFont.setBold(true);
			const QFontMetrics cfm(chipFont);
			const int chipPadX = 5;
			const int chipPadY = 1;
			const int chipW    = cfm.horizontalAdvance(typeLabel) + chipPadX * 2;
			// Pin the label to the same baseline as duration/size, then grow the
			// pill around it — AlignCenter in a geometrically-centered rect was
			// sitting a pixel or two high next to baseline-drawn meta text.
			const int chipTop = metaBase - cfm.ascent() - chipPadY;
			const int chipH   = cfm.height() + 2 * chipPadY;
			const QRect chipRect(rightEdge - chipW, chipTop, chipW, chipH);
			painter->save();
			painter->setRenderHint(QPainter::Antialiasing, true);
			painter->setPen(Qt::NoPen);
			painter->setBrush(typeColor);
			painter->drawRoundedRect(chipRect, 3, 3);
			painter->setPen(Qt::white);
			painter->setFont(chipFont);
			painter->drawText(chipRect.left() + chipPadX, metaBase, typeLabel);
			painter->restore();
			rightEdge = chipRect.left() - 6;
		}

		// TMDB collection chip (short name, owned collections only) — same filled
		// style as the media-type chip; hidden in Group by Collection, where the
		// banner + stripe already say it. Elided so a long name can't crowd the title.
		const qint64 chipKey = m_mode == Mode::Library ? itemIdFor(index) : -1;
		if (chipKey >= 0) m_chipRects[chipKey].collection = QRect();
		if (!d.collectionName.isEmpty() && !d.collectionMember) {
			QFont chipFont = option.font;
			chipFont.setPointSizeF(option.font.pointSizeF() * 0.80);
			chipFont.setBold(true);
			const QFontMetrics cfm(chipFont);
			const int chipPadX = 5;
			const int chipPadY = 1;
			const int maxTextW = qMin(220, (rightEdge - folderRect.left()) / 3);
			const QString label = cfm.elidedText(d.collectionName, Qt::ElideRight, maxTextW);
			const int chipW   = cfm.horizontalAdvance(label) + chipPadX * 2;
			const int chipTop = metaBase - cfm.ascent() - chipPadY;
			const int chipH   = cfm.height() + 2 * chipPadY;
			if (maxTextW > 40) {
				const QRect chipRect(rightEdge - chipW, chipTop, chipW, chipH);
				painter->save();
				painter->setRenderHint(QPainter::Antialiasing, true);
				painter->setPen(Qt::NoPen);
				painter->setBrush(kCollectionAccent);
				painter->drawRoundedRect(chipRect, 3, 3);
				painter->setPen(Qt::white);
				painter->setFont(chipFont);
				painter->drawText(chipRect.left() + chipPadX, metaBase, label);
				painter->restore();
				rightEdge = chipRect.left() - 6;
				if (chipKey >= 0) m_chipRects[chipKey].collection = chipRect.translated(-option.rect.topLeft());
			}
		}

		// Smart title — fills remaining left portion
		QFont titleFont = option.font;
		titleFont.setBold(true);
		const int titleW = rightEdge - folderRect.left() - 4;
		const QPixmap logo = (logoBandActive() && !d.logoPath.isEmpty() && titleW > 20) ? [&] {
			// Logo band: the card's spare top padding (logoExtra) plus the title
			// row, minus the gap kept above the filename row; the title row
			// (rating/chips/buttons) is centred in it, and so is the logo.
			const int extra = logoExtra(index);
			const int bandH = kFolderH + extra - logoGap(extra);
			return clearLogoPixmap(d.logoPath, QSize(qMin(titleW, qMax(160, content.width() * 2 / 5)), bandH - 2),
			                       pal.color(QPalette::Base), painter->device()->devicePixelRatioF());
		}() : QPixmap();
		ChipRects& logoHit = m_chipRects[itemIdFor(index)];
		logoHit.logo = QRect();
		if (!logo.isNull()) {
			const QSizeF logical = logo.deviceIndependentSize();
			const int ly = folderRect.top() + (folderRect.height() - qRound(logical.height())) / 2;
			painter->drawPixmap(QPoint(folderRect.left(), ly), logo);
			logoHit.logo = QRect(QPoint(folderRect.left(), ly), logical.toSize()).translated(-option.rect.topLeft());
			logoHit.logoTitle = smartTitle;
		} else if (titleW > 20) {
			const QRect titleRect(folderRect.left(), folderRect.top(), titleW, folderRect.height());
			painter->setFont(titleFont);
			painter->setPen(textColor);
			painter->drawText(titleRect, Qt::AlignLeft | Qt::AlignVCenter | Qt::TextSingleLine, smartTitle);
		}

		// Release date — only while actively sorted by that specific TMDB date
		// (premiere/digital/physical); which one is already conveyed by the sort
		// dropdown, so just the date is shown, no repeated label. Drawn last, at a
		// fixed position (the row's horizontal midpoint) so it never shifts with
		// title length like the rest of the row does.
		QString activeDateIso;
		switch (m_activeDateSortOrder) {
		case McFileListModel::SortByPremiereNewest: activeDateIso = d.premiereDate; break;
		case McFileListModel::SortByDigitalNewest:  activeDateIso = d.digitalDate;  break;
		case McFileListModel::SortByPhysicalNewest: activeDateIso = d.physicalDate; break;
		default: break;
		}
		if (!activeDateIso.isEmpty()) {
			const QDate date = QDate::fromString(activeDateIso, Qt::ISODate);
			const QString shown = date.isValid()
			    ? QLocale::system().toString(date, QStringLiteral("MMM d, yyyy")) : activeDateIso;
			static constexpr int kDateLabelW = 110;
			const int midX = folderRect.left() + folderRect.width() / 2;
			const QRect dateRect(midX - kDateLabelW / 2, folderRect.top(), kDateLabelW, folderRect.height());
			painter->save();
			painter->setFont(metaFont);
			painter->setPen(dimColor);
			painter->drawText(dateRect, Qt::AlignCenter | Qt::TextSingleLine, shown);
			painter->restore();
		}
	}

	// ── Mega card: per-member header (edition badge + filename + status badge +
	// duration/size + play icon) then that member's own real track-badge rows.
	// IMDb/TMDB buttons are drawn in the shared title row above (see there),
	// same spot a normal card now uses. See layoutGroupCard() for the height
	// math shared with sizeHint(), and handlePress()/hitTestGroupMember() for
	// click routing.
	if (d.isGroupCard) {
		QFont fnFont = option.font;
		fnFont.setPointSizeF(option.font.pointSizeF() * 0.85);
		QFont memberBadgeFont = option.font;
		memberBadgeFont.setPointSizeF(option.font.pointSizeF() * 0.82);
		const QFontMetrics memberFm(memberBadgeFont);
		QFont memberMetaFont = option.font;
		memberMetaFont.setPointSizeF(option.font.pointSizeF() * 0.80);
		const QFontMetrics memberMetaFm(memberMetaFont);

		const auto layout = layoutGroupCard(content, d.groupMembers, memberFm);
		static const QSet<int> noRemovals;
		const auto* checkModel = qobject_cast<const McFileListModel*>(index.model());
		// One trailer per movie, shared by every edition row — see CardData::trailerKey.
		const bool hasTrailer = !d.trailerKey.isEmpty();

		for (int i = 0; i < d.groupMembers.size(); ++i) {
			const GroupMember& gm  = d.groupMembers.at(i);
			const QRect row     = layout.members.at(i).headerRect;
			const QRect playBtn = groupMemberPlayButtonRect(row, hasTrailer);
			const bool  hovered = playBtn.contains(m_lastMousePos);

			QPixmap playIcon;
			const QString cacheKey = QStringLiteral("play_icon_%1").arg(playBtn.height());
			if (!QPixmapCache::find(cacheKey, &playIcon)) {
				playIcon = QPixmap(":/icons/vlc.svg").scaled(
				    playBtn.height(), playBtn.height(),
				    Qt::KeepAspectRatio, Qt::SmoothTransformation);
				QPixmapCache::insert(cacheKey, playIcon);
			}
			painter->save();
			painter->setOpacity(hovered ? 1.0 : 0.80);
			painter->drawPixmap(playBtn.left() + (playBtn.width()  - playIcon.width())  / 2,
			                    playBtn.top()  + (playBtn.height() - playIcon.height()) / 2, playIcon);
			painter->restore();

			if (hasTrailer) {
				const QRect trailerBtn = groupMemberTrailerButtonRect(row);
				const bool  trailerHovered = trailerBtn.contains(m_lastMousePos);
				QPixmap trailerIcon;
				const QString trailerCacheKey = QStringLiteral("trailer_icon_%1").arg(trailerBtn.height());
				if (!QPixmapCache::find(trailerCacheKey, &trailerIcon)) {
					trailerIcon = QPixmap(":/icons/youtube.svg").scaled(
					    trailerBtn.height(), trailerBtn.height(),
					    Qt::KeepAspectRatio, Qt::SmoothTransformation);
					QPixmapCache::insert(trailerCacheKey, trailerIcon);
				}
				painter->save();
				painter->setOpacity(trailerHovered ? 1.0 : 0.80);
				painter->drawPixmap(trailerBtn.left() + (trailerBtn.width()  - trailerIcon.width())  / 2,
				                    trailerBtn.top()  + (trailerBtn.height() - trailerIcon.height()) / 2, trailerIcon);
				painter->restore();
			}

			int leftX = row.left();
			if (m_mode == Mode::Library) {
				const QRect cb = checkboxRect(row);
				drawCheckbox(painter, cb, checkModel && checkModel->isChecked(gm.fileId),
				             cb.contains(m_lastMousePos), option.palette);
				leftX = cb.right() + kCheckGap;
			}
			// 4K badge first — it's the most common badge, so rarer ones like the
			// edition badge come after it rather than pushing it further right.
			if (hasVideo4K(gm.videoStreams)) {
				const int badgeY = row.top() + (row.height() - kBadgeH) / 2;
				leftX += drawBadge(painter, leftX, badgeY, kBadgeH, QStringLiteral("4K"),
				                   badgeColor(QStringLiteral("video")), memberBadgeFont) + kBadgeGap;
			}
			if (!gm.edition.isEmpty()) {
				const int badgeY = row.top() + (row.height() - kBadgeH) / 2;
				leftX += drawEditionBadges(painter, leftX, badgeY, kBadgeH, gm.edition, memberBadgeFont);
			}

			int rightEdge = playBtn.left() - kBadgeGap;

			// Duration · size — same formatting the normal single-file card's title
			// row uses, right-aligned immediately before the play button so every
			// edition row shows its own runtime/size instead of only the card's
			// shared title row showing the representative file's numbers.
			QString metaText;
			if (gm.durationSec > 0) metaText = formatDuration(gm.durationSec);
			if (gm.sizeBytes    > 0) metaText += (metaText.isEmpty() ? QString() : QStringLiteral("  ")) + formatSize(gm.sizeBytes);
			if (!metaText.isEmpty()) {
				const int metaW = memberMetaFm.horizontalAdvance(metaText);
				painter->save();
				painter->setFont(memberMetaFont);
				painter->setPen(dimColor);
				painter->drawText(QRect(rightEdge - metaW, row.top(), metaW, row.height()),
				                  Qt::AlignRight | Qt::AlignVCenter | Qt::TextSingleLine, metaText);
				painter->restore();
				rightEdge -= metaW + 16;
			}

			// Job status badge — same visual as the Job Queue's own status pill
			// (drawBadge + statusColor/statusLabel), shown only when this specific
			// file has an active (non-terminal) job. Sits before (left of) the
			// duration/size, same relative order the Job Queue's own header row
			// uses (status, then the rest, then play button).
			if (!gm.jobStatus.isEmpty()) {
				QFont pillFont = option.font;
				pillFont.setPointSizeF(option.font.pointSizeF() * 0.80);
				const QString pillText = statusLabel(gm.jobStatus);
				const int pillW = QFontMetrics(pillFont).horizontalAdvance(pillText) + 2 * kBadgePad;
				const int pillX = rightEdge - pillW;
				const int pillY = row.top() + (row.height() - kBadgeH) / 2;
				drawBadge(painter, pillX, pillY, kBadgeH, pillText, statusColor(gm.jobStatus), pillFont);
				rightEdge = pillX - kBadgeGap;
			}

			painter->save();
			painter->setFont(fnFont);
			painter->setPen(dimColor);
			painter->drawText(QRect(leftX, row.top(), rightEdge - leftX - 4, row.height()),
			                  Qt::AlignLeft | Qt::AlignVCenter | Qt::TextSingleLine, gm.filename);
			painter->restore();

			// This member's own real track badges — same drawBadgeRow() the normal
			// single-file card uses, just anchored right below its header row. Every
			// row gets the full width now — IMDb/TMDB moved to the shared title row.
			int by = row.bottom() + kSepGap;
			for (const auto* groupPtr : { &gm.videoStreams, &gm.audioStreams, &gm.subtitleStreams }) {
				if (groupPtr->isEmpty()) continue;
				const int rows = drawBadgeRow(painter, QRect(row.left(), by, row.width(), kBadgeH),
				                              *groupPtr, noRemovals, memberBadgeFont, bg);
				by += rows * (kBadgeH + kRowGap);
			}
		}

		painter->restore();
		return;
	}

	// ── Header: play button (right) | right-side meta | filename (left) ──────
	{
		QFont fnFont = option.font;
		fnFont.setPointSizeF(option.font.pointSizeF() * 0.85);

		const QRect hdr(content.left(), content.top() + kFolderH + kFolderGap,
		                content.width(), kHeaderH);

		// Trailer icon — outer (rightmost) slot, only when TMDB resolved a
		// YouTube trailer for this movie/show (see CardData::trailerKey).
		// youtube.svg carries its own brand colors (red rounded rect + white
		// triangle), same convention as vlc.svg's play icon — no recolor tint.
		const bool hasTrailer = !d.trailerKey.isEmpty();
		if (hasTrailer) {
			const QRect trailerBtn = trailerButtonRect(content);
			const bool  trailerHovered = trailerBtn.contains(m_lastMousePos);
			QPixmap trailerIcon;
			const QString cacheKey = QStringLiteral("trailer_icon_%1").arg(trailerBtn.height());
			if (!QPixmapCache::find(cacheKey, &trailerIcon)) {
				trailerIcon = QPixmap(":/icons/youtube.svg").scaled(
				    trailerBtn.height(), trailerBtn.height(),
				    Qt::KeepAspectRatio, Qt::SmoothTransformation);
				QPixmapCache::insert(cacheKey, trailerIcon);
			}
			painter->save();
			painter->setOpacity(trailerHovered ? 1.0 : 0.80);
			const int ox = trailerBtn.left() + (trailerBtn.width()  - trailerIcon.width())  / 2;
			const int oy = trailerBtn.top()  + (trailerBtn.height() - trailerIcon.height()) / 2;
			painter->drawPixmap(ox, oy, trailerIcon);
			painter->restore();
		}

		// Play icon — inner slot, shifted left of the trailer icon when present.
		const QRect playBtn = playButtonRect(content, hasTrailer);
		const bool  hovered = playBtn.contains(m_lastMousePos);
		{
			QPixmap playIcon;
			const QString cacheKey = QStringLiteral("play_icon_%1").arg(playBtn.height());
			if (!QPixmapCache::find(cacheKey, &playIcon)) {
				playIcon = QPixmap(":/icons/vlc.svg").scaled(
				    playBtn.height(), playBtn.height(),
				    Qt::KeepAspectRatio, Qt::SmoothTransformation);
				QPixmapCache::insert(cacheKey, playIcon);
			}
			painter->save();
			painter->setOpacity(hovered ? 1.0 : 0.80);
			const int ox = playBtn.left() + (playBtn.width()  - playIcon.width())  / 2;
			const int oy = playBtn.top()  + (playBtn.height() - playIcon.height()) / 2;
			painter->drawPixmap(ox, oy, playIcon);
			painter->restore();
		}

		// Right-side meta: library → play only / job → status pill
		int rightEdgeForFilename = playBtn.left() - kBadgeGap;

		// Storage-group chip — colored disk icon + group number, drawn only when
		// the user actually has files spread across >1 group (see
		// setMultiGroupBadgeEnabled). Sits immediately left of the play button,
		// before the status pill (job mode) or filename (library mode) claim the
		// remaining width. The number backs up the color (4 fixed hues alone can
		// be hard to tell apart at a glance, especially for colorblind users).
		// Shared with McManageFoldersDialog's group picker (see drawGroupChip)
		// so the badge and the picker render identically.
		if (m_showGroupBadge) {
			const qreal dpr    = painter->device()->devicePixelRatioF();
			const int   chipW  = groupChipWidth(d.storageGroup, option.font);
			const int   chipX  = rightEdgeForFilename - chipW;
			const int   chipY  = hdr.top() + (hdr.height() - kBadgeH) / 2;
			drawGroupChip(painter, chipX, chipY, kBadgeH, d.storageGroup, option.font, dpr);
			rightEdgeForFilename = chipX - kBadgeGap;
		}

		// Duration · size — moved here from the title row above, so it sits on the
		// same line as the filename and play button (title row now only carries
		// title/media-chip/IMDb-TMDB/rating). Sits before the status pill (job
		// mode) claims further width, so status reads to its left, closer to the
		// filename, matching how mega-card rows order the same two pieces.
		{
			QString metaText;
			if (d.durationSec > 0) metaText = formatDuration(d.durationSec);
			if (d.sizeBytes    > 0) metaText += (metaText.isEmpty() ? QString() : QStringLiteral("  ")) + formatSize(d.sizeBytes);
			if (!metaText.isEmpty()) {
				QFont metaFont = option.font;
				metaFont.setPointSizeF(option.font.pointSizeF() * 0.80);
				const int metaW = QFontMetrics(metaFont).horizontalAdvance(metaText);
				const int metaX = rightEdgeForFilename - metaW;
				painter->save();
				painter->setFont(metaFont);
				painter->setPen(dimColor);
				painter->drawText(QRect(metaX, hdr.top(), metaW, hdr.height()),
				                  Qt::AlignRight | Qt::AlignVCenter | Qt::TextSingleLine, metaText);
				painter->restore();
				rightEdgeForFilename = metaX - 8;
			}
		}

		// Library mode only ever has a non-empty d.status when the file has an
		// active (proposed/queued/running) job — see JobStatusRole above — so a
		// plain non-empty check is enough to gate the Library card's own pill.
		const qint64 pillKey = m_mode == Mode::Library ? itemIdFor(index) : -1;
		if (pillKey >= 0) m_chipRects[pillKey].status = QRect();
		if (m_mode == Mode::JobQueue || !d.status.isEmpty()) {
			QFont pillFont = option.font;
			pillFont.setPointSizeF(option.font.pointSizeF() * 0.80);

			// Status pill (with progress/saved annotation if relevant)
			QString pillText = statusLabel(d.status);
			if (d.status == QLatin1String("running") && d.progress > 0) {
				const QString phase = d.phaseLabel.isEmpty() ? tr("Running") : d.phaseLabel;
				pillText = QStringLiteral("%1 %2%\xE2\x80\xA6").arg(phase).arg(d.progress);
			}

			const bool isPending = (d.status == QLatin1String("proposed")
			                     || d.status == QLatin1String("queued")
			                     || d.status == QLatin1String("source")
			                     || d.status == QLatin1String("running"));
			// Only show an estimate for pending jobs or the actual bytes for done.
			// Failed / cancelled jobs carry stale estimate data in savedBytes — show nothing.
			qint64 displaySavedBytes = isPending && d.sizeBytes > 0
				? estimateSavingBytes(d.allStreams, d.removedIndices, d.sizeBytes, d.durationSec)
				: d.status == QLatin1String("done") ? d.savedBytes : 0;
			const bool isEstimate = isPending && (displaySavedBytes > 0);
			if (displaySavedBytes > 0) {
				const QString prefix = isEstimate ? QStringLiteral("~-") : QStringLiteral("-");
				const double  gb     = displaySavedBytes / 1073741824.0;
				const QString saved  = gb >= 1.0
					? QStringLiteral("%1%2 GB").arg(prefix).arg(gb, 0, 'f', 2)
					: QStringLiteral("%1%2 MB").arg(prefix).arg(displaySavedBytes / 1048576.0, 0, 'f', 1);
				pillText += QStringLiteral("  %1").arg(saved);
			}
			const int pillW = QFontMetrics(pillFont).horizontalAdvance(pillText) + 2 * kBadgePad;
			const int pillX = rightEdgeForFilename - pillW;
			const int pillY = hdr.top() + (hdr.height() - kBadgeH) / 2;
			drawBadge(painter, pillX, pillY, kBadgeH,
			          pillText, statusColor(d.status), pillFont);
			if (pillKey >= 0)
				m_chipRects[pillKey].status = QRect(pillX, pillY, pillW, kBadgeH).translated(-option.rect.topLeft());

			rightEdgeForFilename = pillX;
		}

		// 4K badge first — it's the most common badge, so rarer ones like the
		// edition badge (Theatrical/Director's Cut/3D/...) come after it.
		int filenameLeft = hdr.left();
		if (m_mode == Mode::Library) {
			const QRect cb = checkboxRect(hdr);
			drawCheckbox(painter, cb, d.checked, cb.contains(m_lastMousePos), option.palette);
			filenameLeft = cb.right() + kCheckGap;
		}
		if (hasVideo4K(d.videoStreams)) {
			QFont resBadgeFont = option.font;
			resBadgeFont.setPointSizeF(option.font.pointSizeF() * 0.82);
			const int badgeY = hdr.top() + (hdr.height() - kBadgeH) / 2;
			filenameLeft += drawBadge(painter, filenameLeft, badgeY, kBadgeH, QStringLiteral("4K"),
			                          badgeColor(QStringLiteral("video")), resBadgeFont) + kBadgeGap;
		}

		// Edition badge(s) — blank when undetected, so most single-edition
		// files show nothing here. One badge per token (see drawEditionBadges).
		if (!d.edition.isEmpty()) {
			QFont editionBadgeFont = option.font;
			editionBadgeFont.setPointSizeF(option.font.pointSizeF() * 0.82);
			const int badgeY = hdr.top() + (hdr.height() - kBadgeH) / 2;
			filenameLeft += drawEditionBadges(painter, filenameLeft, badgeY, kBadgeH, d.edition, editionBadgeFont);
		}

		// Filename — fills remaining left space
		painter->setFont(fnFont);
		painter->setPen(dimColor);
		painter->drawText(QRect(filenameLeft, hdr.top(), rightEdgeForFilename - filenameLeft - 4, hdr.height()),
		                  Qt::AlignLeft | Qt::AlignVCenter | Qt::TextSingleLine, d.filename);
	}

	// ── Badge area: track rows, full width now that IMDb/TMDB live in the title row ──
	const int badgeAreaW = content.width();

	// Hover-highlight the badge under the mouse for toggleable job cards
	const int hoveredStreamIdx = (m_mode == Mode::JobQueue && d.toggleable && m_lastMousePos.x() >= 0)
		? hitTestBadgeStream(m_lastMousePos, option.rect, d.allStreams, option.font, hasImdb, hasTmdb, index)
		: -1;

	QFont badgeFont = option.font;
	badgeFont.setPointSizeF(option.font.pointSizeF() * 0.82);
	int y = content.top() + kFolderH + kFolderGap + kHeaderH + kSepGap;

	const auto drawGroup = [&](const QString& type, const QList<StreamRecord>& preGroup) {
		const auto& group = preGroup.isEmpty() ? [&]() -> const QList<StreamRecord>& {
			static QList<StreamRecord> empty;
			// fallback build if pre-group not populated (e.g. job queue)
			if (d.allStreams.isEmpty()) return empty;
			// simple fallback (rare)
			static thread_local QList<StreamRecord> fb;
			fb.clear();
			for (const auto& s : d.allStreams) if (s.codecType == type) fb << s;
			return fb;
		}() : preGroup;
		if (group.isEmpty()) return;
		const int rows = drawBadgeRow(painter,
		                              QRect(content.left(), y, badgeAreaW, kBadgeH),
		                              group, d.removedIndices, badgeFont, bg,
		                              hoveredStreamIdx, d.flagChangesJson);
		y += rows * (kBadgeH + kRowGap);
	};

	drawGroup("video", d.videoStreams);
	drawGroup("audio", d.audioStreams);
	drawGroup("subtitle", d.subtitleStreams);

	// Job queue: live size bar at the bottom of the card (painted last, no clip).
	// Two independent bars, both measured against the same full width (the original
	// file size): red is mkvmerge's own progress %, blue is output-bytes-written /
	// original-size. Blue is drawn on top and is naturally <= red's extent whenever
	// tracks are being removed, so it reads as "blue within red" without either being
	// computed relative to the other.
	if (m_mode == Mode::JobQueue && d.status == QLatin1String("running") && d.progress > 0 && d.sizeBytes > 0) {
		painter->setClipping(false);
		const QRect barRect(option.rect.left(), option.rect.bottom() - 2,
		                    option.rect.width(), 3);
		painter->fillRect(barRect, QColor(0x30, 0x30, 0x40));

		const double redTarget  = qBound(0.0, d.progress / 100.0, 1.0);
		const double blueTarget = qBound(0.0, double(d.outputSizeBytes) / double(d.sizeBytes), 1.0);

		// Tween each from a fixed start time/value toward its latest sample, rather than
		// stepping it a little closer on every repaint — a per-frame step only looks
		// smooth if repaints land at a steady cadence, which they don't reliably do
		// inside a busy item view. Interpolating from an absolute timestamp means the
		// displayed value is correct for *this* instant no matter how evenly (or not)
		// paint() actually gets called.
		constexpr qint64 kAnimMs = 600;
		const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
		SizeBarAnim& anim  = m_sizeBarAnim[d.jobId];
		const auto   easeOutCubic = [](double t) { return 1.0 - qPow(1.0 - t, 3.0); };
		const auto   tween = [&](TweenState& s, double target) {
			if (s.segmentStartMs == 0) {
				s.startVal = s.endVal = target;
				s.segmentStartMs = nowMs;
			} else if (target != s.endVal) {
				// A fresh sample arrived — retarget from wherever the tween currently is
				// (not from its old end value) so the motion doesn't jump backward.
				const double t = qBound(0.0, double(nowMs - s.segmentStartMs) / kAnimMs, 1.0);
				s.startVal = s.startVal + (s.endVal - s.startVal) * easeOutCubic(t);
				s.endVal   = target;
				s.segmentStartMs = nowMs;
			}
			const double t = qBound(0.0, double(nowMs - s.segmentStartMs) / kAnimMs, 1.0);
			return s.startVal + (s.endVal - s.startVal) * easeOutCubic(t);
		};

		const double displayedRed  = tween(anim.red,  redTarget);
		const double displayedBlue = tween(anim.blue, blueTarget);

		const int redW = static_cast<int>(barRect.width() * displayedRed);
		if (redW > 0)
			painter->fillRect(QRect(barRect.left(), barRect.top(), redW, barRect.height()), pulseRed(nowMs));

		const int blueW = static_cast<int>(barRect.width() * displayedBlue);
		if (blueW > 0)
			painter->fillRect(QRect(barRect.left(), barRect.top(), blueW, barRect.height()), pulseBlue(nowMs));
	}

	painter->restore();
}

} // namespace Mc
