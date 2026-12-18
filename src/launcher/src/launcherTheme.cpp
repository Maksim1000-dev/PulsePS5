#include "launcherTheme.h"

#include <QApplication>
#include <QEvent>
#include <QFile>
#include <QFont>
#include <QIODevice>
#include <QObject>
#include <QPalette>
#include <QString>
#include <QStyleFactory>
#include <QTimer>

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>

namespace {

// Design tokens let one stylesheet resource cover both color schemes; the palette decides
// which scheme is active and the event filter rebuilds the sheet when the system changes it.
struct ThemeToken {
	const char* token;
	const char* dark;
	const char* light;
};

constexpr ThemeToken THEME_TOKENS[] = {
    {"@bg", "#070b14", "#e9eff9"},
    {"@bg_alt", "#0a111f", "#f4f8fe"},
    {"@topbar_top", "#111b2e", "#ffffff"},
    {"@topbar_bottom", "#0c1424", "#f2f6fd"},
    {"@footer_bg", "#080e1a", "#edf3fb"},
    {"@surface", "#101a2c", "#ffffff"},
    {"@surface_alt", "#0d1626", "#eef4fc"},
    {"@input_bg", "#0b1322", "#ffffff"},
    {"@input_focus", "#101b30", "#ffffff"},
    {"@panel", "#111b2d", "#ffffff"},
    {"@panel_alt", "#142036", "#eff5fd"},
    {"@panel_hover", "#1a2a45", "#e4eefc"},
    {"@panel_press", "#16243c", "#d9e7fa"},
    {"@border", "#22324d", "#c9d8ec"},
    {"@border_strong", "#34507a", "#a4bddc"},
    {"@text", "#edf4ff", "#101c2f"},
    {"@text_muted", "#9fb3d4", "#4b607e"},
    {"@text_dim", "#6f84a8", "#7a8fad"},
    {"@accent", "#3b8cff", "#1f6fe5"},
    {"@accent_hover", "#5aa2ff", "#3584f5"},
    {"@accent_press", "#2670d8", "#165cc4"},
    {"@accent_border", "#5a9bf5", "#6fa4f0"},
    {"@accent_soft", "rgba(59, 140, 255, 46)", "rgba(31, 111, 229, 31)"},
    {"@selection_bg", "rgba(59, 140, 255, 71)", "rgba(31, 111, 229, 41)"},
    {"@scroll_handle", "#304668", "#b5c7df"},
    {"@scroll_handle_hover", "#4a6a9c", "#8faacb"},
    {"@menu_bg", "#101a2c", "#ffffff"},
    {"@tooltip_bg", "#12203a", "#ffffff"},
    {"@disabled_bg", "#0c1320", "#e3ebf6"},
    {"@disabled_text", "#5e6f8c", "#9aabc2"},
    {"@disabled_border", "#1d2a40", "#d5e1f0"},
};

QString BuildStyleSheet(bool dark) {
	QFile file(QStringLiteral(":/styles/launcher_theme.qss"));
	if (!file.open(QIODevice::ReadOnly)) {
		return {};
	}
	QString sheet = QString::fromUtf8(file.readAll());
	// Longer tokens first so @accent does not eat the @accent_hover prefix, etc.
	std::array<const ThemeToken*, std::size(THEME_TOKENS)> ordered {};
	std::transform(std::begin(THEME_TOKENS), std::end(THEME_TOKENS), ordered.begin(),
	               [](const ThemeToken& token) { return &token; });
	std::sort(ordered.begin(), ordered.end(), [](const ThemeToken* first, const ThemeToken* second) {
		return std::strlen(first->token) > std::strlen(second->token);
	});
	for (const auto* entry: ordered) {
		sheet.replace(QString::fromLatin1(entry->token),
		              QString::fromLatin1(dark ? entry->dark : entry->light));
	}
	return sheet;
}

bool IsDarkPalette(const QPalette& palette) {
	return palette.color(QPalette::Window).lightness() < 128;
}

class PaletteChangeFilter final : public QObject {
public:
	explicit PaletteChangeFilter(QApplication& application)
	    : QObject(&application), m_application(application) {}

protected:
	bool eventFilter(QObject* watched, QEvent* event) override {
		if (event->type() == QEvent::ApplicationPaletteChange && !m_refresh_pending) {
			m_refresh_pending = true;
			QTimer::singleShot(0, &m_application, [this] {
				m_application.setStyleSheet(BuildStyleSheet(IsDarkPalette(m_application.palette())));
				m_refresh_pending = false;
			});
		}
		return QObject::eventFilter(watched, event);
	}

private:
	QApplication& m_application;
	bool          m_refresh_pending = false;
};

} // namespace

namespace LauncherTheme {

void Initialize(QApplication& application) {
	// Fusion provides consistent widget rendering across Windows, Linux and macOS.
	if (QStyleFactory::keys().contains(QStringLiteral("Fusion"), Qt::CaseInsensitive)) {
		application.setStyle(QStyleFactory::create(QStringLiteral("Fusion")));
	}

	QFont font(QStringLiteral("Segoe UI"));
	font.setFamilies({QStringLiteral("Segoe UI"), QStringLiteral("Inter"),
	                  QStringLiteral("SF Pro Text"), QStringLiteral("Noto Sans"),
	                  QStringLiteral("Arial")});
	font.setPointSize(10);
	application.setFont(font);
	application.setStyleSheet(BuildStyleSheet(IsDarkPalette(application.palette())));
	application.installEventFilter(new PaletteChangeFilter(application));
}

} // namespace LauncherTheme
