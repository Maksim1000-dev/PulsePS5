#ifndef GAME_VIEWS_H
#define GAME_VIEWS_H

#include "gameContent.h"

#include <QBrush>
#include <QGuiApplication>
#include <QIcon>
#include <QLinearGradient>
#include <QListView>
#include <QPaintEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPixmap>
#include <QResizeEvent>
#include <QStackedWidget>
#include <QString>
#include <QStyledItemDelegate>
#include <QTreeWidget>

#include <algorithm>

inline constexpr int GAME_NAME_COLUMN             = 0;
inline constexpr int GAME_SERIAL_COLUMN           = 1;
inline constexpr int GAME_VERSION_COLUMN          = 2;
inline constexpr int GAME_FIRMWARE_VERSION_COLUMN = 3;
inline constexpr int GAME_SIZE_COLUMN             = 4;
inline constexpr int GAME_PATH_COLUMN             = 5;
inline constexpr int GAME_STATUS_COLUMN           = 6;
inline constexpr int GAME_COMMENT_COLUMN          = 7;

// Holds the transparent list and grid views and paints the selected game's pic0 behind both.
class GameViews: public QStackedWidget {
public:
	using QStackedWidget::QStackedWidget;

	void SetBackgroundImage(const QString& key) {
		if (m_path == key) {
			return;
		}
		m_path   = key;
		m_source = QPixmap();
		if (!key.isEmpty()) {
			m_source.loadFromData(GameContent::ReadFile(key, QStringLiteral("sce_sys/pic0.png"),
			                                            GameContent::MaxImageSize));
		}
		UpdateScaledBackground();
		update();
	}

protected:
	void resizeEvent(QResizeEvent* event) override {
		QStackedWidget::resizeEvent(event);
		UpdateScaledBackground();
	}

	void paintEvent(QPaintEvent* event) override {
		QPainter painter(this);
		painter.setRenderHint(QPainter::SmoothPixmapTransform);
		if (!m_scaled.isNull()) {
			painter.drawPixmap((width() - m_scaled.width()) / 2, (height() - m_scaled.height()) / 2,
			                   m_scaled);
		}
		// A soft vertical scrim keeps the top toolbar and bottom cards readable without
		// hiding the selected game's artwork. The alpha stays modest so the art still reads.
		const auto           base  = palette().color(QPalette::Base);
		const bool           dark  = base.lightness() < 128;
		QLinearGradient      shade(0, 0, 0, std::max(1, height()));
		QColor               top    = base;
		QColor               bottom = base;
		QColor               middle = base;
		top.setAlpha(dark ? 128 : 108);
		middle.setAlpha(dark ? 165 : 134);
		bottom.setAlpha(dark ? 196 : 160);
		shade.setColorAt(0.0, top);
		shade.setColorAt(0.55, middle);
		shade.setColorAt(1.0, bottom);
		painter.fillRect(event->rect(), QBrush(shade));
	}

private:
	void UpdateScaledBackground() {
		m_scaled = m_source.isNull() ? QPixmap()
		                             : m_source.scaled(size(), Qt::KeepAspectRatioByExpanding,
		                                               Qt::FastTransformation);
	}

	QString m_path;
	QPixmap m_source;
	QPixmap m_scaled;
};

// Marks a title that supports PS5 Pro mode with a pill in the top-right corner of its cover.
inline void PaintProBadge(QPainter* painter, const QRect& cover, QFont font, const QString& text) {
	font.setBold(true);
	const QFontMetrics metrics(font);
	const int          inset = metrics.height() / 3;
	QRect              badge(0, 0, metrics.horizontalAdvance(text) + 2 * inset, metrics.height());
	badge.moveTopRight(cover.topRight() + QPoint(-inset, inset));
	painter->save();
	painter->setRenderHint(QPainter::Antialiasing);
	painter->setPen(Qt::NoPen);
	painter->setBrush(QColor(0x534ab7));
	painter->drawRoundedRect(badge, 4, 4);
	painter->setFont(font);
	painter->setPen(QColor(0xeeedfe));
	painter->drawText(badge, Qt::AlignCenter, text);
	painter->restore();
}

// Draws a compact rounded badge and returns its width.
inline int PaintPill(QPainter* painter, const QPoint& top_left, const QString& text, QFont font,
                     const QColor& text_color, const QColor& fill, const QColor& border,
                     int max_width) {
	const QFontMetrics metrics(font);
	const int        height = metrics.height() + 4;
	const int        width  = std::min(max_width, metrics.horizontalAdvance(text) + 12);
	if (width <= height) {
		return 0;
	}
	const QRect badge(top_left, QSize(width, height));
	painter->save();
	painter->setRenderHint(QPainter::Antialiasing);
	painter->setPen(QPen(border, 1));
	painter->setBrush(fill);
	painter->drawRoundedRect(QRectF(badge).adjusted(0.5, 0.5, -0.5, -0.5),
	                         height / 2.0, height / 2.0);
	painter->setFont(font);
	painter->setPen(text_color);
	painter->drawText(badge.adjusted(6, 0, -6, 0), Qt::AlignLeft | Qt::AlignVCenter,
	                  metrics.elidedText(text, Qt::ElideRight, width - 12));
	painter->restore();
	return width;
}

// A card on a translucent panel, so the text keeps its contrast over the game background.
class GameGridDelegate: public QStyledItemDelegate {
public:
	using QStyledItemDelegate::QStyledItemDelegate;

	QSize sizeHint(const QStyleOptionViewItem& option,
	               const QModelIndex& /*index*/) const override {
		return option.decorationSize +
		       QSize(2 * CARD_PADDING,
		             3 * CARD_PADDING + option.fontMetrics.lineSpacing() +
		                 option.fontMetrics.height() + 6);
	}

	void paint(QPainter* painter, const QStyleOptionViewItem& option,
	           const QModelIndex& index) const override {
		// The stylesheet made the view's own palette transparent, so take the panel from the app's.
		auto panel      = QGuiApplication::palette().color(QPalette::Window);
		auto text_color = option.palette.color(QPalette::Text);
		const bool selected = option.state.testFlag(QStyle::State_Selected);
		const bool hovered  = option.state.testFlag(QStyle::State_MouseOver);
		panel.setAlpha(selected ? 240 : hovered ? 232 : 224);
		const QRectF card = QRectF(option.rect).adjusted(0.5, 0.5, -0.5, -0.5);
		constexpr qreal RADIUS = 8.0;
		painter->save();
		painter->setRenderHint(QPainter::Antialiasing);

		// Soft depth under the glass card.
		painter->setPen(Qt::NoPen);
		painter->setBrush(QColor(0, 0, 0, selected ? 64 : hovered ? 48 : 36));
		painter->drawRoundedRect(card.translated(0.0, 2.0), RADIUS, RADIUS);

		if (selected) {
			// A soft blue halo and a crisp blue outline mark the selected card.
			painter->setBrush(QColor(58, 132, 255, 42));
			painter->drawRoundedRect(card.adjusted(-3, -3, 3, 3), RADIUS + 2, RADIUS + 2);
			painter->setBrush(QColor(58, 132, 255, 78));
			painter->drawRoundedRect(card.adjusted(-1, -1, 1, 1), RADIUS + 1, RADIUS + 1);
		} else if (hovered) {
			painter->setBrush(QColor(58, 132, 255, 28));
			painter->drawRoundedRect(card.adjusted(-2, -2, 2, 2), RADIUS + 1, RADIUS + 1);
		}

		const QColor border =
		    selected ? QColor(92, 164, 255)
		             : hovered
		                 ? QColor(92, 164, 255, 150)
		                 : QColor(text_color.red(), text_color.green(), text_color.blue(), 44);
		painter->setPen(QPen(border, 1.0));
		painter->setBrush(panel);
		painter->drawRoundedRect(card, RADIUS, RADIUS);
		painter->setPen(QPen(QColor(255, 255, 255, selected ? 34 : 22), 1.0));
		painter->drawLine(QPointF(card.left() + RADIUS + 2, card.top() + 1.5),
		                  QPointF(card.right() - RADIUS - 2, card.top() + 1.5));

		const QRect cover(option.rect.topLeft() + QPoint(CARD_PADDING, CARD_PADDING),
		                  option.decorationSize);
		QPainterPath cover_clip;
		cover_clip.addRoundedRect(QRectF(cover).adjusted(0.5, 0.5, -0.5, -0.5), 5.0, 5.0);
		painter->save();
		painter->setClipPath(cover_clip);
		index.data(Qt::DecorationRole).value<QIcon>().paint(painter, cover);
		painter->restore();
		painter->setPen(QPen(QColor(text_color.red(), text_color.green(), text_color.blue(), 48),
		                     1.0));
		painter->setBrush(Qt::NoBrush);
		painter->drawRoundedRect(QRectF(cover).adjusted(0.5, 0.5, -0.5, -0.5), 5.0, 5.0);
		if (index.data(Qt::UserRole).toBool()) {
			PaintProBadge(painter, cover, option.font, QStringLiteral("PS5 PRO"));
		}

		QRect line(cover.left(), cover.bottom() + 1 + CARD_PADDING, cover.width(),
		           option.fontMetrics.lineSpacing());
		auto  title_font = option.font;
		title_font.setBold(true);
		const QFontMetrics title_metrics(title_font);
		const auto         size = index.siblingAtColumn(GAME_SIZE_COLUMN).data().toString();
		const int          size_width =
		    size.isEmpty() ? 0 : option.fontMetrics.horizontalAdvance(size) + CARD_PADDING;
		painter->setFont(title_font);
		painter->setPen(text_color);
		painter->drawText(line.adjusted(0, 0, -size_width, 0), Qt::AlignLeft | Qt::AlignVCenter,
		                  title_metrics.elidedText(index.data().toString(), Qt::ElideRight,
		                                           line.width() - size_width));
		if (!size.isEmpty()) {
			text_color.setAlpha(190);
			painter->setFont(option.font);
			painter->setPen(text_color);
			painter->drawText(line, Qt::AlignRight | Qt::AlignVCenter, size);
		}

		line.translate(0, line.height());
		auto badge_font = option.font;
		if (badge_font.pointSizeF() > 7.0) {
			badge_font.setPointSizeF(badge_font.pointSizeF() - 1.0);
		}
		const auto serial  = index.siblingAtColumn(GAME_SERIAL_COLUMN).data().toString();
		const auto version = index.siblingAtColumn(GAME_VERSION_COLUMN).data().toString();
		int        x         = line.left();
		int        remaining = line.width();
		if (!serial.isEmpty()) {
			const auto used = PaintPill(painter, QPoint(x, line.top()), serial, badge_font,
			                            QColor(0xdbebff), QColor(31, 70, 132, 190),
			                            QColor(76, 145, 255, 170), remaining);
			x += used + (used > 0 ? 6 : 0);
			remaining = line.right() - x + 1;
		}
		if (!version.isEmpty() && remaining > 0) {
			PaintPill(painter, QPoint(x, line.top()), QStringLiteral("v") + version, badge_font,
			          QColor(0xd6deec), QColor(255, 255, 255, 22),
			          QColor(255, 255, 255, 48), remaining);
		}
		painter->restore();
	}

private:
	static constexpr int CARD_PADDING = 8;
};

// The list's name cell, with the PS5 Pro badge over its icon.
class GameListNameDelegate: public QStyledItemDelegate {
public:
	using QStyledItemDelegate::QStyledItemDelegate;

	void paint(QPainter* painter, const QStyleOptionViewItem& option,
	           const QModelIndex& index) const override {
		QStyledItemDelegate::paint(painter, option, index);
		if (!index.data(Qt::UserRole).toBool()) {
			return;
		}
		QStyleOptionViewItem opt(option);
		initStyleOption(&opt, index);
		const auto icon = opt.widget->style()->subElementRect(QStyle::SE_ItemViewItemDecoration,
		                                                      &opt, opt.widget);
		// The list's small icon takes a smaller badge than the grid's covers.
		auto font = opt.font;
		font.setPixelSize(icon.height() / 5);
		PaintProBadge(painter, icon, font, QStringLiteral("PRO"));
	}
};

// Shows the list's games as cards in the grid: both views share the items and the current game.
inline void SetupGameGrid(QTreeWidget* list, QListView* grid) {
	grid->setModel(list->model());
	grid->setSelectionModel(list->selectionModel());
	grid->setViewMode(QListView::IconMode);
	grid->setMovement(QListView::Static);
	grid->setResizeMode(QListView::Adjust);
	grid->setSpacing(12);
	grid->setUniformItemSizes(true);
	grid->setItemDelegate(new GameGridDelegate(grid));
	// A card also shows other columns (the size arrives late), which the grid does not repaint on.
	QObject::connect(list->model(), &QAbstractItemModel::dataChanged, grid->viewport(),
	                 qOverload<>(&QWidget::update));
}

#endif // GAME_VIEWS_H
