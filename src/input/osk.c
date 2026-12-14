#include "infiniland/osk.h"
#include "infiniland/font.h"
#include "infiniland/output.h"
#include "infiniland/server.h"
#include "infiniland/text_input.h"

#include <linux/input-event-codes.h>
#include <math.h>
#include <string.h>
#include <wlr/render/pass.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/box.h>
#include <wlr/util/transform.h>

enum osk_key_kind {
	OSK_KEY_CHAR = 0,
	OSK_KEY_SHIFT,
	OSK_KEY_CTRL,
	OSK_KEY_ALT,
	OSK_KEY_SYM,
	OSK_KEY_HIDE,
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

#define OSK_ROWS 5
#define OSK_MAX_COLS 11

static const struct osk_key OSK_ALPHA[OSK_ROWS][OSK_MAX_COLS] = {
	/* Row 0: terminal / navigation bar */
	{
		{"ESC",  "ESC",  KEY_ESC,       false, 0, false, 1.0f, OSK_KEY_CHAR},
		{"TAB",  "TAB",  KEY_TAB,       false, 0, false, 1.0f, OSK_KEY_CHAR},
		{"CTRL", "CTRL", KEY_LEFTCTRL,  false, 0, false, 1.1f, OSK_KEY_CTRL},
		{"ALT",  "ALT",  KEY_LEFTALT,   false, 0, false, 1.0f, OSK_KEY_ALT},
		{"<",    "<",    KEY_LEFT,      false, 0, false, 0.9f, OSK_KEY_CHAR},
		{"v",    "v",    KEY_DOWN,      false, 0, false, 0.9f, OSK_KEY_CHAR},
		{"^",    "^",    KEY_UP,        false, 0, false, 0.9f, OSK_KEY_CHAR},
		{">",    ">",    KEY_RIGHT,     false, 0, false, 0.9f, OSK_KEY_CHAR},
		{"/",    "?",    KEY_SLASH,     false, KEY_SLASH, true, 0.9f, OSK_KEY_CHAR},
		{"HIDE", "HIDE", 0,             false, 0, false, 1.2f, OSK_KEY_HIDE},
		{NULL, NULL, 0, false, 0, false, 0, 0},
	},
	/* Row 1: numbers / shifted symbols */
	{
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
	},
	/* Row 2: QWERTY */
	{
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
		{"=", "+", KEY_EQUAL, false, KEY_EQUAL, true, 1.0f, OSK_KEY_CHAR},
	},
	/* Row 3: ASDF */
	{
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
	},
	/* Row 4: SHF + ZXCV + Space + Enter + Backspace */
	{
		{"SHF",   "SHF",   0,             false, 0, false, 1.3f, OSK_KEY_SHIFT},
		{"z",     "Z",     KEY_Z,         false, KEY_Z, true, 1.0f, OSK_KEY_CHAR},
		{"x",     "X",     KEY_X,         false, KEY_X, true, 1.0f, OSK_KEY_CHAR},
		{"c",     "C",     KEY_C,         false, KEY_C, true, 1.0f, OSK_KEY_CHAR},
		{"v",     "V",     KEY_V,         false, KEY_V, true, 1.0f, OSK_KEY_CHAR},
		{"b",     "B",     KEY_B,         false, KEY_B, true, 1.0f, OSK_KEY_CHAR},
		{"n",     "N",     KEY_N,         false, KEY_N, true, 1.0f, OSK_KEY_CHAR},
		{"m",     "M",     KEY_M,         false, KEY_M, true, 1.0f, OSK_KEY_CHAR},
		{".",     ">",     KEY_DOT,       false, KEY_DOT, true, 0.9f, OSK_KEY_CHAR},
		{"SPACE", "SPACE", KEY_SPACE,     false, KEY_SPACE, false, 2.2f, OSK_KEY_CHAR},
		{"BKSP",  "BKSP",  KEY_BACKSPACE, false, KEY_BACKSPACE, false, 1.3f, OSK_KEY_CHAR},
	},
};

/* Keep Enter easily reachable on row 3 or 4? Let's put ENTER right on row 2/3 or replace '=' with ENTER + add SYM! */
static const struct osk_key OSK_ALPHA_WITH_ENTER[OSK_ROWS][OSK_MAX_COLS] = {
	/* Row 0 */
	{
		{"ESC",  "ESC",  KEY_ESC,      false, 0, false, 1.0f, OSK_KEY_CHAR},
		{"TAB",  "TAB",  KEY_TAB,      false, 0, false, 1.0f, OSK_KEY_CHAR},
		{"CTRL", "CTRL", KEY_LEFTCTRL, false, 0, false, 1.1f, OSK_KEY_CTRL},
		{"ALT",  "ALT",  KEY_LEFTALT,  false, 0, false, 1.0f, OSK_KEY_ALT},
		{"SYM",  "ABC",  0,            false, 0, false, 1.0f, OSK_KEY_SYM},
		{"<",    "<",    KEY_LEFT,     false, 0, false, 0.85f, OSK_KEY_CHAR},
		{"v",    "v",    KEY_DOWN,     false, 0, false, 0.85f, OSK_KEY_CHAR},
		{"^",    "^",    KEY_UP,       false, 0, false, 0.85f, OSK_KEY_CHAR},
		{">",    ">",    KEY_RIGHT,    false, 0, false, 0.85f, OSK_KEY_CHAR},
		{"HIDE", "HIDE", 0,            false, 0, false, 1.15f, OSK_KEY_HIDE},
		{NULL, NULL, 0, false, 0, false, 0, 0},
	},
	/* Row 1 */
	{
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
		{"BKSP", "BKSP", KEY_BACKSPACE, false, KEY_BACKSPACE, false, 1.35f, OSK_KEY_CHAR},
	},
	/* Row 2 */
	{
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
		{"/", "?", KEY_SLASH, false, KEY_SLASH, true, 1.0f, OSK_KEY_CHAR},
	},
	/* Row 3 */
	{
		{"a", "A", KEY_A, false, KEY_A, true, 1.0f, OSK_KEY_CHAR},
		{"s", "S", KEY_S, false, KEY_S, true, 1.0f, OSK_KEY_CHAR},
		{"d", "D", KEY_D, false, KEY_D, true, 1.0f, OSK_KEY_CHAR},
		{"f", "F", KEY_F, false, KEY_F, true, 1.0f, OSK_KEY_CHAR},
		{"g", "G", KEY_G, false, KEY_G, true, 1.0f, OSK_KEY_CHAR},
		{"h", "H", KEY_H, false, KEY_H, true, 1.0f, OSK_KEY_CHAR},
		{"j", "J", KEY_J, false, KEY_J, true, 1.0f, OSK_KEY_CHAR},
		{"k", "K", KEY_K, false, KEY_K, true, 1.0f, OSK_KEY_CHAR},
		{"l", "L", KEY_L, false, KEY_L, true, 1.0f, OSK_KEY_CHAR},
		{"-", "_", KEY_MINUS, false, KEY_MINUS, true, 0.9f, OSK_KEY_CHAR},
		{"ENT", "ENT", KEY_ENTER, false, KEY_ENTER, false, 1.45f, OSK_KEY_CHAR},
	},
	/* Row 4 */
	{
		{"SHF",   "SHF",   0,         false, 0, false, 1.3f, OSK_KEY_SHIFT},
		{"z",     "Z",     KEY_Z,     false, KEY_Z, true, 1.0f, OSK_KEY_CHAR},
		{"x",     "X",     KEY_X,     false, KEY_X, true, 1.0f, OSK_KEY_CHAR},
		{"c",     "C",     KEY_C,     false, KEY_C, true, 1.0f, OSK_KEY_CHAR},
		{"v",     "V",     KEY_V,     false, KEY_V, true, 1.0f, OSK_KEY_CHAR},
		{"b",     "B",     KEY_B,     false, KEY_B, true, 1.0f, OSK_KEY_CHAR},
		{"n",     "N",     KEY_N,     false, KEY_N, true, 1.0f, OSK_KEY_CHAR},
		{"m",     "M",     KEY_M,     false, KEY_M, true, 1.0f, OSK_KEY_CHAR},
		{",",     "<",     KEY_COMMA, false, KEY_COMMA, true, 0.85f, OSK_KEY_CHAR},
		{".",     ">",     KEY_DOT,   false, KEY_DOT, true, 0.85f, OSK_KEY_CHAR},
		{"SPACE", "SPACE", KEY_SPACE, false, KEY_SPACE, false, 2.3f, OSK_KEY_CHAR},
	},
};

static const struct osk_key OSK_SYMS[OSK_ROWS][OSK_MAX_COLS] = {
	/* Row 0: same nav bar */
	{
		{"ESC",  "ESC",  KEY_ESC,      false, 0, false, 1.0f, OSK_KEY_CHAR},
		{"TAB",  "TAB",  KEY_TAB,      false, 0, false, 1.0f, OSK_KEY_CHAR},
		{"CTRL", "CTRL", KEY_LEFTCTRL, false, 0, false, 1.1f, OSK_KEY_CTRL},
		{"ALT",  "ALT",  KEY_LEFTALT,  false, 0, false, 1.0f, OSK_KEY_ALT},
		{"ABC",  "ABC",  0,            false, 0, false, 1.0f, OSK_KEY_SYM},
		{"<",    "<",    KEY_LEFT,     false, 0, false, 0.85f, OSK_KEY_CHAR},
		{"v",    "v",    KEY_DOWN,     false, 0, false, 0.85f, OSK_KEY_CHAR},
		{"^",    "^",    KEY_UP,       false, 0, false, 0.85f, OSK_KEY_CHAR},
		{">",    ">",    KEY_RIGHT,    false, 0, false, 0.85f, OSK_KEY_CHAR},
		{"HIDE", "HIDE", 0,            false, 0, false, 1.15f, OSK_KEY_HIDE},
		{NULL, NULL, 0, false, 0, false, 0, 0},
	},
	{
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
		{"BKSP", "BKSP", KEY_BACKSPACE, false, KEY_BACKSPACE, false, 1.35f, OSK_KEY_CHAR},
	},
	{
		{"`", "~", KEY_GRAVE,      false, KEY_GRAVE, true, 1.0f, OSK_KEY_CHAR},
		{"-", "_", KEY_MINUS,      false, KEY_MINUS, true, 1.0f, OSK_KEY_CHAR},
		{"=", "+", KEY_EQUAL,      false, KEY_EQUAL, true, 1.0f, OSK_KEY_CHAR},
		{"[", "{", KEY_LEFTBRACE,  false, KEY_LEFTBRACE, true, 1.0f, OSK_KEY_CHAR},
		{"]", "}", KEY_RIGHTBRACE, false, KEY_RIGHTBRACE, true, 1.0f, OSK_KEY_CHAR},
		{"\\", "|", KEY_BACKSLASH, false, KEY_BACKSLASH, true, 1.0f, OSK_KEY_CHAR},
		{";", ":", KEY_SEMICOLON,  false, KEY_SEMICOLON, true, 1.0f, OSK_KEY_CHAR},
		{"'", "\"", KEY_APOSTROPHE,false, KEY_APOSTROPHE, true, 1.0f, OSK_KEY_CHAR},
		{"/", "?", KEY_SLASH,      false, KEY_SLASH, true, 1.0f, OSK_KEY_CHAR},
		{NULL, NULL, 0, false, 0, false, 0, 0},
		{NULL, NULL, 0, false, 0, false, 0, 0},
	},
	{
		{"~", "~", KEY_GRAVE,      true, KEY_GRAVE, true, 1.0f, OSK_KEY_CHAR},
		{"_", "_", KEY_MINUS,      true, KEY_MINUS, true, 1.0f, OSK_KEY_CHAR},
		{"+", "+", KEY_EQUAL,      true, KEY_EQUAL, true, 1.0f, OSK_KEY_CHAR},
		{"{", "{", KEY_LEFTBRACE,  true, KEY_LEFTBRACE, true, 1.0f, OSK_KEY_CHAR},
		{"}", "}", KEY_RIGHTBRACE, true, KEY_RIGHTBRACE, true, 1.0f, OSK_KEY_CHAR},
		{"|", "|", KEY_BACKSLASH,  true, KEY_BACKSLASH, true, 1.0f, OSK_KEY_CHAR},
		{":", ":", KEY_SEMICOLON,  true, KEY_SEMICOLON, true, 1.0f, OSK_KEY_CHAR},
		{"\"", "\"", KEY_APOSTROPHE, true, KEY_APOSTROPHE, true, 1.0f, OSK_KEY_CHAR},
		{"ENT", "ENT", KEY_ENTER, false, KEY_ENTER, false, 2.0f, OSK_KEY_CHAR},
		{NULL, NULL, 0, false, 0, false, 0, 0},
		{NULL, NULL, 0, false, 0, false, 0, 0},
	},
	{
		{"SHF",   "SHF",   0,         false, 0, false, 1.3f, OSK_KEY_SHIFT},
		{",",     "<",     KEY_COMMA, false, KEY_COMMA, true, 1.0f, OSK_KEY_CHAR},
		{".",     ">",     KEY_DOT,   false, KEY_DOT, true, 1.0f, OSK_KEY_CHAR},
		{"?",     "?",     KEY_SLASH, true,  KEY_SLASH, true, 1.0f, OSK_KEY_CHAR},
		{"SPACE", "SPACE", KEY_SPACE, false, KEY_SPACE, false, 4.0f, OSK_KEY_CHAR},
		{NULL, NULL, 0, false, 0, false, 0, 0},
		{NULL, NULL, 0, false, 0, false, 0, 0},
		{NULL, NULL, 0, false, 0, false, 0, 0},
		{NULL, NULL, 0, false, 0, false, 0, 0},
		{NULL, NULL, 0, false, 0, false, 0, 0},
		{NULL, NULL, 0, false, 0, false, 0, 0},
	},
};

static struct wlr_box osk_to_buf(struct wlr_output *output,
		double lx, double ly, double lw, double lh)
{
	float scale = output->scale;
	int x1 = (int)floor(lx * scale);
	int y1 = (int)floor(ly * scale);
	int x2 = (int)ceil((lx + lw) * scale);
	int y2 = (int)ceil((ly + lh) * scale);

	struct wlr_box box = {
		.x = x1,
		.y = y1,
		.width = (x2 > x1) ? (x2 - x1) : 1,
		.height = (y2 > y1) ? (y2 - y1) : 1,
	};

	int trans_w, trans_h;
	wlr_output_transformed_resolution(output, &trans_w, &trans_h);
	enum wl_output_transform inv = wlr_output_transform_invert(output->transform);

	struct wlr_box out_box;
	wlr_box_transform(&out_box, &box, inv, trans_w, trans_h);
	return out_box;
}

static void add_rect(struct wlr_render_pass *pass, struct wlr_output *output,
		double lx, double ly, double lw, double lh, struct wlr_render_color col)
{
	if (lw <= 0.0 || lh <= 0.0) {
		return;
	}
	wlr_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
		.box = osk_to_buf(output, lx, ly, lw, lh),
		.color = col,
	});
}

void il_osk_init(struct il_osk *osk)
{
	memset(osk, 0, sizeof(*osk));
	osk->pressed_row = -1;
	osk->pressed_col = -1;
}

int il_osk_height(int vp_w, int vp_h)
{
	(void)vp_w;
	int h = (vp_h >= 720) ? 248 : (int)(vp_h * 0.36);
	if (h < 180) h = 180;
	return h;
}

static const struct osk_key *get_row(const struct il_osk *osk, int r, int *out_cols)
{
	const struct osk_key *row = osk->symbols ? OSK_SYMS[r] : OSK_ALPHA_WITH_ENTER[r];
	int n = 0;
	while (n < OSK_MAX_COLS && row[n].label != NULL) {
		n++;
	}
	*out_cols = n;
	return row;
}

static void compute_key_box(const struct il_osk *osk, int vp_w, int vp_h,
		int r, int c, struct wlr_box *out)
{
	int kb_h = il_osk_height(vp_w, vp_h);
	int top_y = vp_h - kb_h;
	int pad_x = 12;
	int pad_y = 8;
	int gap = 6;
	double row_h = ((double)kb_h - pad_y * 2 - gap * (OSK_ROWS - 1)) / (double)OSK_ROWS;

	int ncols = 0;
	const struct osk_key *row = get_row(osk, r, &ncols);
	float total_w = 0.0f;
	for (int i = 0; i < ncols; i++) {
		total_w += row[i].weight;
	}

	double avail_w = (double)vp_w - pad_x * 2 - gap * (ncols - 1);
	double x = (double)pad_x;
	for (int i = 0; i < c; i++) {
		x += avail_w * ((double)row[i].weight / (double)total_w) + gap;
	}
	double kw = avail_w * ((double)row[c].weight / (double)total_w);
	double ky = (double)top_y + pad_y + (double)r * (row_h + gap);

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
	if (use_shift) depressed |= (1u << 0); /* XKB Shift */
	if (osk->ctrl) depressed |= (1u << 2); /* XKB Control */
	if (osk->alt)  depressed |= (1u << 3); /* XKB Mod1/Alt */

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

void il_osk_builtin_toggle(struct il_server *server)
{
	struct il_osk *osk = &server->osk;
	osk->open = !osk->open;
	osk->pressed_row = -1;
	osk->pressed_col = -1;

	struct il_output *output = il_output_primary(server);
	if (output) {
		int vp_w, vp_h;
		il_output_logical_size(output, &vp_w, &vp_h);
		il_osk_notify_visibility(server, osk->open,
				osk->open ? il_osk_height(vp_w, vp_h) : 0);
	}
	il_outputs_damage_all(server);
}

void il_osk_builtin_close(struct il_server *server)
{
	if (server->osk.open) {
		server->osk.open = false;
		il_osk_notify_visibility(server, false, 0);
		il_outputs_damage_all(server);
	}
}

static bool hit_test_key(const struct il_osk *osk, int vp_w, int vp_h,
		double sx, double sy, int *out_r, int *out_c)
{
	int kb_h = il_osk_height(vp_w, vp_h);
	if (sy < (double)(vp_h - kb_h) || sy > (double)vp_h) {
		return false;
	}
	for (int r = 0; r < OSK_ROWS; r++) {
		int ncols = 0;
		get_row(osk, r, &ncols);
		for (int c = 0; c < ncols; c++) {
			struct wlr_box b;
			compute_key_box(osk, vp_w, vp_h, r, c, &b);
			if (sx >= b.x && sx <= b.x + b.width &&
			    sy >= b.y && sy <= b.y + b.height) {
				*out_r = r;
				*out_c = c;
				return true;
			}
		}
	}
	return true;
}

static void activate_key(struct il_server *server, int r, int c, uint32_t time_msec)
{
	struct il_osk *osk = &server->osk;
	if (r < 0 || r >= OSK_ROWS || c < 0) {
		return;
	}
	int ncols = 0;
	const struct osk_key *row = get_row(osk, r, &ncols);
	if (c >= ncols) {
		return;
	}
	const struct osk_key *k = &row[c];

	switch (k->kind) {
	case OSK_KEY_HIDE:
		il_osk_builtin_close(server);
		return;
	case OSK_KEY_SHIFT:
		osk->shift = !osk->shift;
		il_outputs_damage_all(server);
		return;
	case OSK_KEY_CTRL:
		osk->ctrl = !osk->ctrl;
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
	case OSK_KEY_CHAR: {
		uint32_t code = osk->shift && k->shift_keycode ? k->shift_keycode : k->keycode;
		bool need_sh = osk->shift ? k->shift_need_shift : k->need_shift;
		if (code != 0) {
			send_key_press(server, code, need_sh, time_msec);
		}
		if (osk->shift) osk->shift = false;
		if (osk->ctrl) osk->ctrl = false;
		if (osk->alt) osk->alt = false;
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
	int kb_h = il_osk_height(vp_w, vp_h);
	if (sy < (double)(vp_h - kb_h)) {
		return false;
	}
	int r = -1, c = -1;
	hit_test_key(osk, vp_w, vp_h, sx, sy, &r, &c);
	osk->pressed_row = r;
	osk->pressed_col = c;
	il_outputs_damage_all(server);
	return true;
}

bool il_osk_handle_touch_up(struct il_server *server, uint32_t time_msec)
{
	struct il_osk *osk = &server->osk;
	if (!osk->open) {
		return false;
	}
	int r = osk->pressed_row;
	int c = osk->pressed_col;
	osk->pressed_row = -1;
	osk->pressed_col = -1;
	if (r >= 0 && c >= 0) {
		activate_key(server, r, c, time_msec);
	}
	il_outputs_damage_all(server);
	return true;
}

bool il_osk_handle_click(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy, uint32_t time_msec)
{
	struct il_osk *osk = &server->osk;
	if (!osk->open) {
		return false;
	}
	int kb_h = il_osk_height(vp_w, vp_h);
	if (sy < (double)(vp_h - kb_h)) {
		return false;
	}
	int r = -1, c = -1;
	hit_test_key(osk, vp_w, vp_h, sx, sy, &r, &c);
	if (r >= 0 && c >= 0) {
		activate_key(server, r, c, time_msec);
	}
	return true;
}

void il_osk_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h)
{
	const struct il_osk *osk = &output->server->osk;
	if (!osk->open) {
		return;
	}

	int kb_h = il_osk_height(vp_w, vp_h);
	int top_y = vp_h - kb_h;

	add_rect(pass, output->wlr_output, 0.0, top_y, (double)vp_w, (double)kb_h,
			(struct wlr_render_color){0.055f, 0.068f, 0.095f, 0.96f});
	add_rect(pass, output->wlr_output, 0.0, top_y, (double)vp_w, 1.5,
			(struct wlr_render_color){0.28f, 0.35f, 0.48f, 0.95f});

	(void)OSK_ALPHA;
	for (int r = 0; r < OSK_ROWS; r++) {
		int ncols = 0;
		const struct osk_key *row = get_row(osk, r, &ncols);
		for (int c = 0; c < ncols; c++) {
			struct wlr_box b;
			compute_key_box(osk, vp_w, vp_h, r, c, &b);
			const struct osk_key *k = &row[c];

			bool pressed = (osk->pressed_row == r && osk->pressed_col == c);
			bool toggled = (k->kind == OSK_KEY_SHIFT && osk->shift) ||
			               (k->kind == OSK_KEY_CTRL && osk->ctrl) ||
			               (k->kind == OSK_KEY_ALT && osk->alt) ||
			               (k->kind == OSK_KEY_SYM && osk->symbols);

			struct wlr_render_color kbg = pressed
				? (struct wlr_render_color){0.30f, 0.56f, 0.96f, 0.95f}
				: (toggled
					? (struct wlr_render_color){0.20f, 0.45f, 0.52f, 0.95f}
					: ((k->kind != OSK_KEY_CHAR || k->keycode == KEY_ENTER)
						? (struct wlr_render_color){0.11f, 0.14f, 0.20f, 0.95f}
						: (struct wlr_render_color){0.15f, 0.19f, 0.27f, 0.95f}));

			add_rect(pass, output->wlr_output, b.x, b.y, b.width, b.height, kbg);
			add_rect(pass, output->wlr_output, b.x, b.y + b.height - 1.5, b.width, 1.5,
					(struct wlr_render_color){0.26f, 0.32f, 0.44f, 0.85f});

			const char *lbl = osk->shift ? k->shift_label : k->label;
			double fpx = (strlen(lbl) > 2) ? 1.5 : 2.1;
			double tw = il_font_measure_width(lbl, fpx);
			double tx = b.x + fmax(4.0, ((double)b.width - tw) * 0.5);
			double ty = b.y + ((double)b.height - 7.0 * fpx) * 0.5;
			il_font_draw(pass, output->wlr_output, lbl, tx, ty, fpx,
					(double)b.width - 8.0,
					(struct wlr_render_color){0.94f, 0.96f, 1.0f, 1.0f});
		}
	}
}
