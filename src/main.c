#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#include "r2_tui_posix.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>

/* Terminal windows redraw every cell on each run, so the shared pool for
   recorded drawing has to hold several full screens. */
#define R2_TUI_CMD_POOL (2u << 20)
/* one event per input byte at most, so a whole read (a paste) fits; see in[] in main */
#define INPUT_MAX 256
#define R2_TUI_EVENT_QUEUE INPUT_MAX

#define R2_TUI_IMPLEMENTATION
#define R2_TUI_EDIT_IMPLEMENTATION
#include "r2_tui.h"
#include "r2_tui_edit.h"

#include "pty.h"
#include "vt.h"

#define MAX_COLS 400
#define MAX_ROWS 200

static uint8_t arena[R2_TUI_ARENA_SIZE(MAX_COLS, MAX_ROWS)];
static tui t;
static tui_posix p;
static int running = 1, quitting, windows, open_failed;

#define FS_NAME_MAX 128

/* the colours of a terminal's foreground and background */
#define TERM_FG TUI_BRIGHT_WHITE
#define TERM_BG TUI_BLUE
/* bytes read from one shell before the screen is redrawn */
#define TERM_READ_MAX 65536

typedef struct
{
    int used;
    tui_window *window;
    vt screen;
    pty_proc proc;
    /* text selected with the mouse: from the anchor to the other end, in cells */
    int sel_on, sel_drag;
    int sel_ax, sel_ay, sel_bx, sel_by;
    /* a press went to the program inside, so its drag and release go there too */
    int mouse_to_app;
} terminal_t;

static terminal_t terminals[R2_TUI_MAX_WINDOWS];

/* what was last selected: middle click pastes it */
#define CLIP_MAX 65536
static char clip[CLIP_MAX];
static size_t clip_len;

//////////////////////////////////////////////////////

enum
{
    kDialogNone,
    kDialogOpen,
    kDialogSaveAs,
    kDialogDiscard,
    kDialogMessage
};

static void show_message(const char *text);

static void desktop_ui(tui *tt, tui_window *w, void *user);
static void term_ui(tui *tt, tui_window *w, void *user);

static void desktop_menus(tui *tt);

//////////////////////////////////////////////////////
// Terminal

static void term_reply(void *user, const char *bytes, size_t n)
{
    terminal_t *term = user;
    pty_write(&term->proc, bytes, n);
}

static int term_open(tui *tt)
{
    terminal_t *term = 0;
    char title[R2_TUI_TITLE_MAX];
    int i;

    for (i = 0; i < R2_TUI_MAX_WINDOWS; i++)
    {
        if (!terminals[i].used)
        {
            term = &terminals[i];
            break;
        }
    }
    if (term == 0)
    {
        return -1;
    }
    if (vt_init(&term->screen, 80, 24, tui_rune_width, term_reply, term) != 0)
    {
        return -1;
    }
    if (pty_spawn(&term->proc, 80, 24, &p.saved) != 0)
    {
        vt_free(&term->screen);
        return -1;
    }
    snprintf(title, sizeof(title), "Terminal %d", ++windows);
    term->window = tui_window_open(tt, title, (tui_rect){-1, -1, 82, 26}, TUI_WIN_ASK_CLOSE, term_ui, term);
    if (term->window == 0)
    {
        pty_close(&term->proc);
        vt_free(&term->screen);
        return -1;
    }
    /* the slot may have held a terminal before: start with nothing selected */
    term->sel_on = term->sel_drag = term->mouse_to_app = 0;
    term->used = 1;
    return 0;
}

static void term_close(terminal_t *term)
{
    if (!term->used)
    {
        return;
    }
    pty_close(&term->proc);
    vt_free(&term->screen);
    tui_window_close(&t, term->window);
    term->used = 0;
    term->window = 0;
}

static size_t put_utf8(char *out, uint32_t ch)
{
    return utf8_encode(ch, (uint8_t *)out);
}

/* the bytes xterm sends for a key */
static size_t encode_key(const vt *screen, const tui_event *ev, char *out)
{
    static const char kCursor[] = "ABDCHF";                       /* Up Down Left Right Home End */
    static const int kTilde[] = {15, 17, 18, 19, 20, 21, 23, 24}; /* F5..F12 */
    unsigned mods = ev->mods;
    int code = 0;
    char final = 0;
    size_t n = 0;

    /* xterm's modifier parameter is 1 + shift(1) + alt(2) + ctrl(4), the TUI_MOD_* bits */
    switch (ev->key)
    {
    case TUI_KEY_RUNE:
        if (mods & TUI_MOD_ALT)
            out[n++] = 0x1B;
        if (mods & TUI_MOD_CTRL)
        {
            rune c = ev->ch;
            if (c >= 'a' && c <= 'z')
                out[n++] = (char)(c - 'a' + 1);
            else if (c >= '@' && c <= '_')
                out[n++] = (char)(c - '@');
            else if (c == ' ' || c == '2')
                out[n++] = 0;
            else if (c == '?' || c == '8')
                out[n++] = 0x7F;
            else
                n += put_utf8(out + n, c);
            return n;
        }
        return n + put_utf8(out + n, ev->ch);
    case TUI_KEY_ENTER:
        if (mods & TUI_MOD_ALT)
            out[n++] = 0x1B;
        out[n++] = '\r';
        return n;
    case TUI_KEY_TAB:
        if (mods & TUI_MOD_SHIFT)
            return (size_t)sprintf(out, "\x1B[Z");
        if (mods & TUI_MOD_ALT)
            out[n++] = 0x1B;
        out[n++] = '\t';
        return n;
    case TUI_KEY_BACKSPACE:
        if (mods & TUI_MOD_ALT)
            out[n++] = 0x1B;
        out[n++] = (mods & TUI_MOD_CTRL) ? 0x08 : 0x7F;
        return n;
    case TUI_KEY_ESC:
        if (mods & TUI_MOD_ALT)
            out[n++] = 0x1B;
        out[n++] = 0x1B;
        return n;
    case TUI_KEY_UP:
    case TUI_KEY_DOWN:
    case TUI_KEY_LEFT:
    case TUI_KEY_RIGHT:
    case TUI_KEY_HOME:
    case TUI_KEY_END:
        final = kCursor[ev->key - TUI_KEY_UP];
        break;
    case TUI_KEY_INSERT:
        code = 2;
        break;
    case TUI_KEY_DELETE:
        code = 3;
        break;
    case TUI_KEY_PGUP:
        code = 5;
        break;
    case TUI_KEY_PGDN:
        code = 6;
        break;
    default:
        if (ev->key >= TUI_KEY_F1 && ev->key < TUI_KEY_F1 + 4)
            final = (char)('P' + (ev->key - TUI_KEY_F1));
        else if (ev->key >= TUI_KEY_F1 + 4 && ev->key <= TUI_KEY_F12)
            code = kTilde[ev->key - TUI_KEY_F1 - 4];
        else
            return 0;
        break;
    }
    if (code)
    {
        if (mods)
            return (size_t)sprintf(out, "\x1B[%d;%u~", code, mods + 1);
        return (size_t)sprintf(out, "\x1B[%d~", code);
    }
    if (mods)
        return (size_t)sprintf(out, "\x1B[1;%u%c", mods + 1, final);
    /* application cursor mode only changes the arrows, Home and End */
    if (screen->app_cursor || (final >= 'P' && final <= 'S'))
        return (size_t)sprintf(out, "\x1BO%c", final);
    return (size_t)sprintf(out, "\x1B[%c", final);
}

/* a selected cell shows in reverse (so it stands out in colour or not) */
static tui_style cell_style(const vt_cell *c, int selected)
{
    unsigned fg = c->fg == VT_DEFAULT ? TERM_FG : c->fg;
    unsigned bg = c->bg == VT_DEFAULT ? TERM_BG : c->bg;
    /* VT_BOLD / UNDERLINE / REVERSE are the TUI_* bits */
    return TUI_STYLE(fg, bg, selected ? c->attr ^ TUI_REVERSE : c->attr);
}

static int is_plain_blank(const vt_cell *c)
{
    return (c->ch == 0 || c->ch == ' ') && c->mark == 0 && c->bg == VT_DEFAULT && c->attr == 0;
}

//////////////////////////////////////////////////////
// Selecting text with the mouse

/* the selection's first and last cell, in reading order */
static void sel_bounds(const terminal_t *term, int *sx, int *sy, int *ex, int *ey)
{
    int a = term->sel_ay * MAX_COLS + term->sel_ax, b = term->sel_by * MAX_COLS + term->sel_bx;
    if (a <= b)
    {
        *sx = term->sel_ax, *sy = term->sel_ay, *ex = term->sel_bx, *ey = term->sel_by;
    }
    else
    {
        *sx = term->sel_bx, *sy = term->sel_by, *ex = term->sel_ax, *ey = term->sel_ay;
    }
}

/* the columns of row y that are selected: 0 if none */
static int sel_row(const terminal_t *term, int y, int cols, int *x0, int *x1)
{
    int sx, sy, ex, ey;
    if (!term->sel_on)
        return 0;
    sel_bounds(term, &sx, &sy, &ex, &ey);
    if (y < sy || y > ey)
        return 0;
    *x0 = y == sy ? sx : 0;
    *x1 = y == ey ? ex : cols - 1;
    return 1;
}

/* part of a word for a double click: anything but spaces and brackets, so paths and URLs come whole */
static int is_word_char(uint32_t ch)
{
    static const char kBreak[] = " \t\"'`()[]{}<>|;,";
    size_t i;
    if (ch == 0)
        return 0;
    for (i = 0; kBreak[i]; i++)
    {
        if (ch == (uint32_t)kBreak[i])
            return 0;
    }
    return 1;
}

static const char kBase64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* Put clip on the system clipboard: OSC 52 asks the terminal tui runs in
   (iTerm2, kitty, WezTerm, Alacritty, foot, xterm with it allowed...),
   and on macOS pbcopy works where the terminal doesn't (Terminal.app). */
static void clip_publish(void)
{
    static char b64[(CLIP_MAX + 2) / 3 * 4 + 16];
    size_t i, n = 0;
    for (i = 0; i < clip_len; i += 3)
    {
        uint32_t v = (uint32_t)(uint8_t)clip[i] << 16;
        if (i + 1 < clip_len)
            v |= (uint32_t)(uint8_t)clip[i + 1] << 8;
        if (i + 2 < clip_len)
            v |= (uint8_t)clip[i + 2];
        b64[n++] = kBase64[(v >> 18) & 63];
        b64[n++] = kBase64[(v >> 12) & 63];
        b64[n++] = i + 1 < clip_len ? kBase64[(v >> 6) & 63] : '=';
        b64[n++] = i + 2 < clip_len ? kBase64[v & 63] : '=';
    }
    tui_posix_write_str("\x1B]52;c;");
    tui_posix_write(b64, n);
    tui_posix_write_str("\a");
#ifdef __APPLE__
    {
        FILE *pb = popen("pbcopy", "w");
        if (pb)
        {
            fwrite(clip, 1, clip_len, pb);
            pclose(pb);
        }
    }
#endif
}

/* copy the selected text: lines end in '\n', with their trailing blanks dropped */
static void sel_copy(const terminal_t *term)
{
    const vt *screen = &term->screen;
    int sx, sy, ex, ey, x, y;
    size_t n = 0;
    if (!term->sel_on)
        return;
    sel_bounds(term, &sx, &sy, &ex, &ey);
    for (y = sy; y <= ey && y < screen->rows; y++)
    {
        int x0 = y == sy ? sx : 0, x1 = y == ey ? ex : screen->cols - 1;
        size_t line_end;
        for (x = x0; x <= x1 && x < screen->cols && n + 16 < CLIP_MAX; x++)
        {
            const vt_cell *c = vt_cell_at(screen, x, y);
            if (c->ch == VT_CONT)
                continue;
            n += put_utf8(clip + n, c->ch ? c->ch : ' ');
            if (c->mark)
                n += put_utf8(clip + n, c->mark);
        }
        line_end = n;
        while (line_end > 0 && clip[line_end - 1] == ' ')
            line_end--;
        n = line_end;
        if (y < ey && n + 1 < CLIP_MAX)
            clip[n++] = '\n';
    }
    clip_len = n;
    if (clip_len > 0)
        clip_publish();
}

/* middle click: type the last selection into the shell, the way a paste arrives */
static void sel_paste(terminal_t *term)
{
    size_t i;
    if (clip_len == 0)
        return;
    if (term->screen.bracketed_paste)
        pty_write(&term->proc, "\x1B[200~", 6);
    for (i = 0; i < clip_len; i++)
    {
        char c = clip[i] == '\n' ? '\r' : clip[i];
        pty_write(&term->proc, &c, 1);
    }
    if (term->screen.bracketed_paste)
        pty_write(&term->proc, "\x1B[201~", 6);
}

/* the bytes xterm sends a program for a mouse event; 0 if its mode doesn't report this one */
static size_t encode_mouse(const vt *screen, const tui_event *ev, int x, int y, char *out)
{
    int b, up = ev->key == TUI_MOUSE_UP;
    switch (ev->key)
    {
    case TUI_MOUSE_DOWN:
    case TUI_MOUSE_UP:
        b = (int)ev->ch;
        break;
    case TUI_MOUSE_DRAG:
        if (screen->mouse_mode < 1002)
            return 0;
        b = (int)ev->ch + 32;
        break;
    case TUI_MOUSE_WHEEL_UP:
        b = 64;
        break;
    case TUI_MOUSE_WHEEL_DOWN:
        b = 65;
        break;
    default:
        return 0;
    }
    if (screen->mouse_mode == 9)
    {
        if (ev->key != TUI_MOUSE_DOWN)
            return 0; /* X10 mode: presses only, no modifiers */
    }
    else
    {
        b |= (ev->mods & TUI_MOD_ALT ? 8 : 0) | (ev->mods & TUI_MOD_CTRL ? 16 : 0);
    }
    if (screen->mouse_sgr)
        return (size_t)sprintf(out, "\x1B[<%d;%d;%d%c", b, x + 1, y + 1, up ? 'm' : 'M');
    if (up)
        b = (b & ~3) | 3; /* the old form can't say which button was let go */
    if (x + 33 > 255 || y + 33 > 255)
        return 0; /* too far right or down for the old form */
    return (size_t)sprintf(out, "\x1B[M%c%c%c", (char)(32 + b), (char)(33 + x), (char)(33 + y));
}

/* The mouse in a terminal window. A program that asked for the mouse
   (vim, htop, less --mouse) gets it, unless Shift is held. Otherwise the
   left button selects (drag; double click a word, triple click a line)
   and copies when let go, the middle button pastes, and the wheel scrolls
   full-screen programs with the arrow keys. */
static void term_mouse(terminal_t *term, const tui_event *ev, int cw, int ch)
{
    vt *screen = &term->screen;
    int cols = screen->cols < cw ? screen->cols : cw, rows = screen->rows < ch ? screen->rows : ch;
    int x = ev->x < 0 ? 0 : ev->x >= cols ? cols - 1 : ev->x;
    int y = ev->y < 0 ? 0 : ev->y >= rows ? rows - 1 : ev->y;
    int to_app = screen->mouse_mode && !(ev->mods & TUI_MOD_SHIFT);
    char buf[32];
    size_t n;

    if (cols <= 0 || rows <= 0)
        return;
    if (ev->key == TUI_MOUSE_WHEEL_UP || ev->key == TUI_MOUSE_WHEEL_DOWN)
    {
        if (to_app)
        {
            if ((n = encode_mouse(screen, ev, x, y, buf)) > 0)
                pty_write(&term->proc, buf, n);
        }
        else if (screen->alt_active)
        {
            /* no scrollback here, but less, man and friends scroll on the arrows */
            const char *arrow = ev->key == TUI_MOUSE_WHEEL_UP ? (screen->app_cursor ? "\x1BOA" : "\x1B[A")
                                                              : (screen->app_cursor ? "\x1BOB" : "\x1B[B");
            int i;
            for (i = 0; i < 3; i++)
                pty_write(&term->proc, arrow, 3);
        }
        return;
    }
    if (ev->key == TUI_MOUSE_DOWN && !term->sel_drag)
        term->mouse_to_app = to_app;
    if (term->mouse_to_app)
    {
        if ((n = encode_mouse(screen, ev, x, y, buf)) > 0)
            pty_write(&term->proc, buf, n);
        if (ev->key == TUI_MOUSE_UP)
            term->mouse_to_app = 0;
        return;
    }
    switch (ev->key)
    {
    case TUI_MOUSE_DOWN:
        if (ev->ch == 1)
        {
            sel_paste(term);
            return;
        }
        if (ev->ch != 0)
            return;
        if (ev->clicks >= 2)
        {
            const vt_cell *row = vt_cell_at(screen, 0, y);
            int x0 = x, x1 = x;
            if (ev->clicks == 3)
            {
                x0 = 0;
                x1 = cols - 1;
            }
            else if (is_word_char(row[x].ch) || row[x].ch == VT_CONT)
            {
                while (x0 > 0 && (is_word_char(row[x0 - 1].ch) || row[x0 - 1].ch == VT_CONT))
                    x0--;
                while (x1 + 1 < cols && (is_word_char(row[x1 + 1].ch) || row[x1 + 1].ch == VT_CONT))
                    x1++;
            }
            term->sel_ax = x0, term->sel_ay = y, term->sel_bx = x1, term->sel_by = y;
            term->sel_on = 1;
            term->sel_drag = 0;
            sel_copy(term);
            return;
        }
        term->sel_on = 0; /* a click on its own clears the selection */
        term->sel_drag = 1;
        term->sel_ax = term->sel_bx = x;
        term->sel_ay = term->sel_by = y;
        return;
    case TUI_MOUSE_DRAG:
        if (!term->sel_drag)
            return;
        term->sel_bx = x;
        term->sel_by = y;
        term->sel_on = 1;
        return;
    case TUI_MOUSE_UP:
        if (!term->sel_drag)
            return;
        term->sel_drag = 0;
        sel_copy(term);
        return;
    default:
        return;
    }
}

static void draw_screen(tui *tt, const terminal_t *term, int cw, int ch)
{
    static char line[MAX_COLS * 8 + 8];
    const vt *screen = &term->screen;
    int rows = screen->rows < ch ? screen->rows : ch;
    int cols = screen->cols < cw ? screen->cols : cw;
    int x, y;

    tui_fill(tt, (tui_rect){0, 0, cw, ch}, ' ', TUI_STYLE(TERM_FG, TERM_BG, 0));
    for (y = 0; y < rows; y++)
    {
        const vt_cell *row = vt_cell_at(screen, 0, y);
        int end = cols, s0 = 0, s1 = -1;
        while (end > 0 && is_plain_blank(&row[end - 1]))
        {
            end--;
        }
        /* the selection shows over blank cells too */
        if (sel_row(term, y, cols, &s0, &s1) && s1 + 1 > end)
        {
            end = s1 + 1 < cols ? s1 + 1 : cols;
        }
        /* one tui_text per run of cells in the same style */
        x = 0;
        while (x < end)
        {
            tui_style style = cell_style(&row[x], x >= s0 && x <= s1);
            int start = x;
            size_t len = 0;
            while (x < end && cell_style(&row[x], x >= s0 && x <= s1) == style)
            {
                const vt_cell *c = &row[x];
                if (c->ch != VT_CONT)
                {
                    len += put_utf8(line + len, c->ch ? c->ch : ' ');
                    if (c->mark)
                        len += put_utf8(line + len, c->mark);
                }
                else if (x == start || tui_rune_width(row[x - 1].ch) != 2)
                {
                    len += put_utf8(line + len, ' '); /* half of a wide character, cut off */
                }
                x++;
            }
            tui_text(tt, start, y, s8_from_bytes(line, (uint32_t)len), style);
        }
    }
    if (screen->cursor_visible && screen->x < cw && screen->y < ch)
    {
        tui_cursor(tt, screen->x, screen->y);
    }
}

static void term_ui(tui *tt, tui_window *w, void *user)
{
    terminal_t *term = user;
    const tui_event *ev;
    int cw, ch;

    if (tui_closing(tt))
    {
        term_close(term);
        return;
    }
    tui_size(tt, &cw, &ch);
    if (cw > 0 && ch > 0 && (cw != term->screen.cols || ch != term->screen.rows))
    {
        if (vt_resize(&term->screen, cw, ch) == 0)
        {
            pty_resize(&term->proc, cw, ch);
        }
        term->sel_on = term->sel_drag = 0;
    }
    if ((ev = tui_key(tt)) != 0)
    {
        char buf[32];
        size_t n = encode_key(&term->screen, ev, buf);
        if (n > 0)
        {
            pty_write(&term->proc, buf, n);
            tui_use_key(tt);
            term->sel_on = 0; /* typing moves on from what was selected */
        }
    }
    if ((ev = tui_mouse(tt)) != 0)
    {
        term_mouse(term, ev, cw, ch);
        tui_use_key(tt);
    }
    draw_screen(tt, term, cw, ch);
    tui_status(tt, " ~Ctrl+\\ N~ New Terminal  ~Ctrl+\\~ Commands  ~Ctrl+\\ Bksp~ Close"
                   "  ~Ctrl+]~ Search");
}

/* Read what the shells wrote. 1 if one of them has more waiting. */
static int term_pump(void)
{
    static uint8_t buf[16384];
    int more = 0, i;

    for (i = 0; i < R2_TUI_MAX_WINDOWS; i++)
    {
        terminal_t *term = &terminals[i];
        long total = 0, n = 0;
        if (!term->used)
        {
            continue;
        }
        while (total < TERM_READ_MAX && (n = pty_read(&term->proc, buf, sizeof(buf))) > 0)
        {
            vt_write(&term->screen, buf, (size_t)n);
            total += n;
        }
        if (total > 0)
        {
            tui_window_invalidate(&t, term->window);
            if (n > 0)
                more = 1;
        }
        if (term->screen.title_changed)
        {
            term->screen.title_changed = 0;
            if (term->screen.title[0])
                tui_window_set_title(&t, term->window, term->screen.title);
        }
        if (n < 0)
        {
            term_close(term); /* the shell exited */
        }
    }
    pty_reap();
    return more;
}

static void term_close_all(void)
{
    int i;
    for (i = 0; i < R2_TUI_MAX_WINDOWS; i++)
    {
        term_close(&terminals[i]);
    }
}

static void new_terminal(void)
{
    if (term_open(&t) != 0)
    {
        open_failed = 1;
        tui_window_invalidate(&t, &t.win[R2__TUI_DESKTOP]);
    }
}

//////////////////////////////////////////////////////

static void desktop_menus(tui *tt)
{
    static int about;

    tui_menu_begin(tt, "~F~ile");
    /* the shortcut is only shown: feed_input handles Ctrl+\ then N */
    if (tui_menu_item(tt, "~N~ew Terminal", "Ctrl+\\ N"))
    {
        new_terminal();
    }
    tui_menu_separator(tt);
    if (tui_menu_item(tt, "E~x~it", "Ctrl+Q"))
    {
        quitting = 1;
    }
    tui_menu_end(tt);

    tui_menu_begin(tt, "~H~elp");
    if (tui_menu_item(tt, "~A~bout", "F1"))
    {
        about = 1;
    }
    tui_menu_end(tt);

    if (open_failed && tui_message(tt, "Terminal", "Couldn't open another terminal.", TUI_MB_OK))
    {
        open_failed = 0;
    }
    if (about && tui_message(tt, "About",
                             "τūī - Terminal Window Manager \n   ___ \n  (o  "
                             ")> \n  ( @@) \n  /   \\ \n  ^^ ^^ ",
                             TUI_MB_OK))
    {
        about = 0;
    }
    if (quitting)
    {
        unsigned r = tui_message(tt, "Quit", "Leave τūī?", TUI_MB_YES | TUI_MB_NO);
        if (r == TUI_MB_YES)
        {
            running = 0;
        }
        if (r)
        {
            quitting = 0;
        }
    }
}

//////////////////////////////////////////////////////

// This is the default menus when something is not in focus.
// similar to finder in macOS
static void desktop_ui(tui *tt, tui_window *w, void *user)
{
    (void)w;
    (void)user;
    desktop_menus(tt);
    tui_status(tt, " ~Ctrl+\\ N~ New Terminal  ~Ctrl+\\~ Commands  ~Ctrl+]~ Search "
                   " ~Ctrl+Q~ Quit");
}

//////////////////////////////////////////////////////

static void resize(void)
{
    int cols, rows;
    if (tui_posix_size(&cols, &rows) != 0)
    {
        cols = 80, rows = 25;
    }
    tui_resize(&t, cols < MAX_COLS ? cols : MAX_COLS, rows < MAX_ROWS ? rows : MAX_ROWS);
}

/* Sleep until the keyboard or a shell has something, or ms pass. */
static void wait_input(int ms)
{
    fd_set in;
    struct timeval tv;
    int top = STDIN_FILENO, i;

    FD_ZERO(&in);
    FD_SET(STDIN_FILENO, &in);
    for (i = 0; i < R2_TUI_MAX_WINDOWS; i++)
    {
        if (terminals[i].used && terminals[i].proc.fd >= 0)
        {
            FD_SET(terminals[i].proc.fd, &in);
            if (terminals[i].proc.fd > top)
                top = terminals[i].proc.fd;
        }
    }
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    select(top + 1, &in, 0, 0, &tv);
}

/* Ctrl+\ is the window command prefix, and r2_tui only binds menus to the
   key after it, so catch N here: feed up to each Ctrl+\ and look at the
   next byte while the prefix is waiting for it. */
static void feed_input(const uint8_t *in, size_t n, uint32_t now)
{
    size_t i = 0;
    while (i < n)
    {
        size_t j = i;
        if (t.chord && t.in_len == 0 && (in[i] == 'n' || in[i] == 'N'))
        {
            t.chord = 0;
            t.compose_dirty = 1;
            new_terminal();
            i++;
            continue;
        }
        while (j < n && in[j] != 0x1C)
        {
            j++;
        }
        if (j < n)
        {
            j++;
        }
        tui_feed(&t, in + i, j - i, now);
        tui_update(&t, now);
        i = j;
    }
}

static void usage(FILE *to)
{
    fprintf(to, "usage: tui [--mono] [--mouse]\n"
                "  --mono   no colour: highlight with reverse video and underlines\n"
                "           (also on when NO_COLOR is set)\n"
                "  --mouse  use the mouse: menus, windows, and selecting text in a terminal\n"
                "           window (copies on release, middle click pastes). Your terminal's\n"
                "           own selection still works with its bypass key, usually Shift.\n");
}

int main(int argc, char **argv)
{
    uint8_t in[INPUT_MAX], out[4096];
    const char *no_color = getenv("NO_COLOR");
    int mono = no_color && no_color[0], mouse = 0, i;

    for (i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--mono") == 0)
            mono = 1;
        else if (strcmp(argv[i], "--mouse") == 0)
            mouse = 1;
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)
        {
            usage(stdout);
            return 0;
        }
        else
        {
            fprintf(stderr, "tui: unknown option %s\n", argv[i]);
            usage(stderr);
            return 2;
        }
    }

    if (tui_init(&t, arena, sizeof(arena), 80, 25) != 0)
    {
        return 1;
    }
    if (mono)
    {
        tui_set_mono(&t, 1);
    }
    tui_set_mouse(&t, mouse);

    if (tui_posix_open(&p) != 0)
    {
        fprintf(stderr, "tui: needs a terminal\n");
        return 1;
    }
    if (mouse)
    {
        tui_posix_mouse(1);
    }
    resize();

    tui_set_desktop(&t, desktop_ui, 0);

    while (running)
    {
        uint32_t now = tui_posix_now_ms();
        size_t n;
        int more;
        if (tui_posix_resized())
        {
            resize();
        }

        n = tui_posix_read(in, sizeof(in));

        feed_input(in, n, now);
        more = term_pump();
        tui_update(&t, now);

        while ((n = tui_render(&t, out, sizeof(out))) > 0)
        {
            tui_posix_write(out, n);
        }

        if (running)
        {
            /* wake for a lone ESC, the command prefix running out, or the next half of a menu blink */
            int ms = tui_timeout(&t);
            wait_input(more ? 0 : ms < 0 || ms > 1000 ? 1000 : ms);
        }
    }
    term_close_all();
    pty_reap();
    tui_posix_close(&p);
    return 0;
}
