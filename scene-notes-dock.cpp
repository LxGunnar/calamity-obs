#include "scene-notes-dock.hpp"

#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QVBoxLayout>

#include <obs-module.h>

// Chaves nas configurações privadas da cena (salvas na coleção de cenas).
static const char *KEY_NOTE = "calamity_note";
static const char *KEY_LABEL = "calamity_countdown_label";
static const char *KEY_SECONDS = "calamity_countdown_seconds";

static QString DefaultLabel()
{
	return QString::fromUtf8("Intervalo");
}

static QString FormatTime(qint64 totalSeconds)
{
	const qint64 h = totalSeconds / 3600;
	const qint64 m = (totalSeconds % 3600) / 60;
	const qint64 s = totalSeconds % 60;
	if (h > 0) {
		return QString::asprintf("%lld:%02lld:%02lld", (long long)h, (long long)m, (long long)s);
	}
	return QString::asprintf("%lld:%02lld", (long long)m, (long long)s);
}

// ---------------------------------------------------------------------------
// Janela de edição

SceneNoteDialog::SceneNoteDialog(QWidget *parent, const QString &sceneName, const SceneNote &current) : QDialog(parent)
{
	setWindowTitle(QString::fromUtf8("Nota da cena: ") + sceneName);
	setModal(true);
	setMinimumWidth(420);

	auto layout = new QVBoxLayout(this);

	auto noteTitle = new QLabel(QString::fromUtf8("Nota (o operador lê ao entrar na cena):"));
	layout->addWidget(noteTitle);

	noteEdit = new QPlainTextEdit(this);
	noteEdit->setPlainText(current.note);
	noteEdit->setPlaceholderText(QString::fromUtf8("Ex.: ler o patrocinador; trocar a câmera antes de sair do intervalo"));
	noteEdit->setMinimumHeight(120);
	layout->addWidget(noteEdit);

	auto form = new QFormLayout;

	labelEdit = new QLineEdit(this);
	labelEdit->setText(current.label.isEmpty() ? DefaultLabel() : current.label);
	labelEdit->setPlaceholderText(DefaultLabel());
	form->addRow(QString::fromUtf8("Nome do aviso:"), labelEdit);

	auto timeRow = new QHBoxLayout;
	minutesSpin = new QSpinBox(this);
	minutesSpin->setRange(0, 600);
	minutesSpin->setSuffix(QString::fromUtf8(" min"));
	minutesSpin->setValue(current.seconds / 60);
	secondsSpin = new QSpinBox(this);
	secondsSpin->setRange(0, 59);
	secondsSpin->setSuffix(QString::fromUtf8(" s"));
	secondsSpin->setValue(current.seconds % 60);
	timeRow->addWidget(minutesSpin);
	timeRow->addWidget(secondsSpin);
	timeRow->addStretch();
	form->addRow(QString::fromUtf8("Tempo até o aviso:"), timeRow);

	auto hint = new QLabel(QString::fromUtf8("A contagem começa quando a cena entra no ar. Deixe 0 min e 0 s para não ter contagem."));
	hint->setWordWrap(true);
	hint->setStyleSheet(QString::fromUtf8("color: gray;"));
	form->addRow(hint);

	layout->addLayout(form);

	auto buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
	connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
	layout->addWidget(buttons);
}

SceneNote SceneNoteDialog::Result() const
{
	SceneNote r;
	r.note = noteEdit->toPlainText().trimmed();
	r.label = labelEdit->text().trimmed();
	if (r.label.isEmpty()) {
		r.label = DefaultLabel();
	}
	r.seconds = minutesSpin->value() * 60 + secondsSpin->value();
	return r;
}

// ---------------------------------------------------------------------------
// Leitura e gravação na cena

SceneNote SceneNotesDock::ReadNote(obs_source_t *scene)
{
	SceneNote r;
	if (!scene) {
		return r;
	}
	obs_data_t *priv = obs_source_get_private_settings(scene);
	if (!priv) {
		return r;
	}
	r.note = QString::fromUtf8(obs_data_get_string(priv, KEY_NOTE));
	r.label = QString::fromUtf8(obs_data_get_string(priv, KEY_LABEL));
	r.seconds = (int)obs_data_get_int(priv, KEY_SECONDS);
	if (r.label.isEmpty()) {
		r.label = DefaultLabel();
	}
	obs_data_release(priv);
	return r;
}

void SceneNotesDock::WriteNote(obs_source_t *scene, const SceneNote &value)
{
	if (!scene) {
		return;
	}
	obs_data_t *priv = obs_source_get_private_settings(scene);
	if (!priv) {
		return;
	}
	obs_data_set_string(priv, KEY_NOTE, value.note.toUtf8().constData());
	obs_data_set_string(priv, KEY_LABEL, value.label.toUtf8().constData());
	obs_data_set_int(priv, KEY_SECONDS, value.seconds);
	obs_data_release(priv);
}

// ---------------------------------------------------------------------------
// Painel

SceneNotesDock::SceneNotesDock(QWidget *parent) : QFrame(parent)
{
	auto layout = new QVBoxLayout(this);
	layout->setContentsMargins(8, 8, 8, 8);
	layout->setSpacing(8);

	sceneLabel = new QLabel(this);
	sceneLabel->setStyleSheet(QString::fromUtf8("font-weight: bold; font-size: 13px;"));
	sceneLabel->setWordWrap(true);
	layout->addWidget(sceneLabel);

	countdownLabel = new QLabel(this);
	countdownLabel->setAlignment(Qt::AlignCenter);
	countdownLabel->setVisible(false);
	layout->addWidget(countdownLabel);

	noteLabel = new QLabel(this);
	noteLabel->setWordWrap(true);
	noteLabel->setAlignment(Qt::AlignLeft | Qt::AlignTop);
	noteLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
	layout->addWidget(noteLabel, 1);

	editButton = new QPushButton(QString::fromUtf8("Editar nota"), this);
	connect(editButton, &QPushButton::clicked, this, &SceneNotesDock::EditClicked);
	layout->addWidget(editButton);

	tickTimer.setInterval(250);
	connect(&tickTimer, &QTimer::timeout, this, &SceneNotesDock::Tick);
	tickTimer.start();

	sinceSceneStart.start();
	obs_frontend_add_event_callback(OnFrontendEvent, this);
	Refresh();
}

SceneNotesDock::~SceneNotesDock()
{
	tickTimer.stop();
	obs_frontend_remove_event_callback(OnFrontendEvent, this);
}

void SceneNotesDock::OnFrontendEvent(enum obs_frontend_event event, void *data)
{
	auto dock = static_cast<SceneNotesDock *>(data);
	switch (event) {
	case OBS_FRONTEND_EVENT_SCENE_CHANGED:
		dock->SceneChanged();
		break;
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
		dock->sinceSceneStart.restart();
		dock->Refresh();
		break;
	case OBS_FRONTEND_EVENT_SCENE_LIST_CHANGED:
		// Cena criada/renomeada: atualiza o nome sem zerar a contagem.
		dock->Refresh();
		break;
	case OBS_FRONTEND_EVENT_EXIT:
		dock->tickTimer.stop();
		break;
	default:
		break;
	}
}

void SceneNotesDock::SceneChanged()
{
	sinceSceneStart.restart();
	Refresh();
}

void SceneNotesDock::Refresh()
{
	obs_source_t *scene = obs_frontend_get_current_scene();
	if (!scene) {
		sceneLabel->setText(QString::fromUtf8("Nenhuma cena no ar"));
		currentNote = SceneNote();
		noteLabel->setText(QString());
		editButton->setEnabled(false);
		Tick();
		return;
	}

	sceneLabel->setText(QString::fromUtf8("No ar: ") + QString::fromUtf8(obs_source_get_name(scene)));
	currentNote = ReadNote(scene);
	obs_source_release(scene);
	editButton->setEnabled(true);

	if (currentNote.note.isEmpty()) {
		noteLabel->setText(QString::fromUtf8("Sem nota nesta cena. Clique em Editar nota para escrever."));
		noteLabel->setStyleSheet(QString::fromUtf8("color: gray; font-size: 13px;"));
	} else {
		noteLabel->setText(currentNote.note);
		noteLabel->setStyleSheet(QString::fromUtf8("font-size: 16px;"));
	}
	Tick();
}

void SceneNotesDock::Tick()
{
	if (currentNote.seconds <= 0) {
		if (countdownLabel->isVisible()) {
			countdownLabel->setVisible(false);
		}
		return;
	}

	const qint64 remainingMs = (qint64)currentNote.seconds * 1000 - sinceSceneStart.elapsed();
	QString text;
	QString style;
	if (remainingMs > 0) {
		const qint64 remaining = (remainingMs + 999) / 1000; // arredonda para cima: 4:32 até virar 4:31
		text = currentNote.label + QString::fromUtf8(" em ") + FormatTime(remaining);
		style = QString::fromUtf8("font-size: 22px; font-weight: bold; padding: 6px; border-radius: 6px;");
	} else {
		text = currentNote.label + QString::fromUtf8(" agora!");
		style = QString::fromUtf8(
			"font-size: 22px; font-weight: bold; padding: 6px; border-radius: 6px; color: white; background: rgb(200,30,30);");
	}
	if (countdownLabel->text() != text) {
		countdownLabel->setText(text);
	}
	if (countdownLabel->styleSheet() != style) {
		countdownLabel->setStyleSheet(style);
	}
	if (!countdownLabel->isVisible()) {
		countdownLabel->setVisible(true);
	}
}

void SceneNotesDock::EditClicked()
{
	obs_source_t *scene = obs_frontend_get_current_scene();
	if (!scene) {
		return;
	}
	const QString name = QString::fromUtf8(obs_source_get_name(scene));
	SceneNoteDialog dialog(this, name, ReadNote(scene));
	if (dialog.exec() == QDialog::Accepted) {
		WriteNote(scene, dialog.Result());
		obs_frontend_save();
	}
	obs_source_release(scene);
	Refresh();
}
