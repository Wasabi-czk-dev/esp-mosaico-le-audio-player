#pragma once
/* Japanese UI font for ESP-Mosaico (LVGL 8).
 * Generated with lv_font_conv from a Noto Sans CJK JP subset:
 * ASCII + Japanese punctuation + hiragana/katakana + JIS X 0208
 * Level-1 kanji (2,965) at 20 px; the 32 px font carries only the
 * glyphs used by the large fixed labels (titles, status words,
 * digits). Glyphs outside a subset fall back to Montserrat
 * (ASCII only). BPP 4. */
#include "lvgl.h"

LV_FONT_DECLARE(font_jp_20);
LV_FONT_DECLARE(font_jp_32);
