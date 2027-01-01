/* See LICENSE file for copyright and license details. */
#include <errno.h>
#include <ctype.h>
#include <dirent.h>
#include <poll.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#define MAX(A, B)             ((A) > (B) ? (A) : (B))
#define MIN(A, B)             ((A) < (B) ? (A) : (B))
#define LENGTH(X)             (sizeof (X) / sizeof (X)[0])

#include "drwl.h"
#include "bufpool.h"
#include "xdg-activation-v1-protocol.h"
#include "wlr-layer-shell-unstable-v1-protocol.h"

#define TEXTW(X)              (drwl_font_getwidth(drw, (X)) + lrpad)

enum { SchemeNorm, SchemeSel }; /* color schemes */

struct item {
	char *text;
	char *matchtext;
	struct item *left, *right;
};

static struct {
	struct wl_keyboard *wl_keyboard;
	struct xkb_context *xkb_context;
	struct xkb_keymap *xkb_keymap;
	struct xkb_state *xkb_state;

	struct {
		int delay;
		int period;
		int active;
		struct timespec deadline;
		enum wl_keyboard_key_state key_state;
		xkb_keysym_t sym;
	} repeat;

	int ctrl, alt;
} kbd = { .repeat.period = -1 };

static char text[BUFSIZ] = "";
static int bh, mw, mh;
static int inputw = 0, promptw;
static int32_t scale = 1;
static int lrpad; /* sum of left and right padding */
static size_t cursor;
static struct item *items = NULL;
static struct item *matches, *matchend;
static char **tokens;
static size_t token_capacity;
static struct item *prev, *curr, *next, *sel;
static int running = 0;
static int redraw_pending;

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_seat *seat;
static struct wl_shm *shm;
static struct wl_data_device_manager *data_device_manager;
static struct wl_data_device *data_device;
static struct wl_data_offer *data_offer;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct zwlr_layer_surface_v1 *layer_surface;
static struct xdg_activation_v1 *activation;
static struct wl_surface *surface;
static struct wl_registry *registry;
static Drwl *drw;
static BufPool pool;
static struct wl_callback *frame_callback;
/* default output supplied by compositor */
static struct wl_output *output = NULL; 

#include "config.h"

static int case_insensitive;

static void
noop()
{
	/*
	 * meow :3c
	 */
}

static void
die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);

	if (fmt[0] && fmt[strlen(fmt)-1] == ':') {
		fputc(' ', stderr);
		perror(NULL);
	} else {
		fputc('\n', stderr);
	}

	exit(EXIT_FAILURE);
}

static void
launch_command(const char *command, const char *token)
{
	pid_t pid;
	char *const argv[] = { (char *)command, NULL };

	pid = fork();
	if (pid < 0)
		die("fork:");
	if (pid == 0) {
		if (token && setenv("XDG_ACTIVATION_TOKEN", token, 1) < 0)
			_exit(126);
		execvp(command, argv);
		fprintf(stderr, "moth: execvp %s: %s\n", command, strerror(errno));
		_exit(127);
	}
	running = 0;
}

static void
activation_token_handle_done(void *data,
	struct xdg_activation_token_v1 *activation_token, const char *token)
{
	xdg_activation_token_v1_destroy(activation_token);
	launch_command(data, token);
}

static const struct xdg_activation_token_v1_listener activation_token_listener = {
	.done = activation_token_handle_done,
};

static int
exec_cmd(const char *text)
{
	struct xdg_activation_token_v1 *activation_token;

	if (!activation) {
		launch_command(text, NULL);
		return 0;
	}
	activation_token = xdg_activation_v1_get_activation_token(activation);
	if (!activation_token) {
		launch_command(text, NULL);
		return 0;
	}
	xdg_activation_token_v1_set_surface(activation_token, surface);
	if (xdg_activation_token_v1_add_listener(activation_token,
	    &activation_token_listener, (void *)text) < 0) {
		xdg_activation_token_v1_destroy(activation_token);
		launch_command(text, NULL);
		return 0;
	}
	xdg_activation_token_v1_commit(activation_token);
	return 0;
}

static void
parse_color(uint32_t *dest, const char *src)
{
	char *end;
	unsigned long long value;
	size_t len;

	if (*src == '#')
		src++;
	len = strlen(src);
	if (len != 6 && len != 8)
		die("bad color: %s", src);
	for (const char *p = src; *p; p++)
		if (!isxdigit((unsigned char)*p))
			die("bad color: %s", src);
	errno = 0;
	value = strtoull(src, &end, 16);
	if (errno || *end || value > UINT32_MAX)
		die("bad color: %s", src);
	*dest = (uint32_t)value;
	if (len == 6)
		*dest = (*dest << 8) | 0xFF;
}

static void
loadfonts(void)
{
	char fontattrs[32];

	if (scale <= 0 || scale > INT_MAX / 96)
		die("invalid output scale");
	if (drw->font)
		drwl_font_destroy(drw->font);
	snprintf(fontattrs, sizeof(fontattrs), "dpi=%d", 96 * scale);
	if (!(drwl_font_create(drw, LENGTH(fonts), fonts, fontattrs)))
		die("no fonts could be loaded");

	lrpad = drw->font->height;
	bh = drw->font->height + 2;
	mh = bh;
	promptw = (prompt && *prompt) ? TEXTW(prompt) - lrpad / 4 : 0;
	if (mw > 0)
		promptw = MIN(promptw, mw / 3);
}

static unsigned int
textw_clamp(const char *str, unsigned int n)
{
	unsigned int w = drwl_font_getwidth_clamp(drw, str, n) + lrpad;
	return MIN(w, n);
}

static void
appenditem(struct item *item, struct item **list, struct item **last)
{
	if (*last)
		(*last)->right = item;
	else
		*list = item;

	item->left = *last;
	item->right = NULL;
	*last = item;
}

static void
calcoffsets(void)
{
	int n;
	int64_t width;

	n = MAX(0, mw - (promptw + inputw + TEXTW("<") + TEXTW(">")));
	/* calculate which items will begin the next page and previous page */
	for (width = 0, next = curr; next; next = next->right)
		if ((width += textw_clamp(next->text, (unsigned int)n)) > n)
			break;
	for (width = 0, prev = curr; prev && prev->left; prev = prev->left)
		if ((width += textw_clamp(prev->left->text, (unsigned int)n)) > n)
			break;
}

static void
cleanup(void)
{
	size_t i;

	for (i = 0; items && items[i].text; ++i)
		free(items[i].text);
	free(items);
	free(tokens);
	tokens = NULL;
	token_capacity = 0;

	if (data_offer)
		wl_data_offer_destroy(data_offer);
	if (frame_callback)
		wl_callback_destroy(frame_callback);
	if (kbd.wl_keyboard) {
		if (wl_keyboard_get_version(kbd.wl_keyboard) >= 3)
			wl_keyboard_release(kbd.wl_keyboard);
		else
			wl_keyboard_destroy(kbd.wl_keyboard);
	}
	if (kbd.xkb_state)
		xkb_state_unref(kbd.xkb_state);
	if (kbd.xkb_keymap)
		xkb_keymap_unref(kbd.xkb_keymap);
	if (kbd.xkb_context)
		xkb_context_unref(kbd.xkb_context);

	bufpool_cleanup(&pool);
	if (drw) {
		drwl_setimage(drw, NULL);
		drwl_destroy(drw);
		drwl_fini();
	}
	if (data_device) {
		if (wl_data_device_get_version(data_device) >= 2)
			wl_data_device_release(data_device);
		else
			wl_data_device_destroy(data_device);
	}
	if (data_device_manager)
		wl_data_device_manager_destroy(data_device_manager);
	if (layer_surface)
		zwlr_layer_surface_v1_destroy(layer_surface);
	if (surface)
		wl_surface_destroy(surface);
	if (output) {
		if (wl_output_get_version(output) >= 3)
			wl_output_release(output);
		else
			wl_output_destroy(output);
	}
	if (seat)
		wl_seat_destroy(seat);
	if (layer_shell)
		zwlr_layer_shell_v1_destroy(layer_shell);
	if (activation)
		xdg_activation_v1_destroy(activation);
	if (shm)
		wl_shm_destroy(shm);
	if (compositor)
		wl_compositor_destroy(compositor);
	if (registry)
		wl_registry_destroy(registry);
	if (display)
		wl_display_disconnect(display);
}

static int
drawitem(struct item *item, int x, int y, int w)
{
	if (item == sel)
		drwl_setscheme(drw, colors[SchemeSel]);
	else
		drwl_setscheme(drw, colors[SchemeNorm]);

	return drwl_text(drw, x, y, w, bh, lrpad / 2, item->text, 0);
}

static void
drawmenu(void)
{
	unsigned int curpos;
	struct item *item;
	int x = 0, w;
	DrwBuf *buf;

	if (mw <= 0 || mh <= 0)
		return;
	errno = 0;
	if (!(buf = bufpool_getbuf(&pool, shm, mw, mh))) {
		if (errno == EAGAIN) {
			redraw_pending = 1;
			return;
		}
		die(errno ? "bufpool_getbuf:" : "no buffer available");
	}
	redraw_pending = 0;
	drwl_setimage(drw, buf->image);

	drwl_setscheme(drw, colors[SchemeNorm]);
	drwl_rect(drw, 0, 0, mw, mh, 1, 1);

	if (prompt && *prompt && x < mw) {
		drwl_setscheme(drw, colors[SchemeSel]);
		w = MIN(promptw, mw - x);
		x = drwl_text(drw, x, 0, w, bh, lrpad / 2, prompt, 0);
	}
	/* draw input field */
	w = matches ? MAX(0, MIN(inputw, mw - x)) : MAX(0, mw - x);
	drwl_setscheme(drw, colors[SchemeNorm]);
	drwl_text(drw, x, 0, w, bh, lrpad / 2, text, 0);

	curpos = TEXTW(text) - TEXTW(&text[cursor]);
	if ((curpos += lrpad / 2 - 1) < w) {
		drwl_setscheme(drw, colors[SchemeNorm]);
		drwl_rect(drw, x + curpos, (bh - drw->font->height) / 2 + 1,
			2, drw->font->height - 2, 1, 0);
	}

	if (matches) {
		int available;

		/* draw horizontal list */
		x += inputw;
		w = MIN((int)TEXTW("<"), MAX(0, mw - x));
		if (curr->left && w > 0) {
			drwl_setscheme(drw, colors[SchemeNorm]);
			drwl_text(drw, x, 0, w, bh, lrpad / 2, "<", 0);
		}
		x += w;
		available = MAX(0, mw - x - (int)TEXTW(">"));
		for (item = curr; item && item != next && available > 0;
		    item = item->right) {
			int itemw = textw_clamp(item->text, (unsigned int)available);
			if (itemw <= 0)
				break;
			x = drawitem(item, x, 0, itemw);
			available = MAX(0, mw - x - (int)TEXTW(">"));
		}
		if (next && mw >= (int)TEXTW(">")) {
			w = TEXTW(">");
			drwl_setscheme(drw, colors[SchemeNorm]);
			drwl_text(drw, mw - w, 0, w, bh, lrpad / 2, ">", 0);
		}
	}

	drwl_setimage(drw, NULL);
	if (wl_surface_get_version(surface) >= 3)
		wl_surface_set_buffer_scale(surface, scale);
	wl_surface_attach(surface, buf->wl_buf, 0, 0);
	if (wl_surface_get_version(surface) >= 4)
		wl_surface_damage_buffer(surface, 0, 0, mw, mh);
	else
		wl_surface_damage(surface, 0, 0, mw / scale, mh / scale);
	wl_surface_commit(surface);
}

static void
frame_callback_handle_done(void *data, struct wl_callback *callback,
		uint32_t time)
{
	wl_callback_destroy(frame_callback);
	frame_callback = NULL;
	if (running)
		drawmenu();
}

static const struct wl_callback_listener frame_callback_listener = {
	.done = frame_callback_handle_done,
};

static void
redraw()
{
	if (frame_callback)
		return;
	if (!(frame_callback = wl_surface_frame(surface)))
		die("wl_surface_frame failed");
	if (wl_callback_add_listener(frame_callback,
	    &frame_callback_listener, NULL) < 0) {
		wl_callback_destroy(frame_callback);
		frame_callback = NULL;
		die("wl_callback_add_listener failed");
	}
	wl_surface_commit(surface);
}

static void
match(void)
{
	char buf[sizeof text], query[sizeof text], *s;
	size_t i, tokc = 0, len, textsize;
	struct item *item, *lprefix, *lsubstr, *prefixend, *substrend;

	memcpy(buf, text, strlen(text) + 1);
	if (case_insensitive)
		for (s = buf; *s; s++)
			*s = tolower((unsigned char)*s);
	memcpy(query, buf, strlen(buf) + 1);

	/* Split the query once; reuse token storage across keystrokes. */
	for (s = strtok(buf, " "); s; s = strtok(NULL, " ")) {
		if (tokc == token_capacity) {
			size_t newcap;
			char **tmp;

			if (token_capacity > SIZE_MAX / 2)
				die("too many search tokens");
			newcap = token_capacity ? token_capacity * 2 : 8;
			if (newcap > SIZE_MAX / sizeof(*tokens))
				die("too many search tokens");
			if (!(tmp = realloc(tokens, newcap * sizeof(*tokens))))
				die("realloc:");
			tokens = tmp;
			token_capacity = newcap;
		}
		tokens[tokc++] = s;
	}
	len = tokc ? strlen(tokens[0]) : 0;
	textsize = strlen(text) + 1;

	matches = lprefix = lsubstr = matchend = prefixend = substrend = NULL;

	/*
	 * The common single-token case avoids an inner token loop for every
	 * command. Multi-token queries retain AND matching semantics.
	 */
	if (tokc <= 1) {
		for (item = items; item && item->text; item++) {
			const char *matchtext = item->matchtext ?
				item->matchtext : item->text;

			if (tokc && !strstr(matchtext, tokens[0]))
				continue;
			if (!tokc || !strncmp(query, matchtext, textsize))
				appenditem(item, &matches, &matchend);
			else if (!strncmp(tokens[0], matchtext, len))
				appenditem(item, &lprefix, &prefixend);
			else
				appenditem(item, &lsubstr, &substrend);
		}
	} else {
		for (item = items; item && item->text; item++) {
			const char *matchtext = item->matchtext ?
				item->matchtext : item->text;

			for (i = 0; i < tokc; i++)
				if (!strstr(matchtext, tokens[i]))
					break;
			if (i != tokc)
				continue;
			if (!strncmp(query, matchtext, textsize))
				appenditem(item, &matches, &matchend);
			else if (!strncmp(tokens[0], matchtext, len))
				appenditem(item, &lprefix, &prefixend);
			else
				appenditem(item, &lsubstr, &substrend);
		}
	}

	if (lprefix) {
		if (matches) {
			matchend->right = lprefix;
			lprefix->left = matchend;
		} else
			matches = lprefix;
		matchend = prefixend;
	}
	if (lsubstr) {
		if (matches) {
			matchend->right = lsubstr;
			lsubstr->left = matchend;
		} else
			matches = lsubstr;
		matchend = substrend;
	}
	curr = sel = matches;
	calcoffsets();
}
static void
insert(const char *str, ssize_t n)
{
	size_t len = strlen(text), count;

	if (cursor > len)
		return;
	if (n < 0) {
		size_t remove = (size_t)(-(n + 1)) + 1;

		if (remove > cursor)
			return;
		count = len - cursor + 1;
		memmove(text + cursor - remove, text + cursor, count);
		cursor -= remove;
	} else if (n > 0) {
		size_t add = (size_t)n;

		if (!str || add > sizeof(text) - 1 - len)
			return;
		count = len - cursor + 1;
		memmove(text + cursor + add, text + cursor, count);
		memcpy(text + cursor, str, add);
		cursor += add;
	}
	match();
}

static size_t
nextrune(int inc)
{
	ssize_t n;

	/* return location of next utf8 rune in the given direction (+1 or -1) */
	for (n = (ssize_t)cursor + inc;
	     n + inc >= 0 && (text[n] & 0xc0) == 0x80; n += inc)
		;
	return n;
}

static void
movewordedge(int dir)
{
	if (dir < 0) { /* move cursor to the start of the word*/
		while (cursor > 0 && strchr(worddelimiters, text[nextrune(-1)]))
			cursor = nextrune(-1);
		while (cursor > 0 && !strchr(worddelimiters, text[nextrune(-1)]))
			cursor = nextrune(-1);
	} else { /* move cursor to the end of the word */
		while (text[cursor] && strchr(worddelimiters, text[cursor]))
			cursor = nextrune(+1);
		while (text[cursor] && !strchr(worddelimiters, text[cursor]))
			cursor = nextrune(+1);
	}
}

static void
paste(void)
{
	int fds[2];
	ssize_t n;
	char buf[1024];

	if (!data_offer)
		return;

	if (pipe(fds) < 0)
		die("pipe:");

	wl_data_offer_receive(data_offer, "text/plain", fds[1]);
	close(fds[1]);

	if (wl_display_roundtrip(display) < 0) {
		close(fds[0]);
		die("clipboard roundtrip failed");
	}

	for (;;) {
		n = read(fds[0], buf, sizeof(buf));
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			die("read clipboard:");
		if (n == 0)
			break;
		insert(buf, n);
	}
	close(fds[0]);

	wl_data_offer_destroy(data_offer);
	data_offer = NULL;
}

static void
keyboard_keypress(enum wl_keyboard_key_state state, xkb_keysym_t sym)
{
	char buf[8];

	if (state != WL_KEYBOARD_KEY_STATE_PRESSED)
		return;

	if (kbd.ctrl) {
		switch (xkb_keysym_to_lower(sym)) {
		case XKB_KEY_b: sym = XKB_KEY_Left; break;
		case XKB_KEY_c: sym = XKB_KEY_Escape; break;
		case XKB_KEY_d: sym = XKB_KEY_Delete; break;
		case XKB_KEY_f: sym = XKB_KEY_Right; break;
		case XKB_KEY_g: sym = XKB_KEY_Escape; break;
		case XKB_KEY_h: sym = XKB_KEY_BackSpace; break;
		case XKB_KEY_j: /* fallthrough */
		case XKB_KEY_J: /* fallthrough */
		case XKB_KEY_m: /* fallthrough */
		case XKB_KEY_M: sym = XKB_KEY_Return; break;
		case XKB_KEY_n: sym = XKB_KEY_Down; break;
		case XKB_KEY_p: sym = XKB_KEY_Up; break;

		case XKB_KEY_v: /* paste from clipboard */
			paste();
			goto draw;
		case XKB_KEY_Left:
		case XKB_KEY_KP_Left:
			movewordedge(-1);
			goto draw;
		case XKB_KEY_Right:
		case XKB_KEY_KP_Right:
			movewordedge(+1);
			goto draw;
		case XKB_KEY_Return:
		case XKB_KEY_KP_Enter:
			break;
		case XKB_KEY_bracketleft:
			cleanup();
			exit(EXIT_FAILURE);
		default:
			return;
		}
	} else if (kbd.alt) {
		switch(sym) {
		case XKB_KEY_b:
			movewordedge(-1);
			goto draw;
		case XKB_KEY_f:
			movewordedge(+1);
			goto draw;
		case XKB_KEY_g: sym = XKB_KEY_Home;  break;
		case XKB_KEY_G: sym = XKB_KEY_End;   break;
		case XKB_KEY_h: sym = XKB_KEY_Up;    break;
		case XKB_KEY_j: sym = XKB_KEY_Next;  break;
		case XKB_KEY_k: sym = XKB_KEY_Prior; break;
		case XKB_KEY_l: sym = XKB_KEY_Down;  break;
		default:
			return;
		}
	}

	switch (sym) {
	case XKB_KEY_Delete:
	case XKB_KEY_KP_Delete:
		if (text[cursor] == '\0')
			return;
		cursor = nextrune(+1);
		/* fallthrough */
	case XKB_KEY_BackSpace:
		if (cursor == 0)
			return;
		insert(NULL, (ssize_t)nextrune(-1) - (ssize_t)cursor);
		break;
	case XKB_KEY_End:
	case XKB_KEY_KP_End:
		if (text[cursor] != '\0') {
			cursor = strlen(text);
			break;
		}
		if (next) {
			/* jump to end of list and position items in reverse */
			curr = matchend;
			calcoffsets();
			curr = prev;
			calcoffsets();
			while (next && (curr = curr->right))
				calcoffsets();
		}
		sel = matchend;
		break;
	case XKB_KEY_Escape:
		cleanup();
		exit(EXIT_FAILURE);
	case XKB_KEY_Home:
	case XKB_KEY_KP_Home:
		if (sel == matches) {
			cursor = 0;
			break;
		}
		sel = curr = matches;
		calcoffsets();
		break;
	case XKB_KEY_Left:
	case XKB_KEY_KP_Left:
		if (cursor > 0 && (!sel || !sel->left)) {
			cursor = nextrune(-1);
			break;
		}
		/* fallthrough */
	case XKB_KEY_Up:
	case XKB_KEY_KP_Up:
		if (sel && sel->left && (sel = sel->left)->right == curr) {
			curr = prev;
			calcoffsets();
		}
		break;
	case XKB_KEY_Next:
	case XKB_KEY_KP_Next:
		if (!next)
			return;
		sel = curr = next;
		calcoffsets();
		break;
	case XKB_KEY_Prior:
	case XKB_KEY_KP_Prior:
		if (!prev)
			return;
		sel = curr = prev;
		calcoffsets();
		break;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		if (sel)
			exec_cmd(sel->text);
		break;
	case XKB_KEY_Right:
	case XKB_KEY_KP_Right:
		if (text[cursor] != '\0') {
			cursor = nextrune(+1);
			break;
		}
		/* fallthrough */
	case XKB_KEY_Down:
	case XKB_KEY_KP_Down:
		if (sel && sel->right && (sel = sel->right) == next) {
			curr = next;
			calcoffsets();
		}
		break;
	default:
		if (xkb_keysym_to_utf8(sym, buf, 8))
			insert(buf, strnlen(buf, 8));
	}
draw:
	if (running)
		redraw();
}

static void
keyboard_handle_keymap(void *data, struct wl_keyboard *wl_keyboard,
		uint32_t format, int32_t fd, uint32_t size)
{
	char *map_shm;
	struct xkb_keymap *keymap;
	struct xkb_state *state;

	if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0) {
		close(fd);
		die("invalid keymap");
	}
	map_shm = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
	if (map_shm == MAP_FAILED) {
		close(fd);
		die("mmap:");
	}
	keymap = xkb_keymap_new_from_string(kbd.xkb_context, map_shm,
		XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map_shm, size);
	close(fd);
	if (!keymap)
		die("xkb_keymap_new_from_string failed");
	state = xkb_state_new(keymap);
	if (!state) {
		xkb_keymap_unref(keymap);
		die("xkb_state_new failed");
	}
	if (kbd.xkb_state)
		xkb_state_unref(kbd.xkb_state);
	if (kbd.xkb_keymap)
		xkb_keymap_unref(kbd.xkb_keymap);
	kbd.xkb_keymap = keymap;
	kbd.xkb_state = state;
}

static void
keyboard_handle_leave(void *data, struct wl_keyboard *wl_keyboard,
		uint32_t serial, struct wl_surface *surface)
{
	/*
	 * In dmenu(1), if the keyboard cannot be grabbed, it will
	 * immediately exit. This is done before dmenu is initialized,
	 * but can't be the same for Wayland. If a new layer surface
	 * wants keyboard, it will get keyboard, set_exclusivity doesn't
	 * seem to work.
	 */
	 die("lost keyboard");
}

static void
repeat_schedule(int delay)
{
	if (clock_gettime(CLOCK_MONOTONIC, &kbd.repeat.deadline) < 0)
		die("clock_gettime:");
	kbd.repeat.deadline.tv_sec += delay / 1000;
	kbd.repeat.deadline.tv_nsec += (delay % 1000) * 1000000L;
	if (kbd.repeat.deadline.tv_nsec >= 1000000000L) {
		kbd.repeat.deadline.tv_sec++;
		kbd.repeat.deadline.tv_nsec -= 1000000000L;
	}
	kbd.repeat.active = 1;
}

static int
repeat_timeout(void)
{
	struct timespec now;
	int64_t ms, sec, nsec;

	if (!kbd.repeat.active || kbd.repeat.period <= 0)
		return -1;
	if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
		die("clock_gettime:");
	sec = (int64_t)kbd.repeat.deadline.tv_sec - (int64_t)now.tv_sec;
	nsec = kbd.repeat.deadline.tv_nsec - now.tv_nsec;
	ms = sec * 1000 + nsec / 1000000;
	if (nsec > 0 && nsec % 1000000)
		ms++;
	if (ms <= 0)
		return 0;
	return ms > INT_MAX ? INT_MAX : (int)ms;
}

static void
keyboard_handle_key(void *data, struct wl_keyboard *wl_keyboard,
		uint32_t serial, uint32_t time, uint32_t key, uint32_t _key_state)
{
	enum wl_keyboard_key_state key_state = _key_state;
	xkb_keysym_t sym;

	if (!kbd.xkb_state)
		return;
	sym = xkb_state_key_get_one_sym(kbd.xkb_state, key + 8);
	keyboard_keypress(key_state, sym);
	if (key_state == WL_KEYBOARD_KEY_STATE_PRESSED &&
	    kbd.repeat.period > 0) {
		kbd.repeat.key_state = key_state;
		kbd.repeat.sym = sym;
		repeat_schedule(kbd.repeat.delay);
	} else {
		kbd.repeat.key_state = WL_KEYBOARD_KEY_STATE_RELEASED;
		kbd.repeat.active = 0;
	}
}

static void
keyboard_handle_modifiers(void *data, struct wl_keyboard *wl_keyboard,
		uint32_t serial, uint32_t mods_depressed,
		uint32_t mods_latched, uint32_t mods_locked, uint32_t group)
{
	/* 'modifiers' event may handle before 'keymap' event,
	 * but kbd.xkb_state needs 'keymap' event to get,
	 * so check the state and skip it when NULL. */
	if (!kbd.xkb_state)
		return;

	xkb_state_update_mask(kbd.xkb_state,
		mods_depressed, mods_latched, mods_locked, 0, 0, group);
	kbd.ctrl = xkb_state_mod_name_is_active(kbd.xkb_state,
		XKB_MOD_NAME_CTRL,
		XKB_STATE_MODS_DEPRESSED | XKB_STATE_MODS_LATCHED);
	kbd.alt = xkb_state_mod_name_is_active(kbd.xkb_state,
		XKB_MOD_NAME_ALT,
		XKB_STATE_MODS_DEPRESSED | XKB_STATE_MODS_LATCHED);
}

static void
keyboard_repeat(void)
{
	if (!kbd.repeat.active ||
	    kbd.repeat.key_state != WL_KEYBOARD_KEY_STATE_PRESSED ||
	    kbd.repeat.period <= 0)
		return;
	keyboard_keypress(kbd.repeat.key_state, kbd.repeat.sym);
	repeat_schedule(kbd.repeat.period);
}

static void
keyboard_handle_repeat_info(void *data, struct wl_keyboard *wl_keyboard,
		int32_t rate, int32_t delay)
{
	kbd.repeat.delay = MAX(0, delay);
	kbd.repeat.period = rate > 0 ? MAX(1, 1000 / rate) : -1;
	if (kbd.repeat.period < 0) {
		kbd.repeat.key_state = WL_KEYBOARD_KEY_STATE_RELEASED;
		kbd.repeat.active = 0;
	}
}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = keyboard_handle_keymap,
	.enter = noop,
	.leave = keyboard_handle_leave,
	.key = keyboard_handle_key,
	.modifiers = keyboard_handle_modifiers,
	.repeat_info = keyboard_handle_repeat_info,
};

static void
layer_surface_handle_configure(void *data, struct zwlr_layer_surface_v1 *layer_surface,
		uint32_t serial, uint32_t width, uint32_t height)
{
	int64_t new_width, new_height;

	zwlr_layer_surface_v1_ack_configure(layer_surface, serial);
	if (scale <= 0)
		scale = 1;
	new_width = (int64_t)width * scale;
	new_height = (int64_t)height * scale;
	if (new_width > INT_MAX || new_height > INT_MAX)
		die("layer surface dimensions are too large");
	if (mw == new_width && mh == new_height) {
		wl_surface_commit(surface);
		return;
	}

	mw = (int)new_width;
	mh = (int)new_height;
	inputw = mw / 3;
	promptw = MIN(promptw, mw / 3);
	match();
	drawmenu();
}

static void
layer_surface_handle_closed(void *data, struct zwlr_layer_surface_v1 *surface)
{
	running = 0;
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
	.configure = layer_surface_handle_configure,
	.closed = layer_surface_handle_closed,
};

static void 
surface_handle_preferred_scale(void *data,
	struct wl_surface *wl_surface, int32_t factor)
{
	if (factor <= 0 || scale == factor)
		return;
	scale = factor;
	loadfonts();

	/* the scale of the surface is only known after an initial draw, not before :( */
	zwlr_layer_surface_v1_set_size(layer_surface, 0, mh / scale);
	redraw();
}

static const struct wl_surface_listener surface_listener = {
	.enter = noop,
	.leave = noop,
	.preferred_buffer_scale = surface_handle_preferred_scale,
	.preferred_buffer_transform = noop,
};

static void
data_device_handle_selection(void *data, struct wl_data_device *data_device,
		struct wl_data_offer *_data_offer)
{
	if (data_offer)
		wl_data_offer_destroy(data_offer);

	data_offer = _data_offer;
}

static const struct wl_data_device_listener data_device_listener = {
	.data_offer = noop,
	.selection = data_device_handle_selection,
};

static void
output_handle_name(void *data, struct wl_output *wl_output, const char *name)
{
	if (output_name && !strcmp(name, output_name)) {
		output = wl_output;
	} else if (wl_output_get_version(wl_output) >= 3) {
		wl_output_release(wl_output);
	} else {
		wl_output_destroy(wl_output);
	}
}

static const struct wl_output_listener output_listener = {
	.geometry = noop,
	.mode = noop,
	.done = noop,
	.scale = noop,
	.name = output_handle_name,
	.description = noop,
};

static void
seat_handle_capabilities(void *data, struct wl_seat *wl_seat, enum wl_seat_capability caps)
{
	if (caps & WL_SEAT_CAPABILITY_KEYBOARD) {
		if (kbd.wl_keyboard)
			return;
		kbd.wl_keyboard = wl_seat_get_keyboard(wl_seat);
		if (!kbd.wl_keyboard)
			die("wl_seat_get_keyboard failed");
		if (!(kbd.xkb_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS)))
			die("xkb_context_new failed");
		kbd.repeat.active = 0;
		if (wl_keyboard_add_listener(kbd.wl_keyboard,
		    &keyboard_listener, NULL) < 0)
			die("wl_keyboard_add_listener failed");
		return;
	}

	kbd.repeat.active = 0;
	kbd.repeat.key_state = WL_KEYBOARD_KEY_STATE_RELEASED;
	kbd.ctrl = kbd.alt = 0;
	running = 0;
	if (kbd.wl_keyboard) {
		if (wl_keyboard_get_version(kbd.wl_keyboard) >= 3)
			wl_keyboard_release(kbd.wl_keyboard);
		else
			wl_keyboard_destroy(kbd.wl_keyboard);
		kbd.wl_keyboard = NULL;
	}
	if (kbd.xkb_state)
		xkb_state_unref(kbd.xkb_state);
	if (kbd.xkb_keymap)
		xkb_keymap_unref(kbd.xkb_keymap);
	if (kbd.xkb_context)
		xkb_context_unref(kbd.xkb_context);
	kbd.xkb_state = NULL;
	kbd.xkb_keymap = NULL;
	kbd.xkb_context = NULL;
}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_handle_capabilities,
	.name = noop,
};

static void
registry_handle_global(void *data, struct wl_registry *registry,
		uint32_t name, const char *interface, uint32_t version)
{
	if (!strcmp(interface, wl_compositor_interface.name))
		compositor = wl_registry_bind(registry, name, &wl_compositor_interface,
			MIN(version, 6));
	else if (!strcmp(interface, wl_shm_interface.name))
		shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
	else if (!strcmp(interface, zwlr_layer_shell_v1_interface.name))
		layer_shell = wl_registry_bind(registry, name,
			&zwlr_layer_shell_v1_interface, 1);
	else if (!strcmp(interface, wl_data_device_manager_interface.name))
		data_device_manager = wl_registry_bind(registry, name,
			&wl_data_device_manager_interface, MIN(version, 3));
	else if (!strcmp(interface, xdg_activation_v1_interface.name))
		activation = wl_registry_bind(registry, name, &xdg_activation_v1_interface, 1);
	else if (!strcmp(interface, wl_output_interface.name) && output_name) {
		struct wl_output *wl_output = wl_registry_bind(registry, name,
			&wl_output_interface, MIN(version, 4));
		if (!wl_output)
			die("wl_registry_bind wl_output failed");
		if (wl_output_add_listener(wl_output, &output_listener, NULL) < 0)
			die("wl_output_add_listener failed");
	} else if (!strcmp(interface, wl_seat_interface.name)) {
		seat = wl_registry_bind(registry, name, &wl_seat_interface,
			MIN(version, 4));
		if (!seat)
			die("wl_registry_bind wl_seat failed");
		if (wl_seat_add_listener(seat, &seat_listener, NULL) < 0)
			die("wl_seat_add_listener failed");
	}
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_handle_global,
	.global_remove = noop,
};

static int
compare_items(const void *a, const void *b)
{
	const struct item *left = a;
	const struct item *right = b;

	return strcmp(left->text, right->text);
}

static void
readpath(void)
{
	const char *env = getenv("PATH");
	char *pathlist, *cursor, *dir;
	size_t count = 0, capacity = 0, i, unique = 0;

	/* Match execvp's conventional search path when PATH is unset. */
	if (!(pathlist = strdup(env ? env : "/bin:/usr/bin")))
		die("strdup:");
	cursor = pathlist;

	/* Collect executable names without allocating full path strings. */
	while ((dir = strsep(&cursor, ":"))) {
		DIR *dp;
		struct dirent *entry;
		int dfd;

		dp = opendir(*dir ? dir : ".");
		if (!dp)
			continue;
		dfd = dirfd(dp);

		while ((entry = readdir(dp))) {
			struct stat st;
			struct item *item;

			if (entry->d_name[0] == '.')
				continue;
#if defined(DT_REG) && defined(DT_LNK) && defined(DT_UNKNOWN)
			if (entry->d_type == DT_REG) {
				/* Regular files need no metadata lookup. */
			} else if (entry->d_type == DT_LNK ||
			           entry->d_type == DT_UNKNOWN) {
				if (fstatat(dfd, entry->d_name, &st, 0) < 0 ||
				    !S_ISREG(st.st_mode))
					continue;
			} else {
				continue;
			}
#else
			if (fstatat(dfd, entry->d_name, &st, 0) < 0 ||
			    !S_ISREG(st.st_mode))
				continue;
#endif
			if (faccessat(dfd, entry->d_name, X_OK, 0) < 0)
				continue;

			if (count == capacity) {
				size_t newcap;

				if (capacity > (SIZE_MAX / sizeof(*items) - 1) / 2)
					die("too many PATH entries");
				newcap = capacity ? capacity * 2 : 256;
				if (!(items = realloc(items,
				    (newcap + 1) * sizeof(*items))))
					die("realloc:");
				capacity = newcap;
			}
			item = &items[count];
			*item = (struct item){0};
			if (case_insensitive) {
				char *p;
				size_t namelen = strlen(entry->d_name) + 1;

				if (namelen > SIZE_MAX / 2 ||
				    !(item->text = malloc(namelen * 2)))
					die("malloc:");
				item->matchtext = item->text + namelen;
				memcpy(item->text, entry->d_name, namelen);
				memcpy(item->matchtext, entry->d_name, namelen);
				for (p = item->matchtext; *p; p++)
					*p = tolower((unsigned char)*p);
			} else if (!(item->text = strdup(entry->d_name))) {
				die("strdup:");
			}
			count++;
		}
		closedir(dp);
	}
	free(pathlist);

	if (count > 1)
		qsort(items, count, sizeof(*items), compare_items);

	/* Remove duplicate command names. */
	for (i = 0; i < count; i++) {
		if (unique && !strcmp(items[unique - 1].text, items[i].text)) {
			free(items[i].text);
			continue;
		}
		if (unique != i)
			items[unique] = items[i];
		unique++;
	}
	if (!items && !(items = calloc(1, sizeof(*items))))
		die("calloc:");
	items[unique] = (struct item){0};
}

static void
run(void)
{
	struct pollfd pfd = {
		.fd = wl_display_get_fd(display),
		.events = POLLIN,
	};
	int ret;

	running = 1;
	while (running) {
		do {
			ret = wl_display_flush(display);
		} while (ret < 0 && errno == EINTR);
		if (ret < 0 && errno != EAGAIN)
			die("wl_display_flush:");
		pfd.events = POLLIN | (ret < 0 ? POLLOUT : 0);

		do {
			ret = poll(&pfd, 1, repeat_timeout());
		} while (ret < 0 && errno == EINTR);
		if (ret < 0)
			die("poll:");
		if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
			die("Wayland connection closed");
		if (pfd.revents & POLLIN)
			if (wl_display_dispatch(display) < 0)
				die("display dispatch failed");
		if (running && redraw_pending)
			drawmenu();
		if (running && repeat_timeout() == 0)
			keyboard_repeat();
	}
}
static void
setup(void)
{
	if (!(display = wl_display_connect(NULL)))
		die("failed to connect to wayland");

	registry = wl_display_get_registry(display);
	if (!registry)
		die("wl_display_get_registry failed");
	if (wl_registry_add_listener(registry, &registry_listener, NULL) < 0)
		die("wl_registry_add_listener failed");
	if (wl_display_roundtrip(display) < 0)
		die("Wayland registry roundtrip failed");
	if (wl_display_roundtrip(display) < 0)
		die("Wayland globals roundtrip failed");
	
	if (!compositor)
		die("wl_compositor not available");
	if (!shm)
		die("wl_shm not available");
	if (!layer_shell)
		die("layer_shell not available");
	if (!seat)
		die("wl_seat not available");
	if (!kbd.wl_keyboard)
		die("Wayland seat has no keyboard capability");
	if (output_name && !output)
		die("output %s not found (wl_output version 4 is required)", output_name);

	if (data_device_manager) {
		data_device = wl_data_device_manager_get_data_device(
			data_device_manager, seat);
		if (!data_device)
			die("cannot create Wayland data device");
		if (wl_data_device_add_listener(data_device, &data_device_listener, NULL) < 0)
			die("wl_data_device_add_listener failed");
	}

	if (!drwl_init())
		die("fcft_init failed");
	if (!(drw = drwl_create()))
		die("cannot create drwl drawing context");
	loadfonts();

	surface = wl_compositor_create_surface(compositor);
	if (!surface)
		die("wl_compositor_create_surface failed");
	if (wl_surface_add_listener(surface, &surface_listener, NULL) < 0)
		die("wl_surface_add_listener failed");

	layer_surface = zwlr_layer_shell_v1_get_layer_surface(layer_shell,
				surface, output, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "moth");
	if (!layer_surface)
		die("cannot create layer surface");
	zwlr_layer_surface_v1_set_size(layer_surface, 0, mh);
	zwlr_layer_surface_v1_set_anchor(layer_surface,
		ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_exclusive_zone(layer_surface, -1);
	zwlr_layer_surface_v1_set_keyboard_interactivity(layer_surface, 1);
	if (zwlr_layer_surface_v1_add_listener(layer_surface,
	    &layer_surface_listener, NULL) < 0)
		die("layer surface listener failed");

	wl_surface_commit(surface);
}

static void
usage(void)
{
	die("usage: moth [-iv] [-p prompt] [-f font] [-o output]\n"
	    "           [-nb color] [-nf color] [-sb color] [-sf color]");
}

static void
make_status(char *buf, size_t size)
{
	char volume[32] = "N/A", battery[32] = "N/A", clocktext[32] = "N/A";
	char line[128], *p;
	FILE *fp;
	double level;
	int capacity;
	time_t now;
	struct tm tm;

	if ((fp = popen("wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null", "r"))) {
		if (fgets(line, sizeof(line), fp)) {
			if (strstr(line, "[MUTED]"))
				snprintf(volume, sizeof(volume), "muted");
			else if ((p = strstr(line, "Volume:")) &&
			    sscanf(p + 7, "%lf", &level) == 1)
				snprintf(volume, sizeof(volume), "%.0f%%", level * 100.0);
		}
		pclose(fp);
	}
	if ((fp = fopen("/sys/class/power_supply/BAT0/capacity", "r"))) {
		if (fscanf(fp, "%d", &capacity) == 1 &&
		    capacity >= 0 && capacity <= 100)
			snprintf(battery, sizeof(battery), "%d%%", capacity);
		fclose(fp);
	}
	now = time(NULL);
	if (localtime_r(&now, &tm))
		strftime(clocktext, sizeof(clocktext), "%I:%M %p", &tm);
	snprintf(buf, size, "%s · %s · %s", volume, battery, clocktext);
}

int
main(int argc, char *argv[])
{
	int i;

	for (i = 1; i < argc; i++) {
		/* these options take no arguments */
		if (!strcmp(argv[i], "-v")) {
			puts("moth-"VERSION);
			exit(0);
		} else if (!strcmp(argv[i], "-i")) {
			case_insensitive = 1;
		} else if (i + 1 == argc)
			usage();
		else if (!strcmp(argv[i], "-o"))
			output_name = argv[++i];
		else if (!strcmp(argv[i], "-p"))
			prompt = argv[++i];
		else if (!strcmp(argv[i], "-f"))
			fonts[0] = argv[++i];
		else if (!strcmp(argv[i], "-nb"))
			parse_color(&colors[SchemeNorm][ColBg], argv[++i]);
		else if (!strcmp(argv[i], "-nf"))
			parse_color(&colors[SchemeNorm][ColFg], argv[++i]);
		else if (!strcmp(argv[i], "-sb"))
			parse_color(&colors[SchemeSel][ColBg], argv[++i]);
		else if (!strcmp(argv[i], "-sf"))
			parse_color(&colors[SchemeSel][ColFg], argv[++i]);
		else
			usage();
	}

	if (!prompt) {
		static char status[128];

		make_status(status, sizeof(status));
		prompt = status;
	}
	readpath();
#ifdef __OpenBSD__
	if (pledge("stdio rpath wpath cpath unix sendfd recvfd proc exec", NULL) == -1)
		die("pledge");
#endif
	setup();
	run();
	cleanup();

	return EXIT_SUCCESS;
}
