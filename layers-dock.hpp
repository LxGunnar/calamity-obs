#pragma once

// Calamity OBS: painel "Camadas".
// Grava várias camadas (o programa no ar, a tela vertical e quaisquer cenas do OBS)
// num único arquivo MP4, uma faixa de vídeo por camada, todas sincronizadas.
// Cada cena marcada é desenhada numa "vista" própria do OBS com o mesmo tamanho da
// tela principal e ganha o seu próprio codificador de vídeo.

#include <QElapsedTimer>
#include <QFrame>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <obs-frontend-api.h>
#include <obs.h>

#include <vector>

class LayersDock : public QFrame {
	Q_OBJECT
public:
	explicit LayersDock(QWidget *parent = nullptr);
	~LayersDock() override;

private slots:
	void RecordClicked();
	void Tick();
	void OutputStopped(int code, QString error);
	void RefreshList();

private:
	static void OnFrontendEvent(enum obs_frontend_event event, void *data);
	static void OutputStopSignal(void *data, calldata_t *cd);

	bool Start();
	void Stop();
	void Cleanup();
	void LoadSelection();
	void SaveSelection();
	QString RecordingDirectory() const;
	obs_encoder_t *CreateVideoEncoder(const char *name, video_t *video);

	QListWidget *list;
	QPushButton *recordButton;
	QLabel *statusLabel;
	QTimer tickTimer;
	QElapsedTimer recordingTime;
	QStringList selected;
	bool loading = false;

	obs_output_t *output = nullptr;
	std::vector<obs_view_t *> views;
	std::vector<obs_source_t *> viewSources;
	QString currentFile;
};
