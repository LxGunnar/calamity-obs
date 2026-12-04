#include "layers-dock.hpp"

#include <QDir>
#include <QMessageBox>
#include <QStandardPaths>
#include <QVBoxLayout>

#include <obs-module.h>
#include <util/config-file.h>
#include <util/dstr.h>
#include <util/platform.h>

#include <util/util_uint64.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <cstring>
#include <deque>
#include <mutex>

// Ids especiais da lista (as demais linhas são nomes de cena).
static const char *ID_PROGRAM = "__programa__";
static const char *ID_VERTICAL = "__vertical__";
static const char *VERTICAL_CANVAS_NAME = "Calamity Vertical";

// O OBS aceita no máximo 10 faixas de vídeo por arquivo (MAX_OUTPUT_VIDEO_ENCODERS).
static const int MAX_LAYERS = 10;
static const int LAYER_BITRATE_KBPS = 15000;

// O arquivo aceita 6 faixas de som: a 1 é o som do ar (tudo junto), sobram 5 para sons separados.
static const int MAX_SOUND_TRACKS = 5;

// ---------------------------------------------------------------------------
// Um som por faixa
//
// O OBS calcula o som de TODAS as fontes de áudio a cada "tique" (~21 ms). No fim de cada
// tique, o plugin lê o som que o OBS acabou de calcular para cada fonte marcada na lista
// "Sons" (microfone, captura de janela, jogo...) e põe cada uma na sua própria faixa.
// Nada é plugado na mesa de som do OBS: a transmissão não muda.

struct LayerAudioCapture {
	std::mutex mutex;
	size_t channels = 2;
	uint32_t sampleRate = 48000;
	size_t layers = 0;
	std::vector<obs_weak_source_t *> scenes; // as fontes de som, uma por faixa
	std::vector<std::string> names;

	// Um bloco por tique, com o som de todas as cenas, já com o horário certo.
	struct Chunk {
		uint64_t ts = 0;
		std::vector<float> data; // layers * channels * AUDIO_OUTPUT_FRAMES
	};
	std::deque<Chunk> queue;

	audio_t *audio = nullptr;
	bool mainConnected = false;
	uint32_t extraMixesConnected = 0;

	// Diagnóstico para o log do OBS.
	struct Stats {
		uint64_t mixed = 0, skipped = 0;
		float peak = 0.0f;
	};
	std::vector<Stats> stats;
	uint64_t ticks = 0;
};

// Qual cálculo do OBS usar para a fonte: a faixa 1 se ela estiver marcada nela; senão a
// primeira faixa marcada (ex.: um jogo que só vai na faixa 2). -1 = fonte sem faixa nenhuma.
static int pick_mix(obs_source_t *source)
{
	const uint32_t mixers = obs_source_get_audio_mixers(source);
	for (int mix = 0; mix < MAX_AUDIO_MIXES; mix++) {
		if (mixers & (1u << mix))
			return mix;
	}
	return -1;
}

// Fim de cada tique da mesa do OBS: monta o som de cada cena com o horário do tique.
static void main_audio_tick(void *param, size_t, struct audio_data *data)
{
	auto cap = static_cast<LayerAudioCapture *>(param);
	const uint64_t tick = data->timestamp;
	const uint64_t tickEnd = tick + util_mul_div64(AUDIO_OUTPUT_FRAMES, 1000000000ULL, cap->sampleRate);

	LayerAudioCapture::Chunk chunk;
	chunk.ts = tick;
	chunk.data.assign(cap->layers * cap->channels * AUDIO_OUTPUT_FRAMES, 0.0f);

	std::lock_guard<std::mutex> lock(cap->mutex);
	for (size_t i = 0; i < cap->layers; i++) {
		auto &st = cap->stats[i];
		obs_source_t *src = obs_weak_source_get_source(cap->scenes[i]);
		if (!src) {
			st.skipped++;
			continue;
		}
		// Atenção ao relógio: ao terminar o tique, o OBS já adianta o horário de cada fonte para o
		// fim do tique (tickEnd). Então "horário == fim do tique" quer dizer "tocou neste tique".
		const uint64_t ts = obs_source_get_audio_timestamp(src);
		const int mix = pick_mix(src);
		const uint64_t tol = 50000; // 50 µs de folga para arredondamento
		size_t start = 0;
		bool ok = mix >= 0 && !obs_source_removed(src) && !obs_source_audio_pending(src) && ts;
		if (ok) {
			if (ts + tol >= tickEnd && ts <= tickEnd + tol) {
				start = 0;
			} else if (ts >= tick && ts < tickEnd) {
				start = (size_t)util_mul_div64(ts - tick, cap->sampleRate, 1000000000ULL);
				ok = start < AUDIO_OUTPUT_FRAMES;
			} else {
				ok = false;
			}
		}
		if (!ok) {
			st.skipped++;
			obs_source_release(src);
			continue;
		}
		struct obs_source_audio_mix m = {};
		obs_source_get_audio_mix(src, &m);
		float *layer = chunk.data.data() + i * cap->channels * AUDIO_OUTPUT_FRAMES;
		for (size_t c = 0; c < cap->channels; c++) {
			const float *in = m.output[mix].data[c];
			if (!in)
				continue;
			float *out = layer + c * AUDIO_OUTPUT_FRAMES + start;
			for (size_t f = 0; f < AUDIO_OUTPUT_FRAMES - start; f++) {
				out[f] = in[f];
				const float v = std::fabs(in[f]);
				if (v > st.peak)
					st.peak = v;
			}
		}
		st.mixed++;
		obs_source_release(src);
	}

	cap->queue.push_back(std::move(chunk));
	// Segurança: se a nossa mesa parar de puxar, não deixa a fila crescer sem fim (~5 s).
	while (cap->queue.size() > 250) {
		cap->queue.pop_front();
	}

	// Log: um resumo aos ~5 s e depois a cada ~1 min.
	cap->ticks++;
	if (cap->ticks == 250 || cap->ticks % 2800 == 0) {
		for (size_t i = 0; i < cap->layers; i++) {
			auto &st = cap->stats[i];
			blog(LOG_INFO, "[Calamity OBS] faixa %zu = som '%s': lidos=%llu pulados=%llu pico=%.4f", i + 2,
			     cap->names[i].c_str(), (unsigned long long)st.mixed, (unsigned long long)st.skipped, st.peak);
			st = LayerAudioCapture::Stats();
		}
	}
}

// Só mantém as faixas 2 a 6 do OBS calculadas durante a gravação (para fontes fora da faixa 1).
static void main_audio_noop(void *, size_t, struct audio_data *) {}

static bool layers_audio_input(void *param, uint64_t, uint64_t, uint64_t *new_ts, uint32_t, struct audio_output_data *mixes)
{
	auto cap = static_cast<LayerAudioCapture *>(param);
	std::lock_guard<std::mutex> lock(cap->mutex);
	if (cap->queue.empty()) {
		return false;
	}
	LayerAudioCapture::Chunk chunk = std::move(cap->queue.front());
	cap->queue.pop_front();
	for (size_t i = 0; i < cap->layers && i < MAX_AUDIO_MIXES; i++) {
		for (size_t c = 0; c < cap->channels; c++) {
			if (mixes[i].data[c]) {
				memcpy(mixes[i].data[c], chunk.data.data() + (i * cap->channels + c) * AUDIO_OUTPUT_FRAMES,
				       sizeof(float) * AUDIO_OUTPUT_FRAMES);
			}
		}
	}
	*new_ts = chunk.ts;
	return true;
}

static QString FormatElapsed(qint64 ms)
{
	const qint64 total = ms / 1000;
	const qint64 h = total / 3600;
	const qint64 m = (total % 3600) / 60;
	const qint64 s = total % 60;
	if (h > 0) {
		return QString::asprintf("%lld:%02lld:%02lld", (long long)h, (long long)m, (long long)s);
	}
	return QString::asprintf("%02lld:%02lld", (long long)m, (long long)s);
}

static QString AudioSummary(const QStringList &scenes)
{
	QString text = QString::fromUtf8("\nSom: faixa 1 = no ar");
	for (int i = 0; i < scenes.size(); i++) {
		text += QString::fromUtf8(" · faixa %1 = %2").arg(i + 2).arg(scenes[i]);
	}
	return text;
}

LayersDock::LayersDock(QWidget *parent) : QFrame(parent)
{
	auto layout = new QVBoxLayout(this);
	layout->setContentsMargins(8, 8, 8, 8);
	layout->setSpacing(6);

	auto hint = new QLabel(QString::fromUtf8("Imagens: cada camada marcada vira uma faixa de vídeo no mesmo arquivo."),
			       this);
	hint->setWordWrap(true);
	layout->addWidget(hint);

	list = new QListWidget(this);
	layout->addWidget(list, 1);
	connect(list, &QListWidget::itemChanged, this, [this](QListWidgetItem *) {
		if (!loading) {
			SaveSelection();
		}
	});

	auto soundHint = new QLabel(QString::fromUtf8("Sons: a faixa 1 é sempre tudo junto (como no ar). "
						      "Cada som marcado aqui sai também numa faixa só dele (até 5)."),
				    this);
	soundHint->setWordWrap(true);
	layout->addWidget(soundHint);

	soundList = new QListWidget(this);
	layout->addWidget(soundList, 1);
	connect(soundList, &QListWidget::itemChanged, this, [this](QListWidgetItem *) {
		if (!loading) {
			SaveSelection();
			UpdateAudioHints();
		}
	});

	recordButton = new QPushButton(QString::fromUtf8("Gravar camadas"), this);
	recordButton->setMinimumHeight(32);
	recordButton->setCheckable(true);
	recordButton->setStyleSheet(QString::fromUtf8("QPushButton:checked{background: rgb(200,30,30); color: white;}"));
	connect(recordButton, &QPushButton::clicked, this, &LayersDock::RecordClicked);
	layout->addWidget(recordButton);

	statusLabel = new QLabel(this);
	statusLabel->setWordWrap(true);
	statusLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
	layout->addWidget(statusLabel);

	tickTimer.setInterval(500);
	connect(&tickTimer, &QTimer::timeout, this, &LayersDock::Tick);

	LoadSelection();
	obs_frontend_add_event_callback(OnFrontendEvent, this);
	signal_handler_t *sh = obs_get_signal_handler();
	signal_handler_connect(sh, "source_create", OnSourceSignal, this);
	signal_handler_connect(sh, "source_destroy", OnSourceSignal, this);
	signal_handler_connect(sh, "source_rename", OnSourceSignal, this);
	RefreshList();
}

// Uma fonte foi criada, apagada ou renomeada: atualiza a lista de sons (uma vez só, na fila).
void LayersDock::OnSourceSignal(void *data, calldata_t *)
{
	auto dock = static_cast<LayersDock *>(data);
	if (dock->soundRefreshQueued.exchange(true)) {
		return;
	}
	QMetaObject::invokeMethod(dock, "RefreshSoundList", Qt::QueuedConnection);
}

LayersDock::~LayersDock()
{
	obs_frontend_remove_event_callback(OnFrontendEvent, this);
	signal_handler_t *sh = obs_get_signal_handler();
	signal_handler_disconnect(sh, "source_create", OnSourceSignal, this);
	signal_handler_disconnect(sh, "source_destroy", OnSourceSignal, this);
	signal_handler_disconnect(sh, "source_rename", OnSourceSignal, this);
	if (output) {
		signal_handler_disconnect(obs_output_get_signal_handler(output), "stop", OutputStopSignal, this);
		obs_output_force_stop(output);
	}
	Cleanup();
}

void LayersDock::OnFrontendEvent(enum obs_frontend_event event, void *data)
{
	auto dock = static_cast<LayersDock *>(data);
	switch (event) {
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
	case OBS_FRONTEND_EVENT_SCENE_LIST_CHANGED:
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
		dock->RefreshList();
		break;
	case OBS_FRONTEND_EVENT_EXIT:
		if (dock->output) {
			signal_handler_disconnect(obs_output_get_signal_handler(dock->output), "stop", OutputStopSignal, dock);
			obs_output_force_stop(dock->output);
			dock->Cleanup();
		}
		break;
	default:
		break;
	}
}

// ---------------------------------------------------------------------------
// Lista e seleção

void LayersDock::LoadSelection()
{
	selected.clear();
	char *path = obs_module_config_path("camadas.json");
	obs_data_t *data = path ? obs_data_create_from_json_file_safe(path, "bak") : nullptr;
	bfree(path);
	if (!data) {
		selected << QString::fromUtf8(ID_PROGRAM);
		return;
	}
	obs_data_array_t *arr = obs_data_get_array(data, "selected");
	const size_t count = obs_data_array_count(arr);
	for (size_t i = 0; i < count; i++) {
		obs_data_t *item = obs_data_array_item(arr, i);
		selected << QString::fromUtf8(obs_data_get_string(item, "id"));
		obs_data_release(item);
	}
	obs_data_array_release(arr);

	selectedSounds.clear();
	obs_data_array_t *sounds = obs_data_get_array(data, "sounds");
	const size_t soundCount = obs_data_array_count(sounds);
	for (size_t i = 0; i < soundCount; i++) {
		obs_data_t *item = obs_data_array_item(sounds, i);
		selectedSounds << QString::fromUtf8(obs_data_get_string(item, "name"));
		obs_data_release(item);
	}
	obs_data_array_release(sounds);
	obs_data_release(data);
}

void LayersDock::SaveSelection()
{
	selected.clear();
	for (int i = 0; i < list->count(); i++) {
		auto item = list->item(i);
		if (item->checkState() == Qt::Checked) {
			selected << item->data(Qt::UserRole).toString();
		}
	}
	if (soundList->count() > 0 || selectedSounds.isEmpty()) {
		selectedSounds.clear();
		for (int i = 0; i < soundList->count(); i++) {
			auto item = soundList->item(i);
			if (item->checkState() == Qt::Checked) {
				selectedSounds << item->data(Qt::UserRole).toString();
			}
		}
	}

	char *dir = obs_module_config_path("");
	if (dir) {
		os_mkdirs(dir);
		bfree(dir);
	}
	char *path = obs_module_config_path("camadas.json");
	if (!path) {
		return;
	}
	obs_data_t *data = obs_data_create();
	obs_data_array_t *arr = obs_data_array_create();
	for (const auto &id : selected) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "id", id.toUtf8().constData());
		obs_data_array_push_back(arr, item);
		obs_data_release(item);
	}
	obs_data_set_array(data, "selected", arr);
	obs_data_array_release(arr);
	obs_data_array_t *sounds = obs_data_array_create();
	for (const auto &name : selectedSounds) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "name", name.toUtf8().constData());
		obs_data_array_push_back(sounds, item);
		obs_data_release(item);
	}
	obs_data_set_array(data, "sounds", sounds);
	obs_data_array_release(sounds);
	obs_data_save_json_safe(data, path, "tmp", "bak");
	obs_data_release(data);
	bfree(path);
}

void LayersDock::RefreshList()
{
	loading = true;
	list->clear();

	auto addItem = [this](const QString &text, const QString &id) {
		auto item = new QListWidgetItem(text, list);
		item->setData(Qt::UserRole, id);
		item->setData(Qt::UserRole + 1, text);
		item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
		item->setCheckState(selected.contains(id) ? Qt::Checked : Qt::Unchecked);
	};

	addItem(QString::fromUtf8("Programa (o que está no ar)"), QString::fromUtf8(ID_PROGRAM));

	obs_canvas_t *vertical = obs_get_canvas_by_name(VERTICAL_CANVAS_NAME);
	if (vertical) {
		addItem(QString::fromUtf8("Tela vertical"), QString::fromUtf8(ID_VERTICAL));
		obs_canvas_release(vertical);
	}

	struct obs_frontend_source_list scenes = {};
	obs_frontend_get_scenes(&scenes);
	for (size_t i = 0; i < scenes.sources.num; i++) {
		const char *name = obs_source_get_name(scenes.sources.array[i]);
		if (name && *name) {
			addItem(QString::fromUtf8("Cena: ") + QString::fromUtf8(name), QString::fromUtf8(name));
		}
	}
	obs_frontend_source_list_free(&scenes);

	list->setEnabled(output == nullptr);
	loading = false;
	RefreshSoundList();
}

// Lista "Sons": todas as fontes do OBS que têm som (microfone, desktop, jogo, janela, vídeo...).
void LayersDock::RefreshSoundList()
{
	soundRefreshQueued = false;
	loading = true;
	soundList->clear();
	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			auto dock = static_cast<LayersDock *>(param);
			if (obs_source_get_type(source) != OBS_SOURCE_TYPE_INPUT ||
			    (obs_source_get_output_flags(source) & OBS_SOURCE_AUDIO) == 0) {
				return true;
			}
			const char *name = obs_source_get_name(source);
			if (!name || !*name) {
				return true;
			}
			const QString qname = QString::fromUtf8(name);
			auto item = new QListWidgetItem(qname, dock->soundList);
			item->setData(Qt::UserRole, qname);
			item->setData(Qt::UserRole + 1, qname);
			item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
			item->setCheckState(dock->selectedSounds.contains(qname) ? Qt::Checked : Qt::Unchecked);
			return true;
		},
		this);
	soundList->setEnabled(output == nullptr);
	loading = false;
	UpdateAudioHints();
}

// Mostra ao lado de cada som marcado em qual faixa ele vai sair.
void LayersDock::UpdateAudioHints()
{
	const bool wasLoading = loading;
	loading = true;
	int track = 2;
	for (int i = 0; i < soundList->count(); i++) {
		auto item = soundList->item(i);
		QString text = item->data(Qt::UserRole + 1).toString();
		if (item->checkState() == Qt::Checked) {
			if (track <= MAX_SOUND_TRACKS + 1) {
				text += QString::fromUtf8("  ·  faixa %1").arg(track);
			} else {
				text += QString::fromUtf8("  ·  sem faixa (máx. 5)");
			}
			track++;
		}
		if (item->text() != text) {
			item->setText(text);
		}
	}
	loading = wasLoading;
}

// ---------------------------------------------------------------------------
// Gravação

QString LayersDock::RecordingDirectory() const
{
	config_t *config = obs_frontend_get_profile_config();
	const char *dir = nullptr;
	if (config) {
		const char *mode = config_get_string(config, "Output", "Mode");
		if (mode && astrcmpi(mode, "Advanced") == 0) {
			const char *recType = config_get_string(config, "AdvOut", "RecType");
			if (recType && astrcmpi(recType, "FFmpeg") == 0) {
				dir = config_get_string(config, "AdvOut", "FFFilePath");
			} else {
				dir = config_get_string(config, "AdvOut", "RecFilePath");
			}
		} else {
			dir = config_get_string(config, "SimpleOutput", "FilePath");
		}
	}
	if (dir && *dir) {
		return QString::fromUtf8(dir);
	}
	return QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
}

obs_encoder_t *LayersDock::CreateVideoEncoder(const char *name, video_t *video)
{
	// Prefere o codificador da placa de vídeo; o x264 (processador) é o último recurso.
	static const char *preferred[] = {"obs_nvenc_h264_tex", "jim_nvenc",    "obs_nvenc_h264_soft", "ffmpeg_nvenc",
					  "obs_qsv11_v2",       "obs_qsv11",    "h264_texture_amf",    "obs_x264"};
	const char *chosen = nullptr;
	for (const char *candidate : preferred) {
		const char *id = nullptr;
		for (size_t i = 0; obs_enum_encoder_types(i, &id); i++) {
			if (strcmp(id, candidate) == 0) {
				chosen = candidate;
				break;
			}
		}
		if (chosen) {
			break;
		}
	}
	if (!chosen) {
		return nullptr;
	}

	obs_data_t *settings = obs_data_create();
	obs_data_set_string(settings, "rate_control", "CBR");
	obs_data_set_int(settings, "bitrate", LAYER_BITRATE_KBPS);
	obs_data_set_int(settings, "keyint_sec", 2);
	obs_encoder_t *enc = obs_video_encoder_create(chosen, name, settings, nullptr);
	obs_data_release(settings);
	if (enc) {
		obs_encoder_set_video(enc, video);
		blog(LOG_INFO, "[Calamity OBS] camada '%s' usando o codificador %s", name, chosen);
	}
	return enc;
}

bool LayersDock::Start()
{
	if (selected.isEmpty()) {
		QMessageBox::information(this, QString::fromUtf8("Calamity Camadas"),
					 QString::fromUtf8("Marque pelo menos uma camada para gravar."));
		return false;
	}
	if (selected.size() > MAX_LAYERS) {
		QMessageBox::information(this, QString::fromUtf8("Calamity Camadas"),
					 QString::fromUtf8("O OBS grava no máximo %1 camadas por arquivo. Desmarque algumas.")
						 .arg(MAX_LAYERS));
		return false;
	}

	audioTrackNames.clear();
	struct obs_video_info ovi = {};
	if (!obs_get_video_info(&ovi)) {
		return false;
	}

	std::vector<obs_encoder_t *> encoders;
	int index = 0;
	// Respeita a ordem da lista: a primeira camada marcada vira a faixa 1.
	for (int row = 0; row < list->count(); row++) {
		auto item = list->item(row);
		if (item->checkState() != Qt::Checked) {
			continue;
		}
		const QString id = item->data(Qt::UserRole).toString();
		video_t *video = nullptr;
		QString encName = QString::fromUtf8("Calamity Camada %1").arg(index + 1);

		if (id == QString::fromUtf8(ID_PROGRAM)) {
			video = obs_get_video();
		} else if (id == QString::fromUtf8(ID_VERTICAL)) {
			obs_canvas_t *canvas = obs_get_canvas_by_name(VERTICAL_CANVAS_NAME);
			if (canvas) {
				video = obs_canvas_get_video(canvas);
				obs_canvas_release(canvas);
			}
		} else {
			obs_source_t *scene = obs_get_source_by_name(id.toUtf8().constData());
			if (!scene) {
				blog(LOG_WARNING, "[Calamity OBS] cena '%s' não encontrada, camada ignorada", id.toUtf8().constData());
				continue;
			}
			obs_view_t *view = obs_view_create();
			obs_view_set_source(view, 0, scene);
			video = obs_view_add2(view, &ovi);
			if (!video) {
				obs_view_set_source(view, 0, nullptr);
				obs_view_destroy(view);
				obs_source_release(scene);
				continue;
			}
			views.push_back(view);
			viewSources.push_back(scene);
		}

		if (!video) {
			continue;
		}
		obs_encoder_t *enc = CreateVideoEncoder(encName.toUtf8().constData(), video);
		if (!enc) {
			continue;
		}
		encoders.push_back(enc);
		index++;
	}

	if (encoders.empty()) {
		Cleanup();
		QMessageBox::warning(this, QString::fromUtf8("Calamity Camadas"),
				     QString::fromUtf8("Nenhuma camada pôde ser preparada. Veja o log do OBS."));
		return false;
	}

	obs_data_t *aacSettings = obs_data_create();
	obs_data_set_int(aacSettings, "bitrate", 192);
	obs_encoder_t *audio = obs_audio_encoder_create("ffmpeg_aac", "Calamity Camadas Audio", aacSettings, 0, nullptr);
	obs_data_release(aacSettings);
	if (audio) {
		obs_encoder_set_audio(audio, obs_get_audio());
	}

	// Sons separados: uma faixa (2 a 6) por som marcado, vinda da nossa mesa de som.
	std::vector<obs_source_t *> sounds;
	for (int row = 0; row < soundList->count() && (int)sounds.size() < MAX_SOUND_TRACKS; row++) {
		auto item = soundList->item(row);
		if (item->checkState() != Qt::Checked) {
			continue;
		}
		const QString name = item->data(Qt::UserRole).toString();
		obs_source_t *src = obs_get_source_by_name(name.toUtf8().constData());
		if (!src) {
			blog(LOG_WARNING, "[Calamity OBS] som '%s' não encontrado, faixa ignorada", name.toUtf8().constData());
			continue;
		}
		sounds.push_back(src);
		audioTrackNames << name;
	}
	std::vector<obs_encoder_t *> sceneAudioEncoders;
	const bool soundsStarted = !sounds.empty() && StartSceneAudio(sounds);
	for (auto src : sounds) {
		obs_source_release(src);
	}
	if (soundsStarted) {
		for (size_t i = 0; i < (size_t)audioTrackNames.size(); i++) {
			obs_data_t *s = obs_data_create();
			obs_data_set_int(s, "bitrate", 192);
			QString name = QString::fromUtf8("Calamity Camadas Som %1").arg((int)i + 2);
			obs_encoder_t *enc = obs_audio_encoder_create("ffmpeg_aac", name.toUtf8().constData(), s, i, nullptr);
			obs_data_release(s);
			if (enc) {
				obs_encoder_set_audio(enc, audioCapture->audio);
				sceneAudioEncoders.push_back(enc);
			}
		}
	} else {
		audioTrackNames.clear();
	}

	const QString dir = RecordingDirectory();
	QDir().mkpath(dir);
	char *filename = os_generate_formatted_filename("mp4", true, "%CCYY-%MM-%DD %hh-%mm-%ss Camadas");
	currentFile = QDir(dir).filePath(QString::fromUtf8(filename));
	bfree(filename);

	obs_data_t *outSettings = obs_data_create();
	obs_data_set_string(outSettings, "path", QDir::toNativeSeparators(currentFile).toUtf8().constData());
	output = obs_output_create("mp4_output", "Calamity Camadas", outSettings, nullptr);
	obs_data_release(outSettings);

	if (!output) {
		for (auto enc : encoders) {
			obs_encoder_release(enc);
		}
		obs_encoder_release(audio);
		for (auto enc : sceneAudioEncoders) {
			obs_encoder_release(enc);
		}
		Cleanup();
		return false;
	}

	for (size_t i = 0; i < encoders.size(); i++) {
		obs_output_set_video_encoder2(output, encoders[i], i);
		obs_encoder_release(encoders[i]);
	}
	if (audio) {
		obs_output_set_audio_encoder(output, audio, 0);
		obs_encoder_release(audio);
	}
	for (size_t i = 0; i < sceneAudioEncoders.size(); i++) {
		obs_output_set_audio_encoder(output, sceneAudioEncoders[i], i + 1);
		obs_encoder_release(sceneAudioEncoders[i]);
	}

	signal_handler_connect(obs_output_get_signal_handler(output), "stop", OutputStopSignal, this);

	if (!obs_output_start(output)) {
		const char *err = obs_output_get_last_error(output);
		QString message = QString::fromUtf8("Não foi possível começar a gravação das camadas.");
		if (err && *err) {
			message += QString::fromUtf8("\n\n") + QString::fromUtf8(err);
		}
		signal_handler_disconnect(obs_output_get_signal_handler(output), "stop", OutputStopSignal, this);
		Cleanup();
		QMessageBox::warning(this, QString::fromUtf8("Calamity Camadas"), message);
		return false;
	}

	blog(LOG_INFO, "[Calamity OBS] gravando %d camada(s) em %s", (int)encoders.size(), currentFile.toUtf8().constData());
	recordingTime.start();
	tickTimer.start();
	list->setEnabled(false);
	soundList->setEnabled(false);
	statusLabel->setText(QString::fromUtf8("Gravando %1 camada(s)…").arg((int)encoders.size()) + AudioSummary(audioTrackNames));
	return true;
}

void LayersDock::Stop()
{
	if (output) {
		recordButton->setEnabled(false);
		statusLabel->setText(QString::fromUtf8("Finalizando o arquivo…"));
		obs_output_stop(output);
	}
}

void LayersDock::OutputStopSignal(void *data, calldata_t *cd)
{
	auto dock = static_cast<LayersDock *>(data);
	const int code = (int)calldata_int(cd, "code");
	auto out = static_cast<obs_output_t *>(calldata_ptr(cd, "output"));
	const char *err = out ? obs_output_get_last_error(out) : nullptr;
	const QString error = err ? QString::fromUtf8(err) : QString();
	QMetaObject::invokeMethod(dock, "OutputStopped", Qt::QueuedConnection, Q_ARG(int, code), Q_ARG(QString, error));
}

void LayersDock::OutputStopped(int code, QString error)
{
	if (output) {
		signal_handler_disconnect(obs_output_get_signal_handler(output), "stop", OutputStopSignal, this);
	}
	Cleanup();
	tickTimer.stop();
	recordButton->setEnabled(true);
	recordButton->setChecked(false);
	recordButton->setText(QString::fromUtf8("Gravar camadas"));
	list->setEnabled(true);
	soundList->setEnabled(true);

	if (code == OBS_OUTPUT_SUCCESS) {
		statusLabel->setText(QString::fromUtf8("Salvo em: ") + QDir::toNativeSeparators(currentFile) +
				     AudioSummary(audioTrackNames));
	} else {
		QString message = QString::fromUtf8("A gravação das camadas parou com erro (código %1).").arg(code);
		if (!error.isEmpty()) {
			message += QString::fromUtf8("\n\n") + error;
		}
		statusLabel->setText(message);
		QMessageBox::warning(this, QString::fromUtf8("Calamity Camadas"), message);
	}
}

void LayersDock::Cleanup()
{
	// Primeiro solta a saída (e com ela os codificadores); depois desmonta as vistas que eles liam.
	if (output) {
		obs_output_release(output);
		output = nullptr;
	}
	StopSceneAudio();
	for (auto view : views) {
		obs_view_remove(view);
		obs_view_set_source(view, 0, nullptr);
		obs_view_destroy(view);
	}
	views.clear();
	for (auto source : viewSources) {
		obs_source_release(source);
	}
	viewSources.clear();
}

void LayersDock::RecordClicked()
{
	if (output) {
		recordButton->setChecked(true);
		Stop();
		return;
	}
	SaveSelection();
	if (Start()) {
		recordButton->setChecked(true);
		recordButton->setText(QString::fromUtf8("Parar camadas 00:00"));
	} else {
		recordButton->setChecked(false);
	}
}

void LayersDock::Tick()
{
	if (output && obs_output_active(output)) {
		recordButton->setText(QString::fromUtf8("Parar camadas ") + FormatElapsed(recordingTime.elapsed()));
	}
}

// ---------------------------------------------------------------------------
// Som próprio das cenas

bool LayersDock::StartSceneAudio(const std::vector<obs_source_t *> &scenes)
{
	struct obs_audio_info oai = {};
	if (!obs_get_audio_info(&oai)) {
		return false;
	}

	auto cap = std::make_shared<LayerAudioCapture>();
	cap->channels = get_audio_channels(oai.speakers);
	cap->sampleRate = oai.samples_per_sec;
	cap->layers = scenes.size();
	cap->stats.resize(scenes.size());
	for (auto scene : scenes) {
		cap->scenes.push_back(obs_source_get_weak_source(scene));
		cap->names.push_back(obs_source_get_name(scene) ? obs_source_get_name(scene) : "");
	}

	struct audio_output_info aoi = {};
	aoi.name = "Calamity Camadas (som das cenas)";
	aoi.samples_per_sec = oai.samples_per_sec;
	aoi.format = AUDIO_FORMAT_FLOAT_PLANAR;
	aoi.speakers = oai.speakers;
	aoi.input_callback = layers_audio_input;
	aoi.input_param = cap.get();
	if (audio_output_open(&cap->audio, &aoi) != AUDIO_OUTPUT_SUCCESS) {
		blog(LOG_WARNING, "[Calamity OBS] não foi possível abrir a mesa de som das camadas");
		for (auto w : cap->scenes)
			obs_weak_source_release(w);
		return false;
	}
	audioCapture = cap;

	// Liga as cenas (como se estivessem no ar) para as fontes delas produzirem som:
	// vídeos tocam, captura de jogo engata. Não coloca nada na mesa de som do OBS.
	for (auto scene : scenes) {
		obs_source_inc_active(scene);
		audioActiveScenes.push_back(obs_source_get_ref(scene));
	}

	audio_t *main = obs_get_audio();
	for (size_t mix = 1; mix < MAX_AUDIO_MIXES; mix++) {
		if (audio_output_connect(main, mix, nullptr, main_audio_noop, cap.get()))
			cap->extraMixesConnected |= (1u << mix);
	}
	cap->mainConnected = audio_output_connect(main, 0, nullptr, main_audio_tick, cap.get());
	if (!cap->mainConnected) {
		blog(LOG_WARNING, "[Calamity OBS] não foi possível ligar o som das cenas à mesa do OBS");
		StopSceneAudio();
		return false;
	}
	return true;
}

void LayersDock::StopSceneAudio()
{
	// Ordem: desliga do tique do OBS e só então fecha a nossa mesa.
	if (audioCapture) {
		audio_t *main = obs_get_audio();
		if (audioCapture->mainConnected) {
			audio_output_disconnect(main, 0, main_audio_tick, audioCapture.get());
			audioCapture->mainConnected = false;
		}
		for (size_t mix = 1; mix < MAX_AUDIO_MIXES; mix++) {
			if (audioCapture->extraMixesConnected & (1u << mix))
				audio_output_disconnect(main, mix, main_audio_noop, audioCapture.get());
		}
		audioCapture->extraMixesConnected = 0;
		if (audioCapture->audio) {
			audio_output_close(audioCapture->audio);
			audioCapture->audio = nullptr;
		}
		for (auto w : audioCapture->scenes)
			obs_weak_source_release(w);
		audioCapture->scenes.clear();
		audioCapture.reset();
	}
	for (auto scene : audioActiveScenes) {
		obs_source_dec_active(scene);
		obs_source_release(scene);
	}
	audioActiveScenes.clear();
}
