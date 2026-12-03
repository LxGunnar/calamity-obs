#include "layers-dock.hpp"

#include <QDir>
#include <QMessageBox>
#include <QStandardPaths>
#include <QVBoxLayout>

#include <obs-module.h>
#include <util/config-file.h>
#include <util/dstr.h>
#include <util/platform.h>

// Ids especiais da lista (as demais linhas são nomes de cena).
static const char *ID_PROGRAM = "__programa__";
static const char *ID_VERTICAL = "__vertical__";
static const char *VERTICAL_CANVAS_NAME = "Calamity Vertical";

// O OBS aceita no máximo 10 faixas de vídeo por arquivo (MAX_OUTPUT_VIDEO_ENCODERS).
static const int MAX_LAYERS = 10;
static const int LAYER_BITRATE_KBPS = 15000;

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

LayersDock::LayersDock(QWidget *parent) : QFrame(parent)
{
	auto layout = new QVBoxLayout(this);
	layout->setContentsMargins(8, 8, 8, 8);
	layout->setSpacing(6);

	auto hint = new QLabel(QString::fromUtf8("Marque as camadas. Cada uma vira uma faixa de vídeo no mesmo arquivo."), this);
	hint->setWordWrap(true);
	layout->addWidget(hint);

	list = new QListWidget(this);
	layout->addWidget(list, 1);
	connect(list, &QListWidget::itemChanged, this, [this](QListWidgetItem *) {
		if (!loading) {
			SaveSelection();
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
	statusLabel->setText(QString::fromUtf8("Gravando %1 camada(s)…").arg((int)encoders.size()));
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
		statusLabel->setText(QString::fromUtf8("Salvo em: ") + QDir::toNativeSeparators(currentFile));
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
