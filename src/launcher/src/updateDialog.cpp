#include "updateDialog.h"

#include <QDateTime>
#include <QFont>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLocale>
#include <QPushButton>
#include <QSizePolicy>
#include <QTextBrowser>
#include <QTextDocument>
#include <QVBoxLayout>

namespace {

QString FormatSize(qint64 bytes) {
	if (bytes <= 0) {
		return {};
	}
	const auto megabytes = static_cast<double>(bytes) / (1024.0 * 1024.0);
	return QStringLiteral("%1 MB").arg(megabytes, 0, 'f', 1);
}

QString FormatDate(const QDateTime& date) {
	if (!date.isValid()) {
		return {};
	}
	return QLocale::system().toString(date.toLocalTime(), QLocale::ShortFormat);
}

QLabel* MakeVersionLabel(const QString& text, const char* object_name) {
	auto* label = new QLabel(text);
	label->setObjectName(QString::fromLatin1(object_name));
	label->setTextFormat(Qt::PlainText);
	label->setWordWrap(true);
	label->setTextInteractionFlags(Qt::TextSelectableByMouse);
	return label;
}

} // namespace

UpdateDialog::UpdateDialog(const UpdateRelease::Info& release, const QString& current_tag,
                           QWidget* parent)
    : QDialog(parent) {
	setObjectName(QStringLiteral("update_dialog"));
	setWindowTitle(tr("PulsePS5 Update"));
	setWindowModality(Qt::ApplicationModal);
	setWindowFlag(Qt::WindowContextHelpButtonHint, false);
	setSizeGripEnabled(false);
	setMinimumWidth(680);
	resize(720, 620);

	auto* root = new QVBoxLayout(this);
	root->setContentsMargins(24, 24, 24, 20);
	root->setSpacing(16);

	auto* header = new QFrame(this);
	header->setObjectName(QStringLiteral("update_header"));
	header->setAttribute(Qt::WA_StyledBackground, true);
	auto* header_layout = new QHBoxLayout(header);
	header_layout->setContentsMargins(20, 18, 20, 18);
	header_layout->setSpacing(16);

	auto* logo = new QLabel(header);
	logo->setObjectName(QStringLiteral("update_logo"));
	const auto icon = QIcon(QStringLiteral(":/icons/pulse.svg"));
	if (!icon.isNull()) {
		logo->setPixmap(icon.pixmap(58, 58));
		logo->setFixedSize(58, 58);
	} else {
		logo->hide();
	}
	header_layout->addWidget(logo, 0, Qt::AlignTop);

	auto* header_text = new QVBoxLayout;
	header_text->setSpacing(6);
	auto* badge = new QLabel(tr("UPDATE AVAILABLE"), header);
	badge->setObjectName(QStringLiteral("update_badge"));
	badge->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
	header_text->addWidget(badge);

	auto* title = new QLabel(tr("A new PulsePS5 version is ready"), header);
	title->setObjectName(QStringLiteral("update_title"));
	title->setWordWrap(true);
	header_text->addWidget(title);

	auto* subtitle = new QLabel(
	    tr("Version %1 is available. Your games, saves and settings will stay in place.")
	        .arg(release.tag),
	    header);
	subtitle->setObjectName(QStringLiteral("update_subtitle"));
	subtitle->setWordWrap(true);
	subtitle->setTextFormat(Qt::PlainText);
	header_text->addWidget(subtitle);
	header_layout->addLayout(header_text, 1);
	root->addWidget(header);

	auto* versions = new QFrame(this);
	versions->setObjectName(QStringLiteral("update_versions"));
	versions->setAttribute(Qt::WA_StyledBackground, true);
	auto* versions_layout = new QHBoxLayout(versions);
	versions_layout->setContentsMargins(18, 13, 18, 13);
	versions_layout->setSpacing(40);

	auto* installed_column = new QVBoxLayout;
	installed_column->setSpacing(2);
	installed_column->addWidget(MakeVersionLabel(tr("INSTALLED"), "update_version_label"));
	installed_column->addWidget(MakeVersionLabel(
	    current_tag.isEmpty() ? tr("Unknown") : current_tag, "update_version_value"));
	versions_layout->addLayout(installed_column);

	auto* available_column = new QVBoxLayout;
	available_column->setSpacing(2);
	available_column->addWidget(MakeVersionLabel(tr("AVAILABLE"), "update_version_label"));
	available_column->addWidget(MakeVersionLabel(release.tag, "update_version_value"));
	versions_layout->addLayout(available_column);

	QString details;
	if (!release.published_at.isNull()) {
		details = tr("Published %1").arg(FormatDate(release.published_at));
	}
	const auto size = FormatSize(release.size);
	if (!size.isEmpty()) {
		if (!details.isEmpty()) {
			details += QStringLiteral(" | ");
		}
		details += size;
	}
	if (!details.isEmpty()) {
		auto* details_column = new QVBoxLayout;
		details_column->setSpacing(2);
		details_column->addWidget(MakeVersionLabel(tr("RELEASE"), "update_version_label"));
		details_column->addWidget(MakeVersionLabel(details, "update_version_value"));
		versions_layout->addLayout(details_column);
	}
	versions_layout->addStretch();
	root->addWidget(versions);

	auto* notes_title = new QLabel(tr("What's new"), this);
	notes_title->setObjectName(QStringLiteral("update_section"));
	root->addWidget(notes_title);

	auto* notes = new QTextBrowser(this);
	notes->setObjectName(QStringLiteral("update_notes"));
	notes->setReadOnly(true);
	notes->setOpenExternalLinks(true);
	notes->setMinimumHeight(220);
	notes->document()->setBaseUrl(release.page_url);
	notes->document()->setDefaultStyleSheet(QStringLiteral(
	    "body { color: #dbe6f8; font-size: 10pt; }"
	    "h1, h2, h3 { color: #f4f8ff; font-weight: 700; }"
	    "h1 { font-size: 14pt; } h2 { font-size: 12pt; } h3 { font-size: 11pt; }"
	    "a { color: #6eb0ff; text-decoration: none; }"
	    "li { margin-bottom: 3px; }"
	    "code { color: #a9d2ff; }"));
	const auto notes_text = release.notes.trimmed();
	if (notes_text.isEmpty()) {
		notes->setPlainText(tr("No release notes were provided for this build."));
	} else {
		notes->setMarkdown(notes_text.left(64 * 1024));
	}
	root->addWidget(notes, 1);

	auto* footer = new QLabel(
	    tr("The launcher will restart after the download. Close any running game first."), this);
	footer->setObjectName(QStringLiteral("update_footer"));
	footer->setWordWrap(true);
	root->addWidget(footer);

	auto* buttons = new QHBoxLayout;
	buttons->setSpacing(10);
	auto* later = new QPushButton(tr("Later"), this);
	later->setObjectName(QStringLiteral("update_later"));
	auto* open = new QPushButton(tr("Open release page"), this);
	open->setObjectName(QStringLiteral("update_open"));
	auto* install = new QPushButton(tr("Install update"), this);
	install->setObjectName(QStringLiteral("update_install"));
	install->setDefault(true);
	buttons->addWidget(later);
	buttons->addStretch();
	buttons->addWidget(open);
	buttons->addWidget(install);
	root->addLayout(buttons);

	connect(later, &QPushButton::clicked, this, [this] {
		m_action = Action::Later;
		reject();
	});
	connect(open, &QPushButton::clicked, this, [this] {
		m_action = Action::OpenPage;
		accept();
	});
	connect(install, &QPushButton::clicked, this, [this] {
		m_action = Action::Install;
		accept();
	});

	setStyleSheet(QStringLiteral(R"(
		QDialog#update_dialog {
			background-color: #0b1020;
		}
		QFrame#update_header {
			background: qlineargradient(x1:0, y1:0, x2:1, y2:1,
			                            stop:0 #14233c, stop:0.55 #112039, stop:1 #0d1a2f);
			border: 1px solid #2b4b7a;
			border-radius: 14px;
		}
		QLabel#update_badge {
			color: #cfe4ff;
			background-color: #173a6b;
			border: 1px solid #3d74b8;
			border-radius: 10px;
			padding: 4px 10px;
			font-size: 8pt;
			font-weight: 700;
			letter-spacing: 1px;
		}
		QLabel#update_title {
			color: #f8fbff;
			font-size: 20pt;
			font-weight: 700;
		}
		QLabel#update_subtitle {
			color: #b8c8e2;
			font-size: 10pt;
		}
		QLabel#update_version_label {
			color: #8295b3;
			font-size: 8pt;
			font-weight: 700;
			letter-spacing: 1px;
		}
		QLabel#update_version_value {
			color: #f2f7ff;
			font-size: 10pt;
			font-weight: 600;
		}
		QFrame#update_versions {
			background-color: #101a2b;
			border: 1px solid #263b5b;
			border-radius: 10px;
		}
		QLabel#update_section {
			color: #9cc2ff;
			font-size: 11pt;
			font-weight: 700;
		}
		QTextBrowser#update_notes {
			background-color: #0f1728;
			border: 1px solid #263b5b;
			border-radius: 10px;
			padding: 10px;
			color: #dbe6f8;
		}
		QLabel#update_footer {
			color: #7f90ad;
			font-size: 9pt;
		}
		QPushButton#update_install {
			background-color: #1769e0;
			border: 1px solid #4b91ff;
			font-weight: 700;
			padding: 9px 18px;
		}
		QPushButton#update_install:hover {
			background-color: #287cf4;
		}
		QPushButton#update_open {
			background-color: #1a2941;
			border: 1px solid #3a5277;
		}
		QPushButton#update_open:hover {
			background-color: #24395a;
			border-color: #5b95e6;
		}
		QPushButton#update_later {
			background-color: transparent;
			border: 1px solid #2d3e5b;
			color: #a9b8d4;
			padding: 9px 16px;
		}
		QPushButton#update_later:hover {
			background-color: #172238;
			color: #f4f8ff;
		}
	)"));
}
