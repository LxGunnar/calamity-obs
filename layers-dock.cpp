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

// O arquivo aceita 6 faixas de som: a 1 é o som do ar, sobram 5 para as cenas.
static const int MAX_SCENE_AUDIO = 5;
static const char *AUDIO_TAP_ID = "calamity_layer_audio_tap";

// ---------------------------------------------------------------------------
// Som próprio de cada cena
//
// O OBS só escuta o que está no ar. Para ouvir uma cena que não está no ar, cada cena
// ganha um "escutador" invisível plugado numa entrada livre da mesa de som do OBS
// (o mesmo truque que a tela vertical usa). O escutador faz o OBS calcular o som daquela
// cena, copia esse som e devolve silêncio para a mesa: nada vai para a transmissão.
// A cópia segue numa fila até uma "mesa de som" só nossa, de onde sai uma faixa por cena.

struct LayerAudioCapture {
	std::mutex mutex;
	size_t channels = 2;
	uint32_t sampleRate = 48000;
	size_t layers = 0;

	// Som da cena no tique atual (escrito pelo escutador, lido no fim do tique).
	struct Pending {
		uint64_t ts = 0;
		bool has = false;
		std::vector<float> data; // channels * AUDIO_OUTPUT_FRAMES
	};
	std::vector<Pending> pending;

	// Diagnóstico: o que aconteceu com o som de cada cena (vai para o log do OBS a cada ~5 s).
	struct Stats {
		uint64_t calls = 0, noMix0 = 0, noScene = 0, pending = 0, tsZero = 0, captured = 0;
		uint64_t used = 0, early = 0, late = 0;
		int64_t lastDeltaUs = 0;
		float peak = 0.0f;
	};
	std::vector<Stats> stats;
	std::vector<std::string> names;
	uint64_t ticks = 0;

	// Um bloco por tique, com o som de todas as cenas, já com o horário certo.
	struct Chunk {
		uint64_t ts = 0;
		std::vector<float> data; // layers * channels * AUDIO_OUTPUT_FRAMES
	};
	std::deque<Chunk> queue;

	audio_t *audio = nullptr;
	bool mainConnected = false;
};

struct AudioTapData {
	obs_source_t *self = nullptr;
	obs_weak_source_t *scene = nullptr;
	std::shared_ptr<LayerAudioCapture> capture;
	size_t index = 0;
};

static const char *audio_tap_get_name(void *)
{
	return "Calamity Camadas (som da cena)";
}

static void *audio_tap_create(obs_data_t *, obs_source_t *source)
{
	auto tap = new AudioTapData();
	tap->self = source;
	return tap;
}

static void audio_tap_destroy(void *data)
{
	auto tap = static_cast<AudioTapData *>(data);
	obs_weak_source_release(tap->scene);
	delete tap;
}

static bool audio_tap_render(void *data, uint64_t *ts_out, struct obs_source_audio_mix *, uint32_t mixers, size_t channels,
			     size_t)
{
	UNUSED_PARAMETER(ts_out);
	auto tap = static_cast<AudioTapData *>(data);
	if (!tap->capture || !tap->scene) {
		return false;
	}
	{
		std::lock_guard<std::mutex> lock(tap->capture->mutex);
		if (tap->index < tap->capture->stats.size()) {
			auto &st = tap->capture->stats[tap->index];
			st.calls++;
			if ((mixers & 1) == 0)
				st.noMix0++;
		}
	}
	if ((mixers & 1) == 0) {
		return false;
	}
	obs_source_t *scene = obs_weak_source_get_source(tap->scene);
	if (!scene) {
		std::lock_guard<std::mutex> lock(tap->capture->mutex);
		if (tap->index < tap->capture->stats.size())
			tap->capture->stats[tap->index].noScene++;
		return false;
	}
	const uint64_t ts = obs_source_get_audio_timestamp(scene);
	const bool scenePending = obs_source_audio_pending(scene);
	if (!ts || scenePending) {
		std::lock_guard<std::mutex> lock(tap->capture->mutex);
		if (tap->index < tap->capture->stats.size()) {
			if (scenePending)
				tap->capture->stats[tap->index].pending++;
			else
				tap->capture->stats[tap->index].tsZero++;
		}
	}
	if (ts && !scenePending) {
		struct obs_source_audio_mix mix = {};
		obs_source_get_audio_mix(scene, &mix);
		auto &cap = *tap->capture;
		std::lock_guard<std::mutex> lock(cap.mutex);
		if (tap->index < cap.pending.size()) {
			auto &p = cap.pending[tap->index];
			const size_t ch = std::min(channels, cap.channels);
			for (size_t c = 0; c < ch; c++) {
				if (mix.output[0].data[c]) {
					memcpy(p.data.data() + c * AUDIO_OUTPUT_FRAMES, mix.output[0].data[c],
					       sizeof(float) * AUDIO_OUTPUT_FRAMES);
				}
			}
			p.ts = ts;
			p.has = true;
			if (tap->index < cap.stats.size())
				cap.stats[tap->index].captured++;
		}
	}
	obs_source_release(scene);
	// Sempre "sem som" para a mesa do OBS: a cena não vaza para a transmissão.
	return false;
}

static void audio_tap_enum_sources(void *data, obs_source_enum_proc_t enum_callback, void *param)
{
	auto tap = static_cast<AudioTapData *>(data);
	if (!tap->scene) {
		return;
	}
	obs_source_t *scene = obs_weak_source_get_source(tap->scene);
	if (!scene) {
		return;
	}
	enum_callback(tap->self, scene, param);
	obs_source_release(scene);
}

void calamity_layers_register_sources()
{
	struct obs_source_info info = {};
	info.id = AUDIO_TAP_ID;
	info.type = OBS_SOURCE_TYPE_SCENE;
	info.output_flags = OBS_SOURCE_COMPOSITE | OBS_SOURCE_CAP_DISABLED;
	info.get_name = audio_tap_get_name;
	info.create = audio_tap_create;
	info.destroy = audio_tap_destroy;
	info.audio_render = audio_tap_render;
	info.enum_active_sources = audio_tap_enum_sources;
	info.enum_all_sources = audio_tap_enum_sources;
	obs_register_source(&info);
}

// Fim de cada tique da mesa do OBS: junta o som de cada cena com o horário do tique.
static void main_audio_tick(void *param, size_t, struct audio_data *data)
{
	auto cap = static_cast<LayerAudioCapture *>(param);
	const uint64_t tick = data->timestamp;
	std::lock_guard<std::mutex> lock(cap->mutex);

	LayerAudioCapture::Chunk chunk;
	chunk.ts = tick;
	chunk.data.assign(cap->layers * cap->channels * AUDIO_OUTPUT_FRAMES, 0.0f);
	for (size_t i = 0; i < cap->layers; i++) {
		auto &p = cap->pending[i];
		auto &st = cap->stats[i];
		if (!p.has) {
			continue;
		}
		p.has = false;
		st.lastDeltaUs = ((int64_t)p.ts - (int64_t)tick) / 1000;
		if (p.ts < tick) {
			st.early++;
			continue;
		}
		// Mesma regra da mesa do OBS: se a cena começa um pouco depois do tique, desloca.
		const size_t start = (size_t)util_mul_div64(p.ts - tick, cap->sampleRate, 1000000000ULL);
		if (start >= AUDIO_OUTPUT_FRAMES) {
			st.late++;
			continue;
		}
		st.used++;
		for (size_t k = 0; k < cap->channels * AUDIO_OUTPUT_FRAMES; k++) {
			const float v = std::fabs(p.data[k]);
			if (v > st.peak)
				st.peak = v;
		}
		for (size_t c = 0; c < cap->channels; c++) {
			float *dst = chunk.data.data() + (i * cap->channels + c) * AUDIO_OUTPUT_FRAMES + start;
			const float *src = p.data.data() + c * AUDIO_OUTPUT_FRAMES;
			memcpy(dst, src, sizeof(float) * (AUDIO_OUTPUT_FRAMES - start));
		}
	}
	cap->queue.push_back(std::move(chunk));

	if (++cap->ticks % 250 == 0) {
		for (size_t i = 0; i < cap->layers; i++) {
			auto &st = cap->stats[i];
			blog(LOG_INFO,
			     "[Calamity OBS] som da cena '%s': chamadas=%llu sem_mix1=%llu sem_cena=%llu pendente=%llu "
			     "sem_horario=%llu capturado=%llu usado=%llu adiantado=%llu atrasado=%llu "
			     "ultima_diferenca=%lldus pico=%.4f fila=%zu",
			     i < cap->names.size() ? cap->names[i].c_str() : "?", (unsigned long long)st.calls,
			     (unsigned long long)st.noMix0, (unsigned long long)st.noScene, (unsigned long long)st.pending,
			     (unsigned long long)st.tsZero, (unsigned long long)st.captured, (unsigned long long)st.used,
			     (unsigned long long)st.early, (unsigned long long)st.late, (long long)st.lastDeltaUs,
			     st.peak, cap->queue.size());
			st = LayerAudioCapture::Stats();
		}
	}
	// Segurança: se a nossa mesa parar de puxar, não deixa a fila crescer sem fim (~5 s).
	while (cap->queue.size() > 250) {
		cap->queue.pop_front();
	}
}

// A nossa mesa de som pede um bloco: cada cena sai numa "mix" própria (0 a 4).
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

	auto hint = new QLabel(QString::fromUtf8("Marque as camadas. Cada uma vira uma faixa de vídeo no mesmo arquivo. "
						 "Som: faixa 1 = o que está no ar; as 5 primeiras cenas ganham faixa própria."),
			       this);
	hint->setWordWrap(true);
	layout->addWidget(hint);

	list = new QListWidget(this);
	layout->addWidget(list, 1);
	connect(list, &QListWidget::itemChanged, this, [this](QListWidgetItem *) {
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
	RefreshList();
}

LayersDock::~LayersDock()
{
	obs_frontend_remove_event_callback(OnFrontendEvent, this);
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
	UpdateAudioHints();
}

// Mostra ao lado de cada cena marcada em qual faixa de som ela vai sair.
void LayersDock::UpdateAudioHints()
{
	const bool wasLoading = loading;
	loading = true;
	int track = 2;
	for (int i = 0; i < list->count(); i++) {
		auto item = list->item(i);
		const QString id = item->data(Qt::UserRole).toString();
		QString text = item->data(Qt::UserRole + 1).toString();
		if (id == QString::fromUtf8(ID_PROGRAM)) {
			text += QString::fromUtf8("  ·  som na faixa 1");
		} else if (id != QString::fromUtf8(ID_VERTICAL) && item->checkState() == Qt::Checked) {
			if (track <= MAX_SCENE_AUDIO + 1) {
				text += QString::fromUtf8("  ·  som na faixa %1").arg(track);
			} else {
				text += QString::fromUtf8("  ·  sem som próprio (máx. 5)");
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
	std::vector<obs_source_t *> audioScenes; // cenas que ganham faixa de som própria (sem referência extra)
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
			if ((int)audioScenes.size() < MAX_SCENE_AUDIO) {
				audioScenes.push_back(scene);
				audioTrackNames << id;
			}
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

	// Som próprio das cenas: uma faixa (2 a 6) por cena, vinda da nossa mesa de som.
	std::vector<obs_encoder_t *> sceneAudioEncoders;
	if (!audioScenes.empty() && StartSceneAudio(audioScenes)) {
		for (size_t i = 0; i < audioScenes.size(); i++) {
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
	cap->pending.resize(scenes.size());
	cap->stats.resize(scenes.size());
	for (auto scene : scenes) {
		cap->names.push_back(obs_source_get_name(scene) ? obs_source_get_name(scene) : "");
	}
	for (auto &p : cap->pending) {
		p.data.assign(cap->channels * AUDIO_OUTPUT_FRAMES, 0.0f);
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
		return false;
	}
	audioCapture = cap;

	// Um escutador por cena, cada um numa entrada livre da mesa do OBS (de cima para baixo,
	// como a tela vertical faz; as primeiras entradas são do OBS).
	for (size_t i = 0; i < scenes.size(); i++) {
		obs_source_t *tap = obs_source_create_private(AUDIO_TAP_ID, "Calamity Camadas (som da cena)", nullptr);
		auto data = tap ? static_cast<AudioTapData *>(obs_obj_get_data(tap)) : nullptr;
		if (!data) {
			blog(LOG_WARNING, "[Calamity OBS] não foi possível criar o escutador da cena '%s'",
			     obs_source_get_name(scenes[i]));
			obs_source_release(tap);
			continue;
		}
		data->scene = obs_source_get_weak_source(scenes[i]);
		data->capture = cap;
		data->index = i;

		uint32_t channel = 0;
		for (uint32_t ch = MAX_CHANNELS - 1; ch > 7; ch--) {
			obs_source_t *s = obs_get_output_source(ch);
			if (!s) {
				channel = ch;
				break;
			}
			obs_source_release(s);
		}
		if (!channel) {
			blog(LOG_WARNING, "[Calamity OBS] sem entrada livre na mesa do OBS para o som da cena");
			obs_source_release(tap);
			continue;
		}
		obs_set_output_source(channel, tap);
		blog(LOG_INFO, "[Calamity OBS] escutador da cena '%s' na entrada %u (ativo=%d)", obs_source_get_name(scenes[i]),
		     channel, obs_source_active(tap) ? 1 : 0);
		audioTaps.push_back(tap);
		audioTapChannels.push_back(channel);
	}

	cap->mainConnected = audio_output_connect(obs_get_audio(), 0, nullptr, main_audio_tick, cap.get());
	if (!cap->mainConnected) {
		blog(LOG_WARNING, "[Calamity OBS] não foi possível ligar o som das cenas à mesa do OBS");
		StopSceneAudio();
		return false;
	}
	return true;
}

void LayersDock::StopSceneAudio()
{
	// Ordem: tira os escutadores da mesa, desliga do tique do OBS e só então fecha a nossa mesa.
	for (size_t i = 0; i < audioTaps.size(); i++) {
		obs_source_t *s = obs_get_output_source(audioTapChannels[i]);
		if (s == audioTaps[i]) {
			obs_set_output_source(audioTapChannels[i], nullptr);
		}
		obs_source_release(s);
		obs_source_release(audioTaps[i]);
	}
	audioTaps.clear();
	audioTapChannels.clear();

	if (audioCapture) {
		if (audioCapture->mainConnected) {
			audio_output_disconnect(obs_get_audio(), 0, main_audio_tick, audioCapture.get());
			audioCapture->mainConnected = false;
		}
		if (audioCapture->audio) {
			audio_output_close(audioCapture->audio);
			audioCapture->audio = nullptr;
		}
		audioCapture.reset();
	}
}
