#include "infiniland/osk.h"
#include "infiniland/canvas.h"
#include "infiniland/config.h"
#include "infiniland/font.h"
#include "infiniland/launcher.h"
#include "infiniland/network_panel.h"
#include "infiniland/output.h"
#include "infiniland/persistence.h"
#include "infiniland/render.h"
#include "infiniland/server.h"
#include "infiniland/text_input.h"

#include <linux/input-event-codes.h>
#include <math.h>
#include <string.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/box.h>
#include <xkbcommon/xkbcommon.h>

enum osk_key_kind {
	OSK_KEY_CHAR = 0,
	OSK_KEY_SHIFT,
	OSK_KEY_CAPS,
	OSK_KEY_CTRL,
	OSK_KEY_SUPER,
	OSK_KEY_ALT,
	OSK_KEY_SYM,
	OSK_KEY_LANG,
	OSK_KEY_HIDE,
	OSK_KEY_UTF8, /* Directly emit UTF-8 (Persian / non-ASCII) */
};

struct osk_key {
	const char *label;
	const char *shift_label;
	uint32_t keycode;
	bool need_shift;
	uint32_t shift_keycode;
	bool shift_need_shift;
	float weight;
	enum osk_key_kind kind;
};

#define OSK_MAX_ROWS 6
#define OSK_MAX_COLS 16
#define OSK_BAR_H 28

static const struct osk_key ROW_FN[OSK_MAX_COLS] = {
	{"Esc",  "Esc",  KEY_ESC,       false, 0, false, 1.0f, OSK_KEY_CHAR},
	{"F1",   "F1",   KEY_F1,        false, 0, false, 0.9f, OSK_KEY_CHAR},
	{"F2",   "F2",   KEY_F2,        false, 0, false, 0.9f, OSK_KEY_CHAR},
	{"F3",   "F3",   KEY_F3,        false, 0, false, 0.9f, OSK_KEY_CHAR},
	{"F4",   "F4",   KEY_F4,        false, 0, false, 0.9f, OSK_KEY_CHAR},
	{"F5",   "F5",   KEY_F5,        false, 0, false, 0.9f, OSK_KEY_CHAR},
	{"F6",   "F6",   KEY_F6,        false, 0, false, 0.9f, OSK_KEY_CHAR},
	{"F7",   "F7",   KEY_F7,        false, 0, false, 0.9f, OSK_KEY_CHAR},
	{"F8",   "F8",   KEY_F8,        false, 0, false, 0.9f, OSK_KEY_CHAR},
	{"F9",   "F9",   KEY_F9,        false, 0, false, 0.9f, OSK_KEY_CHAR},
	{"F10",  "F10",  KEY_F10,       false, 0, false, 0.95f, OSK_KEY_CHAR},
	{"F11",  "F11",  KEY_F11,       false, 0, false, 0.95f, OSK_KEY_CHAR},
	{"F12",  "F12",  KEY_F12,       false, 0, false, 0.95f, OSK_KEY_CHAR},
	{"Home", "Home", KEY_HOME,      false, 0, false, 1.05f, OSK_KEY_CHAR},
	{"End",  "End",  KEY_END,       false, 0, false, 0.95f, OSK_KEY_CHAR},
	{"Del",  "Del",  KEY_DELETE,    false, 0, false, 0.95f, OSK_KEY_CHAR},
};

static const struct osk_key ROW_NUM_EN[OSK_MAX_COLS] = {
	{"`", "~", KEY_GRAVE, false, KEY_GRAVE, true, 0.95f, OSK_KEY_CHAR},
	{"1", "!", KEY_1, false, KEY_1, true, 1.0f, OSK_KEY_CHAR},
	{"2", "@", KEY_2, false, KEY_2, true, 1.0f, OSK_KEY_CHAR},
	{"3", "#", KEY_3, false, KEY_3, true, 1.0f, OSK_KEY_CHAR},
	{"4", "$", KEY_4, false, KEY_4, true, 1.0f, OSK_KEY_CHAR},
	{"5", "%", KEY_5, false, KEY_5, true, 1.0f, OSK_KEY_CHAR},
	{"6", "^", KEY_6, false, KEY_6, true, 1.0f, OSK_KEY_CHAR},
	{"7", "&", KEY_7, false, KEY_7, true, 1.0f, OSK_KEY_CHAR},
	{"8", "*", KEY_8, false, KEY_8, true, 1.0f, OSK_KEY_CHAR},
	{"9", "(", KEY_9, false, KEY_9, true, 1.0f, OSK_KEY_CHAR},
	{"0", ")", KEY_0, false, KEY_0, true, 1.0f, OSK_KEY_CHAR},
	{"-", "_", KEY_MINUS, false, KEY_MINUS, true, 1.0f, OSK_KEY_CHAR},
	{"=", "+", KEY_EQUAL, false, KEY_EQUAL, true, 1.0f, OSK_KEY_CHAR},
	{"Bksp", "Bksp", KEY_BACKSPACE, false, KEY_BACKSPACE, false, 1.85f, OSK_KEY_CHAR},
	{NULL, NULL, 0, false, 0, false, 0, 0},
};

static const struct osk_key ROW_NUM_FA[OSK_MAX_COLS] = {
	{"÷", "×", 0, false, 0, false, 0.95f, OSK_KEY_UTF8},
	{"۱", "!", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"۲", "@", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"۳", "#", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"۴", "$", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"۵", "٪", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"۶", "^", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"۷", "&", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"۸", "*", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"۹", ")", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"۰", "(", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"-", "_", KEY_MINUS, false, KEY_MINUS, true, 1.0f, OSK_KEY_CHAR},
	{"=", "+", KEY_EQUAL, false, KEY_EQUAL, true, 1.0f, OSK_KEY_CHAR},
	{"Bksp", "Bksp", KEY_BACKSPACE, false, KEY_BACKSPACE, false, 1.85f, OSK_KEY_CHAR},
	{NULL, NULL, 0, false, 0, false, 0, 0},
};

static const struct osk_key ROW_QWERTY_1[OSK_MAX_COLS] = {
	{"Tab", "Tab", KEY_TAB, false, KEY_TAB, true, 1.45f, OSK_KEY_CHAR},
	{"q", "Q", KEY_Q, false, KEY_Q, true, 1.0f, OSK_KEY_CHAR},
	{"w", "W", KEY_W, false, KEY_W, true, 1.0f, OSK_KEY_CHAR},
	{"e", "E", KEY_E, false, KEY_E, true, 1.0f, OSK_KEY_CHAR},
	{"r", "R", KEY_R, false, KEY_R, true, 1.0f, OSK_KEY_CHAR},
	{"t", "T", KEY_T, false, KEY_T, true, 1.0f, OSK_KEY_CHAR},
	{"y", "Y", KEY_Y, false, KEY_Y, true, 1.0f, OSK_KEY_CHAR},
	{"u", "U", KEY_U, false, KEY_U, true, 1.0f, OSK_KEY_CHAR},
	{"i", "I", KEY_I, false, KEY_I, true, 1.0f, OSK_KEY_CHAR},
	{"o", "O", KEY_O, false, KEY_O, true, 1.0f, OSK_KEY_CHAR},
	{"p", "P", KEY_P, false, KEY_P, true, 1.0f, OSK_KEY_CHAR},
	{"[", "{", KEY_LEFTBRACE, false, KEY_LEFTBRACE, true, 1.0f, OSK_KEY_CHAR},
	{"]", "}", KEY_RIGHTBRACE, false, KEY_RIGHTBRACE, true, 1.0f, OSK_KEY_CHAR},
	{"\\", "|", KEY_BACKSLASH, false, KEY_BACKSLASH, true, 1.35f, OSK_KEY_CHAR},
	{NULL, NULL, 0, false, 0, false, 0, 0},
};

static const struct osk_key ROW_QWERTY_2[OSK_MAX_COLS] = {
	{"Caps", "Caps", 0, false, 0, false, 1.75f, OSK_KEY_CAPS},
	{"a", "A", KEY_A, false, KEY_A, true, 1.0f, OSK_KEY_CHAR},
	{"s", "S", KEY_S, false, KEY_S, true, 1.0f, OSK_KEY_CHAR},
	{"d", "D", KEY_D, false, KEY_D, true, 1.0f, OSK_KEY_CHAR},
	{"f", "F", KEY_F, false, KEY_F, true, 1.0f, OSK_KEY_CHAR},
	{"g", "G", KEY_G, false, KEY_G, true, 1.0f, OSK_KEY_CHAR},
	{"h", "H", KEY_H, false, KEY_H, true, 1.0f, OSK_KEY_CHAR},
	{"j", "J", KEY_J, false, KEY_J, true, 1.0f, OSK_KEY_CHAR},
	{"k", "K", KEY_K, false, KEY_K, true, 1.0f, OSK_KEY_CHAR},
	{"l", "L", KEY_L, false, KEY_L, true, 1.0f, OSK_KEY_CHAR},
	{";", ":", KEY_SEMICOLON, false, KEY_SEMICOLON, true, 1.0f, OSK_KEY_CHAR},
	{"'", "\"", KEY_APOSTROPHE, false, KEY_APOSTROPHE, true, 1.0f, OSK_KEY_CHAR},
	{"Enter", "Enter", KEY_ENTER, false, KEY_ENTER, false, 2.05f, OSK_KEY_CHAR},
	{NULL, NULL, 0, false, 0, false, 0, 0},
};

static const struct osk_key ROW_QWERTY_3_ARROWS[OSK_MAX_COLS] = {
	{"Shift", "Shift", 0, false, 0, false, 2.1f, OSK_KEY_SHIFT},
	{"z", "Z", KEY_Z, false, KEY_Z, true, 1.0f, OSK_KEY_CHAR},
	{"x", "X", KEY_X, false, KEY_X, true, 1.0f, OSK_KEY_CHAR},
	{"c", "C", KEY_C, false, KEY_C, true, 1.0f, OSK_KEY_CHAR},
	{"v", "V", KEY_V, false, KEY_V, true, 1.0f, OSK_KEY_CHAR},
	{"b", "B", KEY_B, false, KEY_B, true, 1.0f, OSK_KEY_CHAR},
	{"n", "N", KEY_N, false, KEY_N, true, 1.0f, OSK_KEY_CHAR},
	{"m", "M", KEY_M, false, KEY_M, true, 1.0f, OSK_KEY_CHAR},
	{",", "<", KEY_COMMA, false, KEY_COMMA, true, 1.0f, OSK_KEY_CHAR},
	{".", ">", KEY_DOT, false, KEY_DOT, true, 1.0f, OSK_KEY_CHAR},
	{"/", "?", KEY_SLASH, false, KEY_SLASH, true, 1.0f, OSK_KEY_CHAR},
	{"↑", "↑", KEY_UP, false, KEY_UP, false, 1.1f, OSK_KEY_CHAR},
	{"Shift", "Shift", 0, false, 0, false, 1.6f, OSK_KEY_SHIFT},
	{NULL, NULL, 0, false, 0, false, 0, 0},
};

static const struct osk_key ROW_QWERTY_3_NOARROWS[OSK_MAX_COLS] = {
	{"Shift", "Shift", 0, false, 0, false, 2.2f, OSK_KEY_SHIFT},
	{"z", "Z", KEY_Z, false, KEY_Z, true, 1.0f, OSK_KEY_CHAR},
	{"x", "X", KEY_X, false, KEY_X, true, 1.0f, OSK_KEY_CHAR},
	{"c", "C", KEY_C, false, KEY_C, true, 1.0f, OSK_KEY_CHAR},
	{"v", "V", KEY_V, false, KEY_V, true, 1.0f, OSK_KEY_CHAR},
	{"b", "B", KEY_B, false, KEY_B, true, 1.0f, OSK_KEY_CHAR},
	{"n", "N", KEY_N, false, KEY_N, true, 1.0f, OSK_KEY_CHAR},
	{"m", "M", KEY_M, false, KEY_M, true, 1.0f, OSK_KEY_CHAR},
	{",", "<", KEY_COMMA, false, KEY_COMMA, true, 1.0f, OSK_KEY_CHAR},
	{".", ">", KEY_DOT, false, KEY_DOT, true, 1.0f, OSK_KEY_CHAR},
	{"/", "?", KEY_SLASH, false, KEY_SLASH, true, 1.0f, OSK_KEY_CHAR},
	{"Shift", "Shift", 0, false, 0, false, 2.6f, OSK_KEY_SHIFT},
	{NULL, NULL, 0, false, 0, false, 0, 0},
};

/* Persian (ISIRI 9147 inspired standard layout) */
static const struct osk_key ROW_FA_1[OSK_MAX_COLS] = {
	{"Tab", "Tab", KEY_TAB, false, KEY_TAB, true, 1.45f, OSK_KEY_CHAR},
	{"ض", "ْ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ص", "ٌ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ث", "ٍ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ق", "ً", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ف", "ُ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"غ", "ِ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ع", "َ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ه", "ّ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"خ", "]", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ح", "[", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ج", "}", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"چ", "{", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"پ", "|", 0, false, 0, false, 1.35f, OSK_KEY_UTF8},
	{NULL, NULL, 0, false, 0, false, 0, 0},
};

static const struct osk_key ROW_FA_2[OSK_MAX_COLS] = {
	{"Caps", "Caps", 0, false, 0, false, 1.75f, OSK_KEY_CAPS},
	{"ش", "ؤ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"س", "ئ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ی", "ي", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ب", "إ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ل", "أ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ا", "آ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ت", "ة", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ن", "»", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"م", "«", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ک", ":", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"گ", "؛", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"Enter", "Enter", KEY_ENTER, false, KEY_ENTER, false, 2.05f, OSK_KEY_CHAR},
	{NULL, NULL, 0, false, 0, false, 0, 0},
};

static const struct osk_key ROW_FA_3_ARROWS[OSK_MAX_COLS] = {
	{"Shift", "Shift", 0, false, 0, false, 2.1f, OSK_KEY_SHIFT},
	{"ظ", "ك", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ط", "ٓ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ز", "ژ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ر", "ٰ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ذ", "‌", 0, false, 0, false, 1.0f, OSK_KEY_UTF8}, /* Shift = ZWNJ */
	{"د", "ٔ", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"ئ", "ء", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"و", "،", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{".", "؟", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"/", "\\", 0, false, 0, false, 1.0f, OSK_KEY_UTF8},
	{"↑", "↑", KEY_UP, false, KEY_UP, false, 1.1f, OSK_KEY_CHAR},
	{"Shift", "Shift", 0, false, 0, false, 1.6f, OSK_KEY_SHIFT},
	{NULL, NULL, 0, false, 0, false, 0, 0},
};

static const struct osk_key ROW_SYM_1[OSK_MAX_COLS] = {
	{"Tab", "Tab", KEY_TAB, false, KEY_TAB, true, 1.45f, OSK_KEY_CHAR},
	{"!", "!", KEY_1, true, KEY_1, true, 1.0f, OSK_KEY_CHAR},
	{"@", "@", KEY_2, true, KEY_2, true, 1.0f, OSK_KEY_CHAR},
	{"#", "#", KEY_3, true, KEY_3, true, 1.0f, OSK_KEY_CHAR},
	{"$", "$", KEY_4, true, KEY_4, true, 1.0f, OSK_KEY_CHAR},
	{"%", "%", KEY_5, true, KEY_5, true, 1.0f, OSK_KEY_CHAR},
	{"^", "^", KEY_6, true, KEY_6, true, 1.0f, OSK_KEY_CHAR},
	{"&", "&", KEY_7, true, KEY_7, true, 1.0f, OSK_KEY_CHAR},
	{"*", "*", KEY_8, true, KEY_8, true, 1.0f, OSK_KEY_CHAR},
	{"(", "(", KEY_9, true, KEY_9, true, 1.0f, OSK_KEY_CHAR},
	{")", ")", KEY_0, true, KEY_0, true, 1.0f, OSK_KEY_CHAR},
	{"_", "_", KEY_MINUS, true, KEY_MINUS, true, 1.0f, OSK_KEY_CHAR},
	{"+", "+", KEY_EQUAL, true, KEY_EQUAL, true, 1.0f, OSK_KEY_CHAR},
	{"Bksp", "Bksp", KEY_BACKSPACE, false, KEY_BACKSPACE, false, 1.35f, OSK_KEY_CHAR},
	{NULL, NULL, 0, false, 0, false, 0, 0},
};

static const struct osk_key ROW_BOTTOM_ARROWS[OSK_MAX_COLS] = {
	{"Ctrl",  "Ctrl",  KEY_LEFTCTRL, false, 0, false, 1.2f, OSK_KEY_CTRL},
	{"Super", "Super", KEY_LEFTMETA, false, 0, false, 1.1f, OSK_KEY_SUPER},
	{"Alt",   "Alt",   KEY_LEFTALT,  false, 0, false, 1.0f, OSK_KEY_ALT},
	{"EN/FA", "EN/FA", 0,            false, 0, false, 1.1f, OSK_KEY_LANG},
	{"SYM",   "ABC",   0,            false, 0, false, 1.0f, OSK_KEY_SYM},
	{"Space", "Space", KEY_SPACE,    false, 0, false, 4.9f, OSK_KEY_CHAR},
	{"←",     "←",     KEY_LEFT,     false, 0, false, 1.0f, OSK_KEY_CHAR},
	{"↓",     "↓",     KEY_DOWN,     false, 0, false, 1.0f, OSK_KEY_CHAR},
	{"→",     "→",     KEY_RIGHT,    false, 0, false, 1.0f, OSK_KEY_CHAR},
	{"PgUp",  "PgDn",  KEY_PAGEUP,   false, KEY_PAGEDOWN, false, 1.0f, OSK_KEY_CHAR},
	{NULL, NULL, 0, false, 0, false, 0, 0},
};

static const struct osk_key ROW_BOTTOM_NOARROWS[OSK_MAX_COLS] = {
	{"Ctrl",  "Ctrl",  KEY_LEFTCTRL, false, 0, false, 1.25f, OSK_KEY_CTRL},
	{"Super", "Super", KEY_LEFTMETA, false, 0, false, 1.15f, OSK_KEY_SUPER},
	{"Alt",   "Alt",   KEY_LEFTALT,  false, 0, false, 1.1f, OSK_KEY_ALT},
	{"EN/FA", "EN/FA", 0,            false, 0, false, 1.15f, OSK_KEY_LANG},
	{"SYM",   "ABC",   0,            false, 0, false, 1.1f, OSK_KEY_SYM},
	{"Space", "Space", KEY_SPACE,    false, 0, false, 6.2f, OSK_KEY_CHAR},
	{"←",     "←",     KEY_LEFT,     false, 0, false, 1.0f, OSK_KEY_CHAR},
	{"→",     "→",     KEY_RIGHT,    false, 0, false, 1.0f, OSK_KEY_CHAR},
	{NULL, NULL, 0, false, 0, false, 0, 0},
};

void il_osk_init(struct il_osk *osk)
{
	memset(osk, 0, sizeof(*osk));
	osk->pressed_row = -1;
	osk->pressed_col = -1;
}

static int collect_rows(const struct il_server *server,
		const struct osk_key *out_rows[OSK_MAX_ROWS])
{
	const struct il_config *cfg = &server->config;
	const struct il_osk *osk = &server->osk;
	int n = 0;

	if (cfg->osk_show_fn_row) {
		out_rows[n++] = ROW_FN;
	}
	if (cfg->osk_show_num_row) {
		out_rows[n++] = (osk->lang == 1) ? ROW_NUM_FA : ROW_NUM_EN;
	}
	if (osk->symbols) {
		out_rows[n++] = ROW_SYM_1;
		out_rows[n++] = ROW_QWERTY_2;
		out_rows[n++] = cfg->osk_show_arrows ? ROW_QWERTY_3_ARROWS : ROW_QWERTY_3_NOARROWS;
	} else if (osk->lang == 1) {
		out_rows[n++] = ROW_FA_1;
		out_rows[n++] = ROW_FA_2;
		out_rows[n++] = ROW_FA_3_ARROWS;
	} else {
		out_rows[n++] = ROW_QWERTY_1;
		out_rows[n++] = ROW_QWERTY_2;
		out_rows[n++] = cfg->osk_show_arrows ? ROW_QWERTY_3_ARROWS : ROW_QWERTY_3_NOARROWS;
	}
	out_rows[n++] = cfg->osk_show_arrows ? ROW_BOTTOM_ARROWS : ROW_BOTTOM_NOARROWS;
	return n;
}

static int count_row_cols(const struct osk_key *row)
{
	int n = 0;
	while (n < OSK_MAX_COLS && row[n].label != NULL) {
		n++;
	}
	return n;
}

int il_osk_height(int vp_w, int vp_h)
{
	(void)vp_w;
	int h = (vp_h >= 720) ? 290 : (int)(vp_h * 0.42);
	if (h < 200) h = 200;
	return h;
}

void il_osk_get_box(const struct il_server *server, int vp_w, int vp_h, struct wlr_box *out)
{
	const struct il_config *cfg = &server->config;
	bool portrait = (vp_h > vp_w);
	double wfrac = portrait ? cfg->osk_width_frac_portrait : cfg->osk_width_frac;
	double hpx = portrait ? cfg->osk_height_px_portrait : cfg->osk_height_px;
	if (wfrac < 0.35) wfrac = 0.35;
	if (wfrac > 1.0) wfrac = 1.0;

	int kw = (int)llround((double)vp_w * wfrac);
	int kh = (int)llround(hpx);
	if (kw < 360) kw = (vp_w < 360) ? vp_w : 360;
	if (kw > vp_w) kw = vp_w;
	if (kh < 170) kh = 170;
	if (kh > vp_h - 40) kh = vp_h - 40;

	int kx, ky;
	if (cfg->osk_floating && cfg->osk_x >= 0.0 && cfg->osk_y >= 0.0) {
		kx = (int)llround(cfg->osk_x);
		ky = (int)llround(cfg->osk_y);
	} else {
		kx = (vp_w - kw) / 2;
		ky = vp_h - kh;
	}
	if (kx < 0) kx = 0;
	if (ky < 0) ky = 0;
	if (kx + kw > vp_w) kx = vp_w - kw;
	if (ky + kh > vp_h) ky = vp_h - kh;

	*out = (struct wlr_box){ .x = kx, .y = ky, .width = kw, .height = kh };
}

static void compute_key_box(const struct il_server *server, const struct wlr_box *kb,
		int nrows, const struct osk_key *row, int r, int c, struct wlr_box *out)
{
	(void)server;
	int pad_x = 10;
	int pad_y = 6;
	int gap = 5;
	double body_y = (double)(kb->y + OSK_BAR_H);
	double body_h = (double)(kb->height - OSK_BAR_H);
	double row_h = (body_h - pad_y * 2 - gap * (nrows - 1)) / (double)nrows;

	int ncols = count_row_cols(row);
	float total_w = 0.0f;
	for (int i = 0; i < ncols; i++) {
		total_w += row[i].weight;
	}
	double avail_w = (double)kb->width - pad_x * 2 - gap * (ncols - 1);
	double x = (double)(kb->x + pad_x);
	for (int i = 0; i < c; i++) {
		x += avail_w * ((double)row[i].weight / (double)total_w) + gap;
	}
	double kw = avail_w * ((double)row[c].weight / (double)total_w);
	double ky = body_y + pad_y + (double)r * (row_h + gap);

	out->x = (int)llround(x);
	out->y = (int)llround(ky);
	out->width = (int)llround(kw);
	out->height = (int)llround(row_h);
}

static void send_key_press(struct il_server *server, uint32_t keycode,
		bool use_shift, uint32_t time_msec)
{
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
	if (!kb) {
		return;
	}
	struct il_osk *osk = &server->osk;
	uint32_t depressed = 0;
	if (use_shift) depressed |= (1u << 0);
	if (osk->ctrl) depressed |= (1u << 2);
	if (osk->alt) depressed |= (1u << 3);
	if (osk->super) depressed |= (1u << 6);

	struct wlr_keyboard_modifiers prev_mods = kb->modifiers;
	struct wlr_keyboard_modifiers mods = prev_mods;
	mods.depressed = depressed;
	if (depressed != 0) {
		wlr_seat_keyboard_notify_modifiers(server->seat, &mods);
	}
	wlr_seat_keyboard_notify_key(server->seat, time_msec, keycode,
			WL_KEYBOARD_KEY_STATE_PRESSED);
	wlr_seat_keyboard_notify_key(server->seat, time_msec + 1, keycode,
			WL_KEYBOARD_KEY_STATE_RELEASED);
	if (depressed != 0) {
		wlr_seat_keyboard_notify_modifiers(server->seat, &prev_mods);
	}
}

static bool route_to_island_rename(struct il_server *server, const char *utf8,
		uint32_t keycode)
{
	struct il_canvas *c = &server->canvas;
	if (c->editing_bookmark < 0 || c->editing_bookmark >= IL_CANVAS_MAX_BOOKMARKS) {
		return false;
	}
	if (keycode == KEY_ESC) {
		c->editing_bookmark = -1;
		c->edit_buf[0] = '\0';
		il_osk_builtin_close(server);
		il_outputs_damage_all(server);
		return true;
	}
	if (keycode == KEY_ENTER) {
		if (c->edit_buf[0] != '\0') {
			snprintf(c->bookmarks[c->editing_bookmark].name,
					sizeof(c->bookmarks[0].name), "%s", c->edit_buf);
			il_persistence_mark_dirty(server);
		}
		c->editing_bookmark = -1;
		c->edit_buf[0] = '\0';
		il_osk_builtin_close(server);
		il_outputs_damage_all(server);
		return true;
	}
	if (keycode == KEY_BACKSPACE) {
		size_t len = strlen(c->edit_buf);
		while (len > 0 && ((unsigned char)c->edit_buf[len - 1] & 0xc0) == 0x80) len--;
		if (len > 0) len--;
		c->edit_buf[len] = '\0';
		il_outputs_damage_all(server);
		return true;
	}
	if (utf8 && utf8[0]) {
		const char *ins = (strcmp(utf8, "Space") == 0) ? " " : utf8;
		size_t cur = strlen(c->edit_buf);
		size_t add = strlen(ins);
		if (cur + add < sizeof(c->edit_buf)) {
			memcpy(c->edit_buf + cur, ins, add + 1);
			il_outputs_damage_all(server);
		}
		return true;
	}
	return true;
}

static void emit_utf8_text(struct il_server *server, const char *utf8,
		uint32_t time_msec)
{
	if (!utf8 || !utf8[0]) {
		return;
	}
	if (route_to_island_rename(server, utf8, 0)) {
		return;
	}
	if (server->launcher.open) {
		il_launcher_handle_key(server, 0, utf8, strlen(utf8));
		return;
	}
	if (il_network_panel_handle_osk_key(server, utf8, 0)) {
		return;
	}
	if (il_text_input_commit_string(server, utf8)) {
		return;
	}
	/* Fallback for ASCII single-byte characters when client ignores text-input-v3 */
	if (utf8[0] > 0 && utf8[1] == '\0') {
		send_key_press(server, KEY_SPACE, false, time_msec);
	}
}

void il_osk_builtin_toggle(struct il_server *server)
{
	struct il_osk *osk = &server->osk;
	osk->open = !osk->open;
	osk->pressed_row = -1;
	osk->pressed_col = -1;
	osk->drag_mode = IL_OSK_DRAG_NONE;
	osk->lang = server->config.osk_lang;

	struct il_output *output = il_output_primary(server);
	if (output) {
		int vp_w, vp_h;
		il_output_logical_size(output, &vp_w, &vp_h);
		struct wlr_box kb;
		il_osk_get_box(server, vp_w, vp_h, &kb);
		il_osk_notify_visibility(server, osk->open, osk->open ? kb.height : 0);
	}
	il_outputs_damage_all(server);
}

void il_osk_builtin_close(struct il_server *server)
{
	if (server->osk.open) {
		server->osk.open = false;
		server->osk.drag_mode = IL_OSK_DRAG_NONE;
		il_osk_notify_visibility(server, false, 0);
		il_outputs_damage_all(server);
	}
}

static void clear_one_shot_mods(struct il_osk *osk)
{
	osk->shift = false;
	osk->ctrl = false;
	osk->alt = false;
	osk->super = false;
}

static void activate_key(struct il_server *server, const struct osk_key *k,
		uint32_t time_msec)
{
	struct il_osk *osk = &server->osk;
	bool upper = (osk->shift != osk->caps);

	switch (k->kind) {
	case OSK_KEY_HIDE:
		il_osk_builtin_close(server);
		return;
	case OSK_KEY_SHIFT:
		osk->shift = !osk->shift;
		il_outputs_damage_all(server);
		return;
	case OSK_KEY_CAPS:
		osk->caps = !osk->caps;
		il_outputs_damage_all(server);
		return;
	case OSK_KEY_CTRL:
		osk->ctrl = !osk->ctrl;
		il_outputs_damage_all(server);
		return;
	case OSK_KEY_SUPER:
		osk->super = !osk->super;
		il_outputs_damage_all(server);
		return;
	case OSK_KEY_ALT:
		osk->alt = !osk->alt;
		il_outputs_damage_all(server);
		return;
	case OSK_KEY_SYM:
		osk->symbols = !osk->symbols;
		il_outputs_damage_all(server);
		return;
	case OSK_KEY_LANG:
		osk->lang = (osk->lang == 0) ? 1 : 0;
		server->config.osk_lang = osk->lang;
		osk->symbols = false;
		il_config_save(&server->config);
		il_outputs_damage_all(server);
		return;
	case OSK_KEY_UTF8: {
		const char *lbl = (osk->shift && k->shift_label) ? k->shift_label : k->label;
		emit_utf8_text(server, lbl, time_msec);
		if (osk->shift) osk->shift = false;
		il_outputs_damage_all(server);
		return;
	}
	case OSK_KEY_CHAR: {
		bool is_alpha = (k->label && k->label[0] >= 'a' && k->label[0] <= 'z' && k->label[1] == '\0');
		bool use_sh = is_alpha ? upper : osk->shift;
		uint32_t code = (use_sh && k->shift_keycode) ? k->shift_keycode : k->keycode;
		bool need_sh = use_sh ? k->shift_need_shift : k->need_shift;
		const char *lbl = (use_sh && k->shift_label) ? k->shift_label : k->label;

		if (server->canvas.editing_bookmark >= 0) {
			if (route_to_island_rename(server,
						(code == KEY_BACKSPACE || code == KEY_ENTER || code == KEY_ESC) ? NULL : lbl,
						code)) {
				clear_one_shot_mods(osk);
				return;
			}
		}
		if (server->launcher.open) {
			uint32_t sym = 0;
			const char *u = NULL;
			size_t ulen = 0;
			if (code == KEY_BACKSPACE) sym = XKB_KEY_BackSpace;
			else if (code == KEY_ENTER) sym = XKB_KEY_Return;
			else if (code == KEY_ESC) sym = XKB_KEY_Escape;
			else if (code == KEY_SPACE) { u = " "; ulen = 1; }
			else if (lbl && strlen(lbl) == 1) { u = lbl; ulen = 1; }
			il_launcher_handle_key(server, sym, u, ulen);
			clear_one_shot_mods(osk);
			return;
		}
		if (il_network_panel_handle_osk_key(server, lbl, code)) {
			clear_one_shot_mods(osk);
			return;
		}
		send_key_press(server, code, need_sh, time_msec);
		clear_one_shot_mods(osk);
		il_outputs_damage_all(server);
		return;
	}
	}
}

bool il_osk_handle_touch_down(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy, uint32_t time_msec)
{
	(void)time_msec;
	struct il_osk *osk = &server->osk;
	if (!osk->open) {
		return false;
	}
	struct wlr_box kb;
	il_osk_get_box(server, vp_w, vp_h, &kb);
	if (sx < kb.x || sx > kb.x + kb.width || sy < kb.y || sy > kb.y + kb.height) {
		return false;
	}

	/* Top handle bar: EN/FA button, Drag grip, Dock button, Hide button */
	if (sy <= (double)(kb.y + OSK_BAR_H)) {
		if (sx <= (double)(kb.x + 68)) {
			osk->lang = (osk->lang == 0) ? 1 : 0;
			server->config.osk_lang = osk->lang;
			osk->symbols = false;
			il_config_save(&server->config);
			il_outputs_damage_all(server);
			return true;
		}
		if (sx >= (double)(kb.x + kb.width - 52)) {
			il_osk_builtin_close(server);
			return true;
		}
		if (sx >= (double)(kb.x + kb.width - 110)) {
			server->config.osk_floating = false;
			server->config.osk_x = -1.0;
			server->config.osk_y = -1.0;
			il_config_save(&server->config);
			il_outputs_damage_all(server);
			return true;
		}
		osk->drag_mode = IL_OSK_DRAG_MOVE;
		osk->drag_start_sx = sx;
		osk->drag_start_sy = sy;
		osk->drag_orig_x = (double)kb.x;
		osk->drag_orig_y = (double)kb.y;
		return true;
	}

	/* Bottom-right corner resize grip */
	if (sx >= (double)(kb.x + kb.width - 28) && sy >= (double)(kb.y + kb.height - 28)) {
		osk->drag_mode = IL_OSK_DRAG_RESIZE;
		osk->drag_start_sx = sx;
		osk->drag_start_sy = sy;
		osk->drag_orig_w = (double)kb.width;
		osk->drag_orig_h = (double)kb.height;
		return true;
	}

	const struct osk_key *rows[OSK_MAX_ROWS];
	int nrows = collect_rows(server, rows);
	for (int r = 0; r < nrows; r++) {
		int ncols = count_row_cols(rows[r]);
		for (int c = 0; c < ncols; c++) {
			struct wlr_box b;
			compute_key_box(server, &kb, nrows, rows[r], r, c, &b);
			if (sx >= b.x && sx <= b.x + b.width && sy >= b.y && sy <= b.y + b.height) {
				osk->pressed_row = r;
				osk->pressed_col = c;
				il_outputs_damage_all(server);
				return true;
			}
		}
	}
	return true;
}

bool il_osk_handle_touch_motion(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_osk *osk = &server->osk;
	if (!osk->open || osk->drag_mode == IL_OSK_DRAG_NONE) {
		return false;
	}
	struct il_config *cfg = &server->config;
	if (osk->drag_mode == IL_OSK_DRAG_MOVE) {
		struct wlr_box cur;
		il_osk_get_box(server, vp_w, vp_h, &cur);
		double nx = osk->drag_orig_x + (sx - osk->drag_start_sx);
		double ny = osk->drag_orig_y + (sy - osk->drag_start_sy);
		double max_x = (double)((vp_w > cur.width) ? (vp_w - cur.width) : 0);
		double max_y = (double)((vp_h > cur.height) ? (vp_h - cur.height) : 0);
		if (nx < 0.0) nx = 0.0;
		if (ny < 0.0) ny = 0.0;
		if (nx > max_x) nx = max_x;
		if (ny > max_y) ny = max_y;
		cfg->osk_floating = true;
		cfg->osk_x = nx;
		cfg->osk_y = ny;
		il_outputs_damage_all(server);
		return true;
	}
	if (osk->drag_mode == IL_OSK_DRAG_RESIZE) {
		bool portrait = (vp_h > vp_w);
		double nw = osk->drag_orig_w + (sx - osk->drag_start_sx);
		double nh = osk->drag_orig_h + (sy - osk->drag_start_sy);
		if (nw < 380.0) nw = 380.0;
		if (nw > (double)vp_w) nw = (double)vp_w;
		if (nh < 170.0) nh = 170.0;
		if (nh > (double)(vp_h - 40)) nh = (double)(vp_h - 40);
		if (portrait) {
			cfg->osk_width_frac_portrait = nw / (double)vp_w;
			cfg->osk_height_px_portrait = nh;
		} else {
			cfg->osk_width_frac = nw / (double)vp_w;
			cfg->osk_height_px = nh;
		}
		il_outputs_damage_all(server);
		return true;
	}
	return false;
}

bool il_osk_handle_touch_up(struct il_server *server, uint32_t time_msec)
{
	struct il_osk *osk = &server->osk;
	if (!osk->open) {
		return false;
	}
	if (osk->drag_mode != IL_OSK_DRAG_NONE) {
		osk->drag_mode = IL_OSK_DRAG_NONE;
		il_config_save(&server->config);
		return true;
	}
	if (osk->pressed_row >= 0 && osk->pressed_col >= 0) {
		const struct osk_key *rows[OSK_MAX_ROWS];
		int nrows = collect_rows(server, rows);
		if (osk->pressed_row < nrows) {
			int ncols = count_row_cols(rows[osk->pressed_row]);
			if (osk->pressed_col < ncols) {
				activate_key(server, &rows[osk->pressed_row][osk->pressed_col], time_msec);
			}
		}
	}
	osk->pressed_row = -1;
	osk->pressed_col = -1;
	il_outputs_damage_all(server);
	return true;
}

bool il_osk_handle_click(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy, uint32_t time_msec)
{
	if (!il_osk_handle_touch_down(server, vp_w, vp_h, sx, sy, time_msec)) {
		return false;
	}
	return il_osk_handle_touch_up(server, time_msec);
}

void il_osk_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h)
{
	struct il_server *server = output->server;
	struct il_osk *osk = &server->osk;
	if (!osk->open) {
		return;
	}

	const struct il_config *cfg = &server->config;
	struct wlr_box kb;
	il_osk_get_box(server, vp_w, vp_h, &kb);
	float op = (float)cfg->osk_opacity;
	struct il_color acc = cfg->accent_color;
	struct il_color bg = cfg->osk_bg_color;
	struct il_color kc = cfg->osk_key_color;

	il_render_add_rect(pass, output->wlr_output, kb.x, kb.y, kb.width, kb.height,
			(struct wlr_render_color){bg.r, bg.g, bg.b, op});
	il_render_add_outline(pass, output->wlr_output, kb.x, kb.y, kb.width, kb.height, 1.5,
			(struct wlr_render_color){acc.r * 0.65f, acc.g * 0.65f, acc.b * 0.65f, 0.85f * op});

	/* Top handle bar */
	float bar_r = (bg.r > 0.5f) ? (bg.r - 0.05f) : (bg.r + 0.03f);
	float bar_g = (bg.g > 0.5f) ? (bg.g - 0.05f) : (bg.g + 0.03f);
	float bar_b = (bg.b > 0.5f) ? (bg.b - 0.05f) : (bg.b + 0.04f);
	if (bar_r < 0.0f) bar_r = 0.0f; if (bar_r > 1.0f) bar_r = 1.0f;
	if (bar_g < 0.0f) bar_g = 0.0f; if (bar_g > 1.0f) bar_g = 1.0f;
	if (bar_b < 0.0f) bar_b = 0.0f; if (bar_b > 1.0f) bar_b = 1.0f;
	bool light_bg = (0.299f * bg.r + 0.587f * bg.g + 0.114f * bg.b) > 0.55f;
	bool light_key = (0.299f * kc.r + 0.587f * kc.g + 0.114f * kc.b) > 0.55f;
	struct wlr_render_color key_fg = light_key
		? (struct wlr_render_color){0.14f, 0.14f, 0.16f, 1.0f}
		: (struct wlr_render_color){0.94f, 0.96f, 1.0f, 1.0f};
	struct wlr_render_color bar_fg = light_bg
		? (struct wlr_render_color){0.22f, 0.22f, 0.26f, 0.92f}
		: (struct wlr_render_color){0.74f, 0.80f, 0.90f, 0.95f};

	il_render_add_rect(pass, output->wlr_output, kb.x, kb.y, kb.width, OSK_BAR_H,
			(struct wlr_render_color){bar_r, bar_g, bar_b, op});
	il_render_add_rect(pass, output->wlr_output,
			kb.x + (kb.width - 72.0) * 0.5, kb.y + 11.5, 72.0, 5.0,
			(struct wlr_render_color){0.55f, 0.62f, 0.74f, 0.75f * op});

	const char *lang_lbl = (osk->lang == 1) ? "FA" : "EN";
	il_font_draw_bold(pass, output->wlr_output, lang_lbl,
			kb.x + 16.0, kb.y + 8.5, 1.35, 50.0,
			(struct wlr_render_color){acc.r, acc.g, acc.b, 1.0f});
	il_font_draw(pass, output->wlr_output, "DOCK",
			kb.x + kb.width - 102.0, kb.y + 9.0, 1.25, 48.0, bar_fg);
	il_font_draw_bold(pass, output->wlr_output, "×",
			kb.x + kb.width - 30.0, kb.y + 7.0, 1.65, 24.0,
			(struct wlr_render_color){0.92f, 0.42f, 0.46f, 0.96f});

	const struct osk_key *rows[OSK_MAX_ROWS];
	int nrows = collect_rows(server, rows);
	struct wlr_box preview_box = {0};
	const char *preview_lbl = NULL;

	for (int r = 0; r < nrows; r++) {
		int ncols = count_row_cols(rows[r]);
		for (int c = 0; c < ncols; c++) {
			const struct osk_key *k = &rows[r][c];
			struct wlr_box b;
			compute_key_box(server, &kb, nrows, rows[r], r, c, &b);

			bool pressed = (r == osk->pressed_row && c == osk->pressed_col);
			bool latched =
				(k->kind == OSK_KEY_SHIFT && osk->shift) ||
				(k->kind == OSK_KEY_CAPS && osk->caps) ||
				(k->kind == OSK_KEY_CTRL && osk->ctrl) ||
				(k->kind == OSK_KEY_SUPER && osk->super) ||
				(k->kind == OSK_KEY_ALT && osk->alt) ||
				(k->kind == OSK_KEY_SYM && osk->symbols) ||
				(k->kind == OSK_KEY_LANG && osk->lang == 1);

			struct wlr_render_color col = pressed
				? (struct wlr_render_color){acc.r * 0.65f, acc.g * 0.65f, acc.b * 0.65f, 0.98f}
				: latched
					? (struct wlr_render_color){acc.r * 0.35f, acc.g * 0.35f, acc.b * 0.35f, 0.95f * op}
					: (k->kind == OSK_KEY_CHAR || k->kind == OSK_KEY_UTF8)
						? (struct wlr_render_color){kc.r, kc.g, kc.b, op}
						: (struct wlr_render_color){kc.r * 0.78f, kc.g * 0.78f, kc.b * 0.82f, op};

			il_render_add_rect(pass, output->wlr_output, b.x, b.y, b.width, b.height, col);
			il_render_add_outline(pass, output->wlr_output, b.x, b.y, b.width, b.height, 1.0,
					(pressed || latched)
						? (struct wlr_render_color){acc.r, acc.g, acc.b, 0.95f}
						: (struct wlr_render_color){0.26f, 0.32f, 0.44f, 0.55f * op});

			bool is_alpha = (k->label && k->label[0] >= 'a' && k->label[0] <= 'z' && k->label[1] == '\0');
			bool show_sh = is_alpha ? (osk->shift != osk->caps) : osk->shift;
			const char *lbl = (show_sh && k->shift_label) ? k->shift_label : k->label;
			if (k->kind == OSK_KEY_LANG) {
				lbl = (osk->lang == 1) ? "فارسی" : "EN";
			}

			double fpx = (strlen(lbl) > 2 && k->kind != OSK_KEY_UTF8) ? 1.35 : 1.7;
			if (b.height < 36) fpx *= 0.88;
			double tw = il_font_measure_width(lbl, fpx);
			double lh = il_font_line_height(fpx);
			double y_nudge = (k->kind == OSK_KEY_UTF8) ? -1.0 : 2.0;
			il_font_draw(pass, output->wlr_output, lbl,
					b.x + (b.width - tw) * 0.5,
					b.y + (b.height - lh) * 0.5 + y_nudge,
					fpx, b.width - 4.0,
					(pressed || latched)
						? (struct wlr_render_color){0.98f, 0.99f, 1.0f, 1.0f}
						: key_fg);

			if (pressed && cfg->osk_key_preview &&
			    (k->kind == OSK_KEY_CHAR || k->kind == OSK_KEY_UTF8) &&
			    k->keycode != KEY_SPACE) {
				preview_box = b;
				preview_lbl = lbl;
			}
		}
	}

	/* Resize corner indicator */
	il_render_add_rect(pass, output->wlr_output,
			kb.x + kb.width - 14.0, kb.y + kb.height - 6.0, 10.0, 3.0,
			(struct wlr_render_color){acc.r, acc.g, acc.b, 0.80f});
	il_render_add_rect(pass, output->wlr_output,
			kb.x + kb.width - 6.0, kb.y + kb.height - 14.0, 3.0, 10.0,
			(struct wlr_render_color){acc.r, acc.g, acc.b, 0.80f});

	/* Touch magnifying key preview bubble */
	if (preview_lbl) {
		double pw = fmax(48.0, (double)preview_box.width * 1.15);
		double ph = 52.0;
		double px = preview_box.x + (preview_box.width - pw) * 0.5;
		double py = preview_box.y - ph - 6.0;
		if (py < 4.0) py = preview_box.y + preview_box.height + 6.0;
		il_render_add_rect(pass, output->wlr_output, px, py, pw, ph,
				(struct wlr_render_color){0.18f, 0.22f, 0.32f, 0.98f});
		il_render_add_outline(pass, output->wlr_output, px, py, pw, ph, 1.8,
				(struct wlr_render_color){acc.r, acc.g, acc.b, 0.98f});
		double tw = il_font_measure_width(preview_lbl, 2.3);
		double plh = il_font_line_height(2.3);
		il_font_draw_bold(pass, output->wlr_output, preview_lbl,
				px + (pw - tw) * 0.5, py + (ph - plh) * 0.5 + 1.5, 2.3, pw - 8.0,
				(struct wlr_render_color){0.98f, 0.99f, 1.0f, 1.0f});
	}
}
