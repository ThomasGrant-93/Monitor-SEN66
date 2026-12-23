#pragma once

#include "lvgl.h"

extern const lv_font_t font_de_14, font_de_16, font_de_22, font_de_28, font_de_48;
extern const lv_font_t font_ru_14, font_ru_16, font_ru_22, font_ru_28, font_ru_48;

extern lv_font_t ui_font_14, ui_font_16, ui_font_22, ui_font_28, ui_font_48;

void ui_fonts_init(void);
