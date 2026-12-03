#pragma once

// Calamity OBS: painel "Nota da Cena".
// Mostra a nota escrita para a cena que está no ar e, se configurada, uma contagem
// (ex.: "Intervalo em 4:32") que começa quando a cena entra no ar.
// A nota fica guardada nas configurações privadas da própria cena, então viaja junto
// com a coleção de cenas exportada.

#include <QDialog>
#include <QElapsedTimer>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QString>
#include <QTimer>

#include <obs-frontend-api.h>

struct SceneNote {
	QString note;
	QString label;
	int seconds = 0;
};

class SceneNoteDialog : public QDialog {
	Q_OBJECT
public:
	SceneNoteDialog(QWidget *parent, const QString &sceneName, const SceneNote &current);
	SceneNote Result() const;

private:
	QPlainTextEdit *noteEdit;
	QLineEdit *labelEdit;
	QSpinBox *minutesSpin;
	QSpinBox *secondsSpin;
};

class SceneNotesDock : public QFrame {
	Q_OBJECT
public:
	explicit SceneNotesDock(QWidget *parent = nullptr);
	~SceneNotesDock() override;

	static SceneNote ReadNote(obs_source_t *scene);
	static void WriteNote(obs_source_t *scene, const SceneNote &value);

private slots:
	void Refresh();
	void Tick();
	void EditClicked();

private:
	static void OnFrontendEvent(enum obs_frontend_event event, void *data);
	void SceneChanged();

	QLabel *sceneLabel;
	QLabel *noteLabel;
	QLabel *countdownLabel;
	QPushButton *editButton;
	QTimer tickTimer;
	QElapsedTimer sinceSceneStart;
	SceneNote currentNote;
};
