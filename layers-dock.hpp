#pragma once

// Calamity OBS: painel "Camadas".
// Grava várias camadas (o programa no ar, a tela vertical e quaisquer cenas do OBS)
// num único arquivo MP4, uma faixa de vídeo por camada, todas sincronizadas.
// Cada cena marcada é desenhada numa "vista" própria do OBS com o mesmo tamanho da
// tela principal e ganha o seu próprio codificador de vídeo.
// Som: a faixa 1 é o som do que está no ar (tudo junto). Cada som marcado na lista "Sons"
// (até 5) ganha também uma faixa só dele (faixas 2 a 6), sem mudar nada na transmissão.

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

#include <atomic>
#include <memory>
#include <vector>

struct LayerAudioCapture;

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
	void RefreshSoundList();

private:
	static void OnFrontendEvent(enum obs_frontend_event event, void *data);
	static void OutputStopSignal(void *data, calldata_t *cd);
	static void OnSourceSignal(void *data, calldata_t *cd);

	bool Start();
	void Stop();
	void Cleanup();
	void LoadSelection();
	void SaveSelection();
	QString RecordingDirectory() const;
	obs_encoder_t *CreateVideoEncoder(const char *name, video_t *video);
	bool StartSceneAudio(const std::vector<obs_source_t *> &scenes);
	void StopSceneAudio();
	void UpdateAudioHints();

	QListWidget *list;
	QListWidget *soundList;
	QPushButton *recordButton;
	QLabel *statusLabel;
	QTimer tickTimer;
	QElapsedTimer recordingTime;
	QStringList selected;
	QStringList selectedSounds;
	std::atomic<bool> soundRefreshQueued{false};
	bool loading = false;

	obs_output_t *output = nullptr;
	std::vector<obs_view_t *> views;
	std::vector<obs_source_t *> viewSources;
	QString currentFile;

	// Som próprio das cenas (faixas 2 a 6).
	std::shared_ptr<LayerAudioCapture> audioCapture;
	std::vector<obs_source_t *> audioActiveScenes;
	QStringList audioTrackNames;
};
