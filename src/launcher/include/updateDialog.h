#ifndef UPDATE_DIALOG_H
#define UPDATE_DIALOG_H

#include "updateRelease.h"

#include <QDialog>

class UpdateDialog final: public QDialog {
public:
	enum class Action { Install, OpenPage, Later };

	UpdateDialog(const UpdateRelease::Info& release, const QString& current_tag,
	             QWidget* parent = nullptr);

	[[nodiscard]] Action ChosenAction() const { return m_action; }

private:
	Action m_action = Action::Later;
};

#endif // UPDATE_DIALOG_H
