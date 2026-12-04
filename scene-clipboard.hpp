#pragma once

// Calamity OBS: copiar e colar uma cena inteira (com todas as fontes, cenas aninhadas,
// grupos, filtros e posições) na coleção atual ou na tela vertical.
// A cena copiada fica guardada em "area-de-transferencia.json" na pasta de
// configuração do plugin, então dá para copiar numa coleção, trocar de coleção e colar.

#include <cstdint>

// Coloca as opções no menu Ferramentas do OBS.
void calamity_scene_clipboard_init();

// Implementadas em vertical-canvas.cpp (acesso ao painel da tela vertical).
bool calamity_vertical_size(uint32_t *width, uint32_t *height);
void calamity_vertical_after_paste(const char *scene_name);
