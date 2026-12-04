#include "scene-clipboard.hpp"

#include <QMainWindow>
#include <QMessageBox>
#include <QString>
#include <QStringList>

#include <graphics/vec2.h>
#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/platform.h>

#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

static const char *CLIPBOARD_FILE = "area-de-transferencia.json";
static const char *VERTICAL_CANVAS_NAME = "Calamity Vertical";

static QWidget *MainWindow()
{
	return static_cast<QMainWindow *>(obs_frontend_get_main_window());
}

static void Info(const QString &text)
{
	QMessageBox::information(MainWindow(), QString::fromUtf8("Calamity: copiar e colar cena"), text);
}

static bool IsSceneId(const char *id)
{
	return id && (strcmp(id, "scene") == 0 || strcmp(id, "group") == 0);
}

// ---------------------------------------------------------------------------
// Copiar

struct CopyContext {
	std::set<std::string> visited;
	obs_data_array_t *sources;
};

static void CollectSource(CopyContext &ctx, obs_source_t *source)
{
	if (!source) {
		return;
	}
	const char *name = obs_source_get_name(source);
	if (!name || ctx.visited.count(name)) {
		return;
	}
	ctx.visited.insert(name);

	// Filhos primeiro: na hora de colar, cada cena só é criada depois das fontes que ela usa.
	obs_scene_t *scene = obs_scene_from_source(source);
	if (!scene) {
		scene = obs_group_from_source(source);
	}
	if (scene) {
		obs_scene_enum_items(
			scene,
			[](obs_scene_t *, obs_sceneitem_t *item, void *param) {
				CollectSource(*static_cast<CopyContext *>(param), obs_sceneitem_get_source(item));
				return true;
			},
			&ctx);
	}

	obs_data_t *data = obs_save_source(source);
	if (data) {
		obs_data_array_push_back(ctx.sources, data);
		obs_data_release(data);
	}
}

static void CopyScene(void *)
{
	obs_source_t *scene = obs_frontend_preview_program_mode_active() ? obs_frontend_get_current_preview_scene()
									 : obs_frontend_get_current_scene();
	if (!scene) {
		Info(QString::fromUtf8("Nenhuma cena selecionada para copiar."));
		return;
	}

	CopyContext ctx;
	ctx.sources = obs_data_array_create();
	CollectSource(ctx, scene);

	struct obs_video_info ovi = {};
	obs_get_video_info(&ovi);

	obs_data_t *root = obs_data_create();
	obs_data_set_string(root, "root", obs_source_get_name(scene));
	obs_data_set_int(root, "base_width", ovi.base_width);
	obs_data_set_int(root, "base_height", ovi.base_height);
	obs_data_set_array(root, "sources", ctx.sources);

	char *dir = obs_module_config_path("");
	if (dir) {
		os_mkdirs(dir);
		bfree(dir);
	}
	char *path = obs_module_config_path(CLIPBOARD_FILE);
	const bool saved = path && obs_data_save_json_safe(root, path, "tmp", "bak");
	bfree(path);

	const QString sceneName = QString::fromUtf8(obs_source_get_name(scene));
	const size_t count = obs_data_array_count(ctx.sources);
	obs_data_array_release(ctx.sources);
	obs_data_release(root);
	obs_source_release(scene);

	if (!saved) {
		Info(QString::fromUtf8("Não foi possível guardar a cena copiada."));
		return;
	}
	blog(LOG_INFO, "[Calamity OBS] cena '%s' copiada (%d itens)", sceneName.toUtf8().constData(), (int)count);
	Info(QString::fromUtf8("Cena \"%1\" copiada com %2 fonte(s).\n\n"
			       "Agora use Ferramentas → Calamity: colar cena, nesta coleção, em outra coleção ou na tela vertical.")
		     .arg(sceneName)
		     .arg((int)count - 1));
}

// ---------------------------------------------------------------------------
// Colar

static bool NameTaken(const std::string &name, obs_canvas_t *canvas, const std::set<std::string> &reserved)
{
	if (reserved.count(name)) {
		return true;
	}
	obs_source_t *s = obs_get_source_by_name(name.c_str());
	if (s) {
		obs_source_release(s);
		return true;
	}
	if (canvas) {
		s = obs_canvas_get_source_by_name(canvas, name.c_str());
		if (s) {
			obs_source_release(s);
			return true;
		}
	}
	return false;
}

static std::string UniqueName(const std::string &base, obs_canvas_t *canvas, const std::set<std::string> &reserved)
{
	if (!NameTaken(base, canvas, reserved)) {
		return base;
	}
	for (int i = 1;; i++) {
		std::string candidate = base + (i == 1 ? std::string(" (cópia)") : " (cópia " + std::to_string(i) + ")");
		if (!NameTaken(candidate, canvas, reserved)) {
			return candidate;
		}
	}
}

static void ScaleVec(obs_data_t *item, const char *key, float factor, float offsetY)
{
	if (!obs_data_has_user_value(item, key)) {
		return;
	}
	struct vec2 v;
	obs_data_get_vec2(item, key, &v);
	v.x *= factor;
	v.y = v.y * factor + offsetY;
	obs_data_set_vec2(item, key, &v);
}

static void PasteScene(bool toVertical)
{
	char *path = obs_module_config_path(CLIPBOARD_FILE);
	obs_data_t *root = path ? obs_data_create_from_json_file_safe(path, "bak") : nullptr;
	bfree(path);
	if (!root) {
		Info(QString::fromUtf8("Nenhuma cena copiada ainda. Use primeiro Ferramentas → Calamity: copiar cena."));
		return;
	}

	obs_canvas_t *mainCanvas = obs_get_main_canvas();
	obs_canvas_t *target = toVertical ? obs_get_canvas_by_name(VERTICAL_CANVAS_NAME) : obs_get_main_canvas();
	if (!target) {
		obs_canvas_release(mainCanvas);
		obs_data_release(root);
		Info(QString::fromUtf8("A tela vertical da Calamity não está ligada."));
		return;
	}
	const std::string mainUuid = obs_canvas_get_uuid(mainCanvas);
	const std::string targetUuid = obs_canvas_get_uuid(target);

	const std::string rootName = obs_data_get_string(root, "root");
	obs_data_array_t *sources = obs_data_get_array(root, "sources");
	const size_t count = obs_data_array_count(sources);

	// Passo 1: quem é pai de quem (para saber em que tela cada grupo fica) e que nome cada fonte recebe.
	std::map<std::string, std::string> parentOf;
	std::map<std::string, std::string> idOf;
	for (size_t i = 0; i < count; i++) {
		obs_data_t *d = obs_data_array_item(sources, i);
		const std::string name = obs_data_get_string(d, "name");
		idOf[name] = obs_data_get_string(d, "id");
		if (IsSceneId(obs_data_get_string(d, "id"))) {
			obs_data_t *settings = obs_data_get_obj(d, "settings");
			obs_data_array_t *items = obs_data_get_array(settings, "items");
			for (size_t j = 0; j < obs_data_array_count(items); j++) {
				obs_data_t *item = obs_data_array_item(items, j);
				parentOf[obs_data_get_string(item, "name")] = name;
				obs_data_release(item);
			}
			obs_data_array_release(items);
			obs_data_release(settings);
		}
		obs_data_release(d);
	}

	std::function<bool(const std::string &)> inTarget = [&](const std::string &name) -> bool {
		if (name == rootName) {
			return true;
		}
		if (idOf[name] == "group" && parentOf.count(name)) {
			return inTarget(parentOf[name]);
		}
		return false;
	};

	std::map<std::string, std::string> newName;
	std::set<std::string> reused;
	std::set<std::string> reserved;
	for (size_t i = 0; i < count; i++) {
		obs_data_t *d = obs_data_array_item(sources, i);
		const std::string name = obs_data_get_string(d, "name");
		const std::string id = obs_data_get_string(d, "id");
		obs_data_release(d);

		if (name == rootName || id == "group") {
			// A cena colada e os grupos dela são sempre novos.
			newName[name] = UniqueName(name, inTarget(name) ? target : mainCanvas, reserved);
		} else {
			obs_source_t *existing = obs_get_source_by_name(name.c_str());
			if (existing && id == obs_source_get_id(existing)) {
				reused.insert(name);
				newName[name] = name;
			} else {
				newName[name] = UniqueName(name, mainCanvas, reserved);
			}
			obs_source_release(existing);
		}
		reserved.insert(newName[name]);
	}

	uint32_t vw = 0, vh = 0;
	const uint32_t bw = (uint32_t)obs_data_get_int(root, "base_width");
	const uint32_t bh = (uint32_t)obs_data_get_int(root, "base_height");
	float factor = 1.0f, offsetY = 0.0f;
	if (toVertical && calamity_vertical_size(&vw, &vh) && bw > 0 && bh > 0) {
		factor = (float)vw / (float)bw;
		offsetY = ((float)vh - (float)bh * factor) / 2.0f;
	}

	// Passo 2: cria as fontes que faltam, já com os nomes novos.
	std::vector<obs_source_t *> created;
	obs_source_t *pastedRoot = nullptr;
	for (size_t i = 0; i < count; i++) {
		obs_data_t *d = obs_data_array_item(sources, i);
		const std::string name = obs_data_get_string(d, "name");
		if (reused.count(name)) {
			obs_data_release(d);
			continue;
		}
		obs_data_set_string(d, "name", newName[name].c_str());
		obs_data_erase(d, "uuid");

		if (IsSceneId(obs_data_get_string(d, "id"))) {
			obs_data_set_string(d, "canvas_uuid", inTarget(name) ? targetUuid.c_str() : mainUuid.c_str());
			obs_data_t *settings = obs_data_get_obj(d, "settings");
			obs_data_array_t *items = obs_data_get_array(settings, "items");
			for (size_t j = 0; j < obs_data_array_count(items); j++) {
				obs_data_t *item = obs_data_array_item(items, j);
				const std::string child = obs_data_get_string(item, "name");
				if (newName.count(child)) {
					obs_data_set_string(item, "name", newName[child].c_str());
				}
				obs_data_erase(item, "source_uuid");
				if (toVertical && name == rootName) {
					// Posições relativas fariam o OBS ignorar o reencaixe: usa só as absolutas.
					obs_data_erase(item, "pos_rel");
					obs_data_erase(item, "scale_rel");
					obs_data_erase(item, "scale_ref");
					obs_data_erase(item, "bounds_rel");
					ScaleVec(item, "pos", factor, offsetY);
					ScaleVec(item, "scale", factor, 0.0f);
					ScaleVec(item, "bounds", factor, 0.0f);
				}
				obs_data_release(item);
			}
			obs_data_array_release(items);
			obs_data_release(settings);
		}

		obs_source_t *source = obs_load_source(d);
		obs_data_release(d);
		if (!source) {
			blog(LOG_WARNING, "[Calamity OBS] não foi possível colar a fonte '%s'", name.c_str());
			continue;
		}
		created.push_back(source);
		if (name == rootName) {
			pastedRoot = source;
		}
	}
	for (auto source : created) {
		obs_source_load2(source);
	}

	const std::string pastedName = newName[rootName];
	obs_data_array_release(sources);
	obs_data_release(root);
	obs_canvas_release(target);
	obs_canvas_release(mainCanvas);

	if (!pastedRoot) {
		for (auto source : created) {
			obs_source_release(source);
		}
		Info(QString::fromUtf8("Não foi possível colar a cena. Veja o log do OBS."));
		return;
	}

	if (toVertical) {
		calamity_vertical_after_paste(pastedName.c_str());
	} else if (obs_frontend_preview_program_mode_active()) {
		obs_frontend_set_current_preview_scene(pastedRoot);
	} else {
		obs_frontend_set_current_scene(pastedRoot);
	}
	for (auto source : created) {
		obs_source_release(source);
	}
	obs_frontend_save();

	QStringList reusedNames;
	for (const auto &n : reused) {
		reusedNames << QString::fromUtf8(n.c_str());
	}
	QString text = QString::fromUtf8("Cena colada como \"%1\"%2.\n\n%3 fonte(s) nova(s) criada(s).")
			       .arg(QString::fromUtf8(pastedName.c_str()))
			       .arg(toVertical ? QString::fromUtf8(" na tela vertical") : QString())
			       .arg((int)created.size() - 1);
	if (!reusedNames.isEmpty()) {
		text += QString::fromUtf8("\n\nJá existiam nesta coleção com o mesmo nome e foram reaproveitadas:\n• ") +
			reusedNames.join(QString::fromUtf8("\n• "));
	}
	if (toVertical) {
		text += QString::fromUtf8("\n\nAs posições foram encolhidas para caber na tela em pé. Faça o acabamento na prévia vertical.");
	}
	Info(text);
}

static void PasteHere(void *)
{
	PasteScene(false);
}

static void PasteVertical(void *)
{
	PasteScene(true);
}

void calamity_scene_clipboard_init()
{
	obs_frontend_add_tools_menu_item("Calamity: copiar cena", CopyScene, nullptr);
	obs_frontend_add_tools_menu_item("Calamity: colar cena na coleção atual", PasteHere, nullptr);
	obs_frontend_add_tools_menu_item("Calamity: colar cena na tela vertical", PasteVertical, nullptr);
}
