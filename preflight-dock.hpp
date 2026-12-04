#pragma once

// Calamity OBS: painel "Conferência antes de ir ao ar".
// Um botão confere o som e a imagem das cenas e mostra verde, amarelo ou vermelho.
// O painel SÓ OLHA: não muda volume, mudo, aparelho nem cena. Quem conserta é o operador.

#include <QCheckBox>
#include <QFrame>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QTimer>

#include <obs-frontend-api.h>
#include <obs.h>

#include <atomic>
#include <memory>
#include <vector>

class PreflightDock : public QFrame {
	Q_OBJECT
public:
	explicit PreflightDock(QWidget *parent = nullptr);
	~PreflightDock() override;

	// Um "ouvido" preso a uma fonte de som enquanto a conferência escuta.
	struct Probe {
		obs_source_t *source = nullptr; // referência forte enquanto escuta
		size_t channels = 2;
		std::atomic<float> peak{0.0f};
	};

private slots:
	void StartClicked();
	void ListenTick();

private:
	static void OnFrontendEvent(enum obs_frontend_event event, void *data);
	void StopListening();
	void Evaluate();
	void WarnOnStreamStart();

	QLabel *summaryLabel;
	QPushButton *startButton;
	QCheckBox *autoCheckBox;
	QListWidget *resultList;
	QTimer listenTimer;
	int secondsLeft = 0;
	std::vector<std::unique_ptr<Probe>> probes;
};
