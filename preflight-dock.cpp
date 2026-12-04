#include "preflight-dock.hpp"

#include <QAbstractButton>
#include <QMessageBox>
#include <QStringList>
#include <QVBoxLayout>

#include <obs-module.h>
#include <util/config-file.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <string>

// ---------------------------------------------------------------------------
// Ajustes

// Quanto tempo o painel escuta os microfones e as vozes.
static const int LISTEN_SECONDS = 5;
// Volume (no mixer do OBS) abaixo do qual a voz ou o jogo está "muito baixo".
static const float LOW_VOLUME = 0.25f;
// Pico mínimo para contar como "ouvi alguma coisa" (cerca de -50 dB).
static const float SIGNAL_PEAK = 0.003f;
// Proteção contra cenas dentro de cenas em círculo.
static const int MAX_DEPTH = 16;

enum class Level { Bad = 0, Warn = 1, Ok = 2, Info = 3 };

struct Finding {
	Level level;
	int order; // agrupa por assunto dentro do mesmo nível
	QString text;
};

static QString U(const char *text)
{
	return QString::fromUtf8(text);
}

static QString Name(obs_source_t *source)
{
	return U("“") + QString::fromUtf8(obs_source_get_name(source)) + U("”");
}

static QString Percent(float volume)
{
	return QString::number((int)std::lround(volume * 100.0f)) + U("%");
}

static bool ContainsNoCase(const char *haystack, const char *needle)
{
	if (!haystack || !needle)
		return false;
	return QString::fromUtf8(haystack).contains(QString::fromUtf8(needle), Qt::CaseInsensitive);
}

// ---------------------------------------------------------------------------
// Que tipo de fonte é

static bool IsContainer(obs_source_t *source)
{
	return obs_group_or_scene_from_source(source) != nullptr;
}

static std::string SettingString(obs_source_t *source, const char *key)
{
	obs_data_t *settings = obs_source_get_settings(source);
	const char *value = settings ? obs_data_get_string(settings, key) : "";
	std::string result = value ? value : "";
	obs_data_release(settings);
	return result;
}

static bool SettingBool(obs_source_t *source, const char *key)
{
	obs_data_t *settings = obs_source_get_settings(source);
	const bool value = settings ? obs_data_get_bool(settings, key) : false;
	obs_data_release(settings);
	return value;
}

static bool IsId(obs_source_t *source, const char *id)
{
	const char *sid = obs_source_get_unversioned_id(source);
	return sid && strcmp(sid, id) == 0;
}

static bool IsMicrophone(obs_source_t *source)
{
	return IsId(source, "wasapi_input_capture");
}

static bool IsCamera(obs_source_t *source)
{
	return IsId(source, "dshow_input");
}

static bool IsVdoNinja(obs_source_t *source)
{
	return IsId(source, "browser_source") && ContainsNoCase(SettingString(source, "url").c_str(), "vdo.ninja");
}

static bool TargetsGame(obs_source_t *source)
{
	return ContainsNoCase(SettingString(source, "window").c_str(), "HeroesOfTheStorm");
}

// Captura de imagem do jogo (janela ou jogo).
static bool IsGameCapture(obs_source_t *source)
{
	return (IsId(source, "window_capture") || IsId(source, "game_capture")) && TargetsGame(source);
}

// Fonte que leva o som do jogo para o OBS.
static bool IsGameSound(obs_source_t *source)
{
	if (IsId(source, "wasapi_process_output_capture"))
		return TargetsGame(source);
	return IsGameCapture(source) && SettingBool(source, "capture_audio");
}

// A fonte põe som no OBS? (o navegador só põe se "Controlar áudio pelo OBS" estiver marcado)
static bool ProducesAudio(obs_source_t *source)
{
	if (IsContainer(source))
		return false;
	if (!(obs_source_get_output_flags(source) & OBS_SOURCE_AUDIO))
		return false;
	if (IsId(source, "browser_source"))
		return SettingBool(source, "reroute_audio");
	if (IsId(source, "window_capture") || IsId(source, "game_capture"))
		return SettingBool(source, "capture_audio");
	return true;
}

// O aparelho escolhido na fonte existe neste PC? 1 = sim, 0 = não, -1 = não deu para saber.
static int DeviceExists(obs_source_t *source, const char *property)
{
	const std::string chosen = SettingString(source, property);
	if (chosen.empty() || chosen == "default")
		return 1;

	obs_properties_t *props = obs_source_properties(source);
	if (!props)
		return -1;
	int result = -1;
	obs_property_t *list = obs_properties_get(props, property);
	if (list && obs_property_get_type(list) == OBS_PROPERTY_LIST) {
		result = 0;
		const size_t count = obs_property_list_item_count(list);
		for (size_t i = 0; i < count; i++) {
			const char *value = obs_property_list_item_string(list, i);
			if (value && chosen == value && !obs_property_list_item_disabled(list, i)) {
				result = 1;
				break;
			}
		}
	}
	obs_properties_destroy(props);
	return result;
}

// ---------------------------------------------------------------------------
// Percorrer as cenas

struct SceneWalk {
	std::set<obs_source_t *> visible;     // fontes visíveis em pelo menos uma cena
	std::map<obs_source_t *, int> counts; // quantas vezes cada fonte entra na cena atual (só caminhos visíveis)
};

struct WalkContext {
	SceneWalk *walk;
	bool visiblePath;
	int depth;
};

static void Walk(obs_source_t *container, bool visiblePath, int depth, SceneWalk &walk);

static bool WalkItem(obs_scene_t *, obs_sceneitem_t *item, void *param)
{
	auto ctx = static_cast<WalkContext *>(param);
	obs_source_t *source = obs_sceneitem_get_source(item);
	if (!source)
		return true;
	const bool visible = ctx->visiblePath && obs_sceneitem_visible(item);
	if (visible) {
		ctx->walk->visible.insert(source);
		ctx->walk->counts[source]++;
	}
	if (IsContainer(source))
		Walk(source, visible, ctx->depth + 1, *ctx->walk);
	return true;
}

static void Walk(obs_source_t *container, bool visiblePath, int depth, SceneWalk &walk)
{
	if (depth > MAX_DEPTH)
		return;
	obs_scene_t *scene = obs_group_or_scene_from_source(container);
	if (!scene)
		return;
	WalkContext ctx{&walk, visiblePath, depth};
	obs_scene_enum_items(scene, WalkItem, &ctx);
}

// A cena (ou fonte) tem algum som visível dentro dela?
static bool HasAudioInside(obs_source_t *source, int depth);

struct AudioInsideContext {
	bool found = false;
	int depth = 0;
};

static bool AudioInsideItem(obs_scene_t *, obs_sceneitem_t *item, void *param)
{
	auto ctx = static_cast<AudioInsideContext *>(param);
	if (!obs_sceneitem_visible(item))
		return true;
	if (HasAudioInside(obs_sceneitem_get_source(item), ctx->depth + 1)) {
		ctx->found = true;
		return false;
	}
	return true;
}

static bool HasAudioInside(obs_source_t *source, int depth)
{
	if (!source || depth > MAX_DEPTH)
		return false;
	if (!IsContainer(source))
		return ProducesAudio(source);
	AudioInsideContext ctx;
	ctx.depth = depth;
	obs_scene_enum_items(obs_group_or_scene_from_source(source), AudioInsideItem, &ctx);
	return ctx.found;
}

// Procura o que entra duas vezes. Para no primeiro nível repetido (ex.: a cena "Junção Áudios"
// inteira), em vez de listar cada som de dentro dela.
struct DuplicateContext {
	const std::map<obs_source_t *, int> *counts;
	std::vector<std::pair<obs_source_t *, int>> *found;
	std::set<obs_source_t *> *reported;
	int depth;
};

static bool DuplicateItem(obs_scene_t *, obs_sceneitem_t *item, void *param)
{
	auto ctx = static_cast<DuplicateContext *>(param);
	if (!obs_sceneitem_visible(item))
		return true;
	obs_source_t *source = obs_sceneitem_get_source(item);
	if (!source)
		return true;
	auto it = ctx->counts->find(source);
	const int count = it == ctx->counts->end() ? 0 : it->second;
	if (count >= 2 && HasAudioInside(source, 0)) {
		if (ctx->reported->insert(source).second)
			ctx->found->push_back({source, count});
		return true;
	}
	if (IsContainer(source) && ctx->depth < MAX_DEPTH) {
		DuplicateContext inner = *ctx;
		inner.depth++;
		obs_scene_enum_items(obs_group_or_scene_from_source(source), DuplicateItem, &inner);
	}
	return true;
}

// ---------------------------------------------------------------------------
// Ouvido: lê o pico do som de cada fonte enquanto escuta

static void ProbeAudio(void *param, obs_source_t *, const struct audio_data *audio, bool)
{
	auto probe = static_cast<PreflightDock::Probe *>(param);
	if (!audio || !audio->frames)
		return;
	const size_t channels = probe->channels;
	float peak = probe->peak.load(std::memory_order_relaxed);
	for (size_t ch = 0; ch < channels; ch++) {
		const float *samples = reinterpret_cast<const float *>(audio->data[ch]);
		if (!samples)
			continue;
		for (uint32_t i = 0; i < audio->frames; i++) {
			const float value = std::fabs(samples[i]);
			if (value > peak)
				peak = value;
		}
	}
	probe->peak.store(peak, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Preferência "conferir ao iniciar a transmissão" (ligada por padrão), salva na config do OBS

static const char *CONFIG_SECTION = "CalamityPreflight";
static const char *CONFIG_AUTO = "AutoCheckOnStream";

static bool LoadAutoCheck()
{
	config_t *config = obs_frontend_get_user_config();
	if (!config)
		return true;
	config_set_default_bool(config, CONFIG_SECTION, CONFIG_AUTO, true);
	return config_get_bool(config, CONFIG_SECTION, CONFIG_AUTO);
}

static void SaveAutoCheck(bool on)
{
	config_t *config = obs_frontend_get_user_config();
	if (!config)
		return;
	config_set_bool(config, CONFIG_SECTION, CONFIG_AUTO, on);
	config_save_safe(config, "tmp", nullptr);
}

// ---------------------------------------------------------------------------
// Painel

PreflightDock::PreflightDock(QWidget *parent) : QFrame(parent)
{
	auto layout = new QVBoxLayout(this);

	auto hint = new QLabel(
		U("Confere o som e a imagem antes da live. Ao clicar, o painel escuta por ") + QString::number(LISTEN_SECONDS) +
		U(" segundos: fale no microfone e peça aos narradores para falarem. O painel só olha, não muda nada no OBS."));
	hint->setWordWrap(true);
	hint->setStyleSheet(U("color: gray;"));
	layout->addWidget(hint);

	startButton = new QPushButton(U("Conferir agora"));
	startButton->setMinimumHeight(32);
	layout->addWidget(startButton);

	autoCheckBox = new QCheckBox(U("Conferir sozinho ao iniciar a transmissão e avisar numa janela"));
	autoCheckBox->setChecked(LoadAutoCheck());
	connect(autoCheckBox, &QCheckBox::toggled, this, [](bool on) { SaveAutoCheck(on); });
	layout->addWidget(autoCheckBox);

	summaryLabel = new QLabel;
	summaryLabel->setWordWrap(true);
	summaryLabel->setVisible(false);
	layout->addWidget(summaryLabel);

	resultList = new QListWidget;
	resultList->setWordWrap(true);
	resultList->setSelectionMode(QAbstractItemView::NoSelection);
	resultList->setFocusPolicy(Qt::NoFocus);
	layout->addWidget(resultList, 1);

	listenTimer.setInterval(1000);
	connect(&listenTimer, &QTimer::timeout, this, &PreflightDock::ListenTick);
	connect(startButton, &QPushButton::clicked, this, &PreflightDock::StartClicked);

	obs_frontend_add_event_callback(OnFrontendEvent, this);
}

PreflightDock::~PreflightDock()
{
	obs_frontend_remove_event_callback(OnFrontendEvent, this);
	StopListening();
}

void PreflightDock::OnFrontendEvent(enum obs_frontend_event event, void *data)
{
	auto dock = static_cast<PreflightDock *>(data);
	if (event == OBS_FRONTEND_EVENT_STREAMING_STARTING) {
		// Roda depois que o OBS terminar de tratar o evento, para não travar o início da transmissão.
		QTimer::singleShot(0, dock, [dock]() { dock->WarnOnStreamStart(); });
		return;
	}
	if (event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING || event == OBS_FRONTEND_EVENT_EXIT) {
		dock->StopListening();
		dock->startButton->setEnabled(true);
		dock->startButton->setText(U("Conferir agora"));
	}
}

void PreflightDock::StartClicked()
{
	StopListening();
	resultList->clear();
	summaryLabel->setVisible(false);

	// Prende um ouvido em cada microfone, voz do VDO.Ninja e som do jogo que esteja nas cenas.
	SceneWalk walk;
	struct obs_frontend_source_list scenes = {};
	obs_frontend_get_scenes(&scenes);
	for (size_t i = 0; i < scenes.sources.num; i++)
		Walk(scenes.sources.array[i], true, 0, walk);

	for (obs_source_t *source : walk.visible) {
		if (!ProducesAudio(source))
			continue;
		if (!IsMicrophone(source) && !IsVdoNinja(source) && !IsGameSound(source))
			continue;
		auto probe = std::make_unique<Probe>();
		probe->channels = std::min<size_t>(audio_output_get_channels(obs_get_audio()), MAX_AV_PLANES);
		probe->source = obs_source_get_ref(source);
		if (!probe->source)
			continue;
		obs_source_add_audio_capture_callback(probe->source, ProbeAudio, probe.get());
		probes.push_back(std::move(probe));
	}
	obs_frontend_source_list_free(&scenes);

	secondsLeft = LISTEN_SECONDS;
	startButton->setEnabled(false);
	startButton->setText(U("Escutando… ") + QString::number(secondsLeft));
	listenTimer.start();
}

void PreflightDock::ListenTick()
{
	secondsLeft--;
	if (secondsLeft > 0) {
		startButton->setText(U("Escutando… ") + QString::number(secondsLeft));
		return;
	}
	listenTimer.stop();
	Evaluate();
	StopListening();
	startButton->setEnabled(true);
	startButton->setText(U("Conferir de novo"));
}

void PreflightDock::StopListening()
{
	listenTimer.stop();
	for (auto &probe : probes) {
		if (probe->source) {
			obs_source_remove_audio_capture_callback(probe->source, ProbeAudio, probe.get());
			obs_source_release(probe->source);
			probe->source = nullptr;
		}
	}
	probes.clear();
}

// Todas as checagens. Com "heard" = nulo (conferência automática ao iniciar a transmissão),
// não há escuta: só o que dá para ver sem som (mudo, aparelho, faixa, volume, repetido).
static std::vector<Finding> RunChecks(const std::map<obs_source_t *, float> *heard)
{
	auto wasHeard = [&](obs_source_t *source) {
		if (!heard)
			return true;
		auto it = heard->find(source);
		return it != heard->end() && it->second >= SIGNAL_PEAK;
	};
	const QString heardSignal = heard ? U("ouvi sinal, ") : QString();
	const QString heardVoice = heard ? U("ouvi a voz, ") : QString();

	std::vector<Finding> findings;
	auto add = [&](Level level, int order, const QString &text) { findings.push_back({level, order, text}); };

	SceneWalk walk;
	struct obs_frontend_source_list scenes = {};
	obs_frontend_get_scenes(&scenes);
	for (size_t i = 0; i < scenes.sources.num; i++)
		Walk(scenes.sources.array[i], true, 0, walk);

	// Ordem estável (por nome) para a lista não pular de lugar a cada conferência.
	std::vector<obs_source_t *> sources(walk.visible.begin(), walk.visible.end());
	std::sort(sources.begin(), sources.end(), [](obs_source_t *a, obs_source_t *b) {
		return QString::fromUtf8(obs_source_get_name(a)).localeAwareCompare(QString::fromUtf8(obs_source_get_name(b))) < 0;
	});

	// Problemas de som que valem para microfone, voz e jogo.
	auto checkMixer = [&](obs_source_t *source, int order, const QString &who) {
		bool bad = false;
		if (obs_source_get_monitoring_type(source) == OBS_MONITORING_TYPE_MONITOR_ONLY) {
			add(Level::Bad, order,
			    who + U(" só toca no fone de quem opera e NÃO vai para a live. Em Propriedades avançadas de áudio, "
				    "troque “Só monitorar” "
				    "por “Desligado” ou “Monitorar e enviar”."));
			bad = true;
		}
		if ((obs_source_get_audio_mixers(source) & 0x3F) == 0) {
			add(Level::Bad, order,
			    who + U(" não está em nenhuma faixa de áudio. Em Propriedades avançadas de áudio, marque a faixa 1."));
			bad = true;
		}
		return bad;
	};

	// 1) Microfone de quem opera
	int microphones = 0;
	for (obs_source_t *source : sources) {
		if (!IsMicrophone(source))
			continue;
		microphones++;
		const QString who = U("Microfone ") + Name(source);
		bool bad = false;
		const int device = DeviceExists(source, "device_id");
		if (device == 0) {
			add(Level::Bad, 1,
			    who + U(": o aparelho escolhido não existe neste PC. Dê dois cliques na fonte e escolha o seu "
				    "microfone."));
			bad = true;
		}
		if (obs_source_muted(source)) {
			add(Level::Bad, 1, who + U(" está no mudo."));
			bad = true;
		}
		bad = checkMixer(source, 1, who) || bad;
		if (bad)
			continue;
		const float volume = obs_source_get_volume(source);
		if (!wasHeard(source)) {
			add(Level::Warn, 1,
			    who + U(": não ouvi nada. Fale no microfone durante a conferência e confira de novo. Se continuar "
				    "mudo, confira se o "
				    "microfone certo está escolhido."));
		} else if (volume < LOW_VOLUME) {
			add(Level::Warn, 1, who + U(": volume em ") + Percent(volume) + U(", muito baixo."));
		} else {
			add(Level::Ok, 1, who + U(": ok (") + heardSignal + U("volume ") + Percent(volume) + U(")."));
		}
	}
	if (microphones == 0)
		add(Level::Warn, 1, U("Não achei nenhum microfone nas cenas."));

	// 2) Vozes dos narradores (VDO.Ninja)
	for (obs_source_t *source : sources) {
		if (!IsVdoNinja(source))
			continue;
		const QString who = U("Voz ") + Name(source);
		if (!SettingBool(source, "reroute_audio")) {
			add(Level::Bad, 2,
			    who + U(": o som não entra no OBS. Nas propriedades da fonte, marque “Controlar áudio pelo OBS”."));
			continue;
		}
		bool bad = false;
		if (obs_source_muted(source)) {
			add(Level::Bad, 2, who + U(" está no mudo: quem estiver nessa vaga não sai na live."));
			bad = true;
		}
		bad = checkMixer(source, 2, who) || bad;
		if (bad)
			continue;
		const float volume = obs_source_get_volume(source);
		if (!wasHeard(source)) {
			add(Level::Warn, 2,
			    who + U(": não ouvi nada. Se a pessoa estava falando, confira se ela entrou no VDO.Ninja e se o "
				    "microfone dela está "
				    "ligado."));
		} else if (volume < LOW_VOLUME) {
			add(Level::Warn, 2, who + U(": volume em ") + Percent(volume) + U(", muito baixo."));
		} else {
			add(Level::Ok, 2, who + U(": ok (") + heardVoice + U("volume ") + Percent(volume) + U(")."));
		}
	}

	// 3) Câmera
	for (obs_source_t *source : sources) {
		if (!IsCamera(source))
			continue;
		const QString who = U("Câmera ") + Name(source);
		if (DeviceExists(source, "video_device_id") == 0) {
			add(Level::Bad, 3,
			    who + U(": o aparelho escolhido não existe neste PC. Dê dois cliques na fonte e escolha a sua "
				    "câmera."));
		} else {
			add(Level::Ok, 3, who + U(": aparelho encontrado."));
		}
	}

	// 4) Imagem do jogo
	int gameCaptures = 0;
	for (obs_source_t *source : sources) {
		if (!IsGameCapture(source))
			continue;
		gameCaptures++;
		const QString who = U("Imagem do jogo ") + Name(source);
		if (!obs_source_showing(source)) {
			add(Level::Info, 4,
			    who + U(": não deu para conferir agora porque a cena do jogo não está na tela. Ponha a cena do jogo na "
				    "prévia e confira "
				    "de novo."));
		} else if (obs_source_get_width(source) == 0) {
			add(Level::Bad, 4, who + U(": não está capturando o jogo. O jogo está aberto?"));
		} else {
			add(Level::Ok, 4, who + U(": capturando."));
		}
	}
	if (gameCaptures == 0)
		add(Level::Warn, 4, U("Não achei nenhuma captura do Heroes of the Storm nas cenas."));

	// 5) Som do jogo
	std::vector<obs_source_t *> gameSounds;
	for (obs_source_t *source : sources) {
		if (IsGameSound(source))
			gameSounds.push_back(source);
	}
	bool gameSoundOn = false;
	for (obs_source_t *source : gameSounds) {
		if (!obs_source_muted(source))
			gameSoundOn = true;
	}
	if (gameSounds.empty()) {
		add(Level::Warn, 5, U("Não achei nenhuma fonte com o som do jogo nas cenas."));
	} else if (!gameSoundOn) {
		add(Level::Bad, 5, U("O som do jogo está no mudo em todas as fontes."));
	}
	for (obs_source_t *source : gameSounds) {
		const QString who = U("Som do jogo ") + Name(source);
		if (obs_source_muted(source)) {
			if (gameSoundOn)
				add(Level::Info, 5, who + U(" está no mudo (o som do jogo chega por outra fonte)."));
			continue;
		}
		if (checkMixer(source, 5, who))
			continue;
		const float volume = obs_source_get_volume(source);
		if (!wasHeard(source)) {
			add(Level::Warn, 5, who + U(": não ouvi nada. O jogo está aberto e com som?"));
		} else if (volume < LOW_VOLUME) {
			add(Level::Warn, 5, who + U(": volume em ") + Percent(volume) + U(", muito baixo."));
		} else {
			add(Level::Ok, 5, who + U(": ok (") + heardSignal + U("volume ") + Percent(volume) + U(")."));
		}
	}

	// 6) Som que entra duas vezes na mesma cena
	int duplicates = 0;
	for (size_t i = 0; i < scenes.sources.num; i++) {
		obs_source_t *root = scenes.sources.array[i];
		SceneWalk rootWalk;
		Walk(root, true, 0, rootWalk);
		std::vector<std::pair<obs_source_t *, int>> found;
		std::set<obs_source_t *> reported;
		DuplicateContext ctx{&rootWalk.counts, &found, &reported, 0};
		obs_scene_t *scene = obs_group_or_scene_from_source(root);
		if (scene)
			obs_scene_enum_items(scene, DuplicateItem, &ctx);
		for (auto &dup : found) {
			duplicates++;
			add(Level::Warn, 6,
			    U("Cena ") + Name(root) + U(": ") + Name(dup.first) + U(" entra ") + QString::number(dup.second) +
				    U(" vezes. O som pode dobrar ou sumir; deixe só uma."));
		}
	}
	if (duplicates == 0)
		add(Level::Ok, 6, U("Nenhuma cena tem o mesmo som duas vezes."));

	obs_frontend_source_list_free(&scenes);

	// Vermelho primeiro, depois amarelo, verde e informação.
	std::stable_sort(findings.begin(), findings.end(), [](const Finding &a, const Finding &b) {
		if (a.level != b.level)
			return (int)a.level < (int)b.level;
		return a.order < b.order;
	});
	return findings;
}

static QString Icon(Level level)
{
	switch (level) {
	case Level::Bad:
		return U("❌ ");
	case Level::Warn:
		return U("⚠️ ");
	case Level::Ok:
		return U("✅ ");
	case Level::Info:
		return U("ℹ️ ");
	}
	return QString();
}

void PreflightDock::Evaluate()
{
	std::map<obs_source_t *, float> heard;
	for (auto &probe : probes)
		heard[probe->source] = probe->peak.load();
	const std::vector<Finding> findings = RunChecks(&heard);

	int bad = 0, warn = 0;
	resultList->clear();
	for (const auto &finding : findings) {
		if (finding.level == Level::Bad)
			bad++;
		else if (finding.level == Level::Warn)
			warn++;
		resultList->addItem(Icon(finding.level) + finding.text);
	}

	QString summary;
	QString style = U("font-size: 15px; font-weight: bold; padding: 6px; border-radius: 6px; color: white; ");
	if (bad > 0) {
		summary = U("❌ ") + QString::number(bad) + (bad == 1 ? U(" problema") : U(" problemas"));
		if (warn > 0)
			summary += U(" e ") + QString::number(warn) + (warn == 1 ? U(" aviso") : U(" avisos"));
		summary += U(". Conserte antes de ir ao ar.");
		style += U("background: rgb(200,30,30);");
	} else if (warn > 0) {
		summary = U("⚠️ ") + QString::number(warn) + (warn == 1 ? U(" aviso") : U(" avisos")) +
			  U(". Dá para ir ao ar, mas vale olhar.");
		style += U("background: rgb(200,130,0);");
	} else {
		summary = U("✅ Tudo certo para ir ao ar.");
		style += U("background: rgb(30,140,60);");
	}
	summaryLabel->setText(summary);
	summaryLabel->setStyleSheet(style);
	summaryLabel->setVisible(true);
}

// Conferência automática: o OBS não deixa um plugin segurar o botão "Iniciar transmissão",
// então ela roda no instante do clique (enquanto o OBS ainda conecta) e avisa numa janela.
// Também vale quando a transmissão é iniciada pelo painel do Broadcast.
void PreflightDock::WarnOnStreamStart()
{
	if (!autoCheckBox->isChecked())
		return;

	QStringList problems;
	int bad = 0;
	for (const auto &finding : RunChecks(nullptr)) {
		if (finding.level == Level::Bad)
			bad++;
		else if (finding.level != Level::Warn)
			continue;
		problems << Icon(finding.level) + finding.text;
	}
	if (problems.isEmpty())
		return;

	auto box = new QMessageBox(bad > 0 ? QMessageBox::Critical : QMessageBox::Warning,
				   U("Calamity: conferência ao iniciar a transmissão"),
				   bad > 0 ? U("A transmissão começou, mas tem som que NÃO está saindo:")
					   : U("A transmissão começou. Vale olhar estes avisos:"),
				   QMessageBox::NoButton, window());
	box->setInformativeText(problems.join(U("\n\n")));
	box->setAttribute(Qt::WA_DeleteOnClose);
	box->setWindowModality(Qt::NonModal);
	auto keep = box->addButton(U("Continuar a transmissão"), QMessageBox::AcceptRole);
	auto stop = box->addButton(U("Parar a transmissão"), QMessageBox::DestructiveRole);
	box->setDefaultButton(keep);
	box->setEscapeButton(keep);
	connect(box, &QMessageBox::buttonClicked, box, [stop](QAbstractButton *clicked) {
		if (clicked == stop && obs_frontend_streaming_active())
			obs_frontend_streaming_stop();
	});
	box->show();
	box->raise();
	box->activateWindow();
}
