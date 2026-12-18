#define _DEFAULT_SOURCE
#include "ui.h"

#include <ctype.h>
#include <ncurses.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define VIEW_MAX (8u * 1024 * 1024)

typedef struct {
    const char *key;
    const char *label;
    const char *short_label;
    int optional;
} Hint;

enum { CP_DIR = 1, CP_LINK, CP_SEL, CP_ERR, CP_ACTIVE, CP_OK, CP_KEY };

void ui_init(void)
{
    initscr();
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    curs_set(0);
    set_escdelay(25);
    timeout(100);
    if (has_colors()) {
        start_color();
        use_default_colors();
        init_pair(CP_DIR,    COLOR_BLUE,   -1);
        init_pair(CP_LINK,   COLOR_CYAN,   -1);
        init_pair(CP_SEL,    COLOR_BLACK,  COLOR_CYAN);
        init_pair(CP_ERR,    COLOR_RED,    -1);
        init_pair(CP_ACTIVE, COLOR_YELLOW, -1);
        init_pair(CP_OK,     COLOR_GREEN,  -1);
        init_pair(CP_KEY,    COLOR_BLACK,  COLOR_CYAN);
    }
}

void ui_shutdown(void)
{
    endwin();
}

static void perm_string(mode_t m, char out[10])
{
    const char *c = "rwxrwxrwx";
    for (int i = 0; i < 9; i++)
        out[i] = (m & (1 << (8 - i))) ? c[i] : '-';
    out[9] = '\0';
}

static void human_size(off_t sz, char *buf, size_t n)
{
    const char *u[] = { "B", "K", "M", "G", "T" };
    double v = (double)sz;
    int i = 0;
    while (v >= 1024 && i < 4) { v /= 1024; i++; }
    if (i == 0) snprintf(buf, n, "%lld%s", (long long)sz, u[i]);
    else        snprintf(buf, n, "%.1f%s", v, u[i]);
}

static int utf8_prefix(const char *s, int maxcols, int *cols)
{
    int i = 0, c = 0;
    while (s[i]) {
        if (((unsigned char)s[i] & 0xC0) != 0x80) {
            if (c == maxcols) break;
            c++;
        }
        i++;
    }
    *cols = c;
    return i;
}

static void draw_panel(Panel *p, int x, int w, int h, int active)
{

    if (active) attron(A_BOLD);
    mvaddch(0, x, ACS_ULCORNER);
    mvhline(0, x + 1, ACS_HLINE, w - 2);
    mvaddch(0, x + w - 1, ACS_URCORNER);
    mvvline(1, x, ACS_VLINE, h - 2);
    mvvline(1, x + w - 1, ACS_VLINE, h - 2);
    mvaddch(h - 1, x, ACS_LLCORNER);
    mvhline(h - 1, x + 1, ACS_HLINE, w - 2);
    mvaddch(h - 1, x + w - 1, ACS_LRCORNER);
    if (active) attroff(A_BOLD);

    int maxt = w - 6;
    const char *t = p->path;
    if ((int)strlen(t) > maxt) t += strlen(t) - maxt;

    int title_attr = active ? (COLOR_PAIR(CP_ACTIVE) | A_REVERSE | A_BOLD) : 0;
    attron(title_attr);
    mvprintw(0, x + 2, " %.*s ", maxt, t);
    attroff(title_attr);

    int inner_w = w - 2;
    int rows    = h - 3;

    if (p->selected < p->scroll) p->scroll = p->selected;
    if (p->selected >= p->scroll + (size_t)rows) p->scroll = p->selected - rows + 1;

    for (int r = 0; r < rows; r++) {
        size_t i = p->scroll + r;
        move(1 + r, x + 1);
        for (int k = 0; k < inner_w; k++) addch(' ');
        if (i >= p->count) continue;

        FileEntry *e = &p->entries[i];
        char size_s[16], perm[10];
        if (e->type == FT_DIRECTORY) strcpy(size_s, "<DIR>");
        else human_size(e->size, size_s, sizeof size_s);
        perm_string(e->mode, perm);

        char prefix = e->type == FT_DIRECTORY ? '/' :
                      e->type == FT_SYMLINK   ? '@' : ' ';

        int attr = 0;
        if (e->type == FT_DIRECTORY) attr = COLOR_PAIR(CP_DIR) | A_BOLD;
        if (e->type == FT_SYMLINK)   attr = COLOR_PAIR(CP_LINK);
        if (i == p->selected && active) attr = COLOR_PAIR(CP_SEL);

        int name_w = inner_w - 19;
        if (name_w < 5) name_w = 5;

        int name_cols;
        int name_bytes = utf8_prefix(e->name, name_w - 1, &name_cols);

        attron(attr);
        mvprintw(1 + r, x + 1, "%c%.*s%*s %7s %s",
                 prefix, name_bytes, e->name, name_w - 1 - name_cols, "", size_s, perm);
        attroff(attr);
    }

    move(h - 2, x + 1);
    for (int k = 0; k < inner_w; k++) addch(' ');
    if (p->error[0]) {
        attron(COLOR_PAIR(CP_ERR));
        mvprintw(h - 2, x + 1, "%.*s", inner_w, p->error);
        attroff(COLOR_PAIR(CP_ERR));
    } else if (p->count && p->entries[p->selected].type == FT_SYMLINK) {
        const char *tg = p->entries[p->selected].link_target;
        mvprintw(h - 2, x + 1, "-> %.*s", inner_w - 3, tg ? tg : "(?)");
    } else {
        mvprintw(h - 2, x + 1, "%zu items | sort: %s", p->count, sort_name(p->sort));
    }
}

static const char *hint_label(const Hint *h, int compact)
{
    return (compact && h->short_label) ? h->short_label : h->label;
}

static void draw_hint_bar(WINDOW *win, int y, int W, const Hint *hints, int n)
{
    int left  = 1;
    int avail = W - 2;

    static const int tries[4][2] = { { 0, 1 }, { 1, 1 }, { 0, 0 }, { 1, 0 } };
    int compact = 0, pad = 0, text = 0, count = 0;
    for (int t = 0; t < 4; t++) {
        compact = tries[t][0];
        pad = tries[t][1];
        text = 0;
        count = 0;
        for (int i = 0; i < n; i++) {
            if (compact && hints[i].optional) continue;
            text += (int)strlen(hints[i].key) + 1 + (int)strlen(hint_label(&hints[i], compact));
            count++;
        }
        if (text + 2 * count * pad + (count - 1) <= avail) break;
    }

    int used = text + 2 * count * pad;
    int gaps = (count > 1) ? count - 1 : 1;
    int gap  = (avail > used) ? (avail - used) / gaps : 1;
    int rest = (avail > used) ? (avail - used) % gaps : 0;
    if (gap < 1) gap = 1;

    wmove(win, y, 0);
    wclrtoeol(win);

    int x = left, k = 0;
    for (int i = 0; i < n; i++) {
        if (compact && hints[i].optional) continue;
        const char *key   = hints[i].key;
        const char *label = hint_label(&hints[i], compact);
        int keyw  = (int)strlen(key) + 2 * pad;
        int itemw = keyw + 1 + (int)strlen(label);
        if (x + itemw > left + avail) break;

        wattron(win, COLOR_PAIR(CP_KEY));
        mvwprintw(win, y, x, "%*s%s%*s", pad, "", key, pad, "");
        wattroff(win, COLOR_PAIR(CP_KEY));

        mvwprintw(win, y, x + keyw, " %s", label);

        x += itemw + gap + (k < rest ? 1 : 0);
        k++;
    }
}

static const Hint main_hints[] = {
    { "Tab",  "Panel",  NULL,  0 },
    { "Ent",  "Open",   NULL,  1 },
    { "Bksp", "Up",     NULL,  1 },
    { "S",    "Sort",   NULL,  0 },
    { "N",    "File",   NULL,  0 },
    { "M",    "Dir",    NULL,  0 },
    { "L",    "Link",   NULL,  0 },
    { "C",    "Copy",   NULL,  0 },
    { "X",    "Move",   NULL,  0 },
    { "D",    "Delete", "Del", 0 },
    { "P",    "Perm",   NULL,  0 },
    { "V",    "View",   NULL,  0 },
    { "R",    "Reload", NULL,  1 },
    { "Q",    "Quit",   NULL,  0 },
};

static const Hint view_hints[] = {
    { "Up/Dn", "Line",   NULL, 0 },
    { "Lt/Rt", "Scroll", NULL, 0 },
    { "Q",     "Close",  NULL, 0 },
};

static void draw_progress(int y, int W, CopyJob *job)
{
    off_t copied, total;
    int finished;
    copy_status(job, &copied, &total, &finished);

    int pct = (total > 0) ? (int)(copied * 100 / total) : (finished ? 100 : 0);
    if (pct > 100) pct = 100;

    char done_s[16], total_s[16], sizes[64];
    human_size(copied, done_s, sizeof done_s);
    human_size(total, total_s, sizeof total_s);
    snprintf(sizes, sizeof sizes, " %3d%%  %s / %s ", pct, done_s, total_s);

    char what[64];
    snprintf(what, sizeof what, " %s %.40s ", job->is_move ? "Moving" : "Copying", job->name);

    int fixed  = (int)strlen(what) + (int)strlen(sizes) + 2 + 12;
    int bar_w  = W - 2 - fixed;
    if (bar_w < 10) bar_w = 10;
    int filled = bar_w * pct / 100;

    move(y, 0);
    clrtoeol();

    attron(A_BOLD);
    mvprintw(y, 1, "%s", what);
    attroff(A_BOLD);

    int x = 1 + (int)strlen(what);
    mvaddch(y, x++, '[');
    attron(COLOR_PAIR(CP_KEY));
    for (int i = 0; i < filled; i++) mvaddch(y, x++, ' ');
    attroff(COLOR_PAIR(CP_KEY));
    for (int i = filled; i < bar_w; i++) mvaddch(y, x++, ACS_CKBOARD);
    mvaddch(y, x++, ']');

    mvprintw(y, x, "%s", sizes);
    x += (int)strlen(sizes);

    if (x + 11 <= W) {
        attron(COLOR_PAIR(CP_KEY));
        mvprintw(y, x + 1, " Esc ");
        attroff(COLOR_PAIR(CP_KEY));
        mvprintw(y, x + 6, " Stop");
    }
}

static void draw_panels(AppState *s)
{
    int H, W;
    getmaxyx(stdscr, H, W);
    erase();

    int ph = H - 1;
    int lw = W / 2;
    draw_panel(&s->panels[0], 0,  lw,     ph, s->active == 0);
    draw_panel(&s->panels[1], lw, W - lw, ph, s->active == 1);
}

void ui_draw(AppState *s)
{
    int H, W;
    getmaxyx(stdscr, H, W);
    (void)H;

    draw_panels(s);
    if (s->job.active)
        draw_progress(H - 1, W, &s->job);
    else
        draw_hint_bar(stdscr, H - 1, W, main_hints, sizeof main_hints / sizeof main_hints[0]);
    refresh();
}

static WINDOW *popup_open(int h, int w, const char *title, int color)
{
    int H, W;
    getmaxyx(stdscr, H, W);
    if (w > W - 2) w = W - 2;
    if (h > H - 2) h = H - 2;

    WINDOW *win = newwin(h, w, (H - h) / 2, (W - w) / 2);
    keypad(win, TRUE);

    wattron(win, COLOR_PAIR(color) | A_BOLD);
    box(win, 0, 0);
    mvwprintw(win, 0, 2, " %.*s ", w - 6, title);
    wattroff(win, COLOR_PAIR(color) | A_BOLD);
    return win;
}

static void popup_close(WINDOW *win)
{
    werase(win);
    wrefresh(win);
    delwin(win);
    touchwin(stdscr);
}

static int ui_confirm(const char *title, const char *line1, const char *line2, int color, int default_yes)
{
    int w = 56;
    WINDOW *win = popup_open(8, w, title, color);
    w = getmaxx(win);
    int choice = default_yes ? 1 : 0;

    for (;;) {
        mvwprintw(win, 2, 2, "%.*s", w - 4, line1);
        mvwprintw(win, 3, 2, "%.*s", w - 4, line2);

        int bx = w / 2 - 9;
        if (choice == 1) wattron(win, A_REVERSE);
        mvwprintw(win, 5, bx, "[ Yes ]");
        if (choice == 1) wattroff(win, A_REVERSE);
        if (choice == 0) wattron(win, A_REVERSE);
        mvwprintw(win, 5, bx + 11, "[ No ]");
        if (choice == 0) wattroff(win, A_REVERSE);
        wrefresh(win);

        int ch = wgetch(win);
        if (ch == 'y' || ch == 'Y') { choice = 1; break; }
        if (ch == 'n' || ch == 'N' || ch == 27) { choice = 0; break; }
        if (ch == KEY_LEFT || ch == KEY_RIGHT || ch == '\t') choice ^= 1;
        if (ch == '\n' || ch == KEY_ENTER) break;
    }
    popup_close(win);
    return choice;
}

static int ui_input(const char *title, const char *prompt, char *buf, size_t size)
{
    int w = 56;
    WINDOW *win = popup_open(7, w, title, CP_OK);
    w = getmaxx(win);
    int field_w = w - 4;
    size_t len = strlen(buf);
    int result = -1;

    curs_set(1);
    while (result < 0) {
        mvwprintw(win, 2, 2, "%.*s", field_w, prompt);

        const char *shown = buf;
        if ((int)len > field_w - 1) shown = buf + len - (field_w - 1);
        wattron(win, A_UNDERLINE);
        mvwprintw(win, 3, 2, "%-*s", field_w, shown);
        wattroff(win, A_UNDERLINE);

        mvwprintw(win, 5, 2, "Enter: OK   Esc: cancel");
        wmove(win, 3, 2 + (int)strlen(shown));
        wrefresh(win);

        int ch = wgetch(win);
        if (ch == 27) {
            result = 0;
        } else if (ch == '\n' || ch == KEY_ENTER) {
            result = 1;
        } else if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
            if (len > 0) buf[--len] = '\0';
        } else if (ch >= 0 && ch < 256 && isprint(ch) && len + 1 < size) {
            buf[len++] = (char)ch;
            buf[len] = '\0';
        }
    }
    curs_set(0);
    popup_close(win);
    return result;
}

static void ui_message(const char *title, const char *text)
{
    int w = 56;
    WINDOW *win = popup_open(6, w, title, CP_ERR);
    w = getmaxx(win);
    mvwprintw(win, 2, 2, "%.*s", w - 4, text);
    mvwprintw(win, 4, 2, "Press any key");
    wrefresh(win);
    wgetch(win);
    popup_close(win);
}

static void do_delete(AppState *s)
{
    Panel *p = &s->panels[s->active];
    if (p->count == 0) return;
    FileEntry *e = &p->entries[p->selected];

    if (strcmp(e->name, "..") == 0) {
        ui_message("Delete", "\"..\" cannot be deleted.");
        return;
    }

    char line1[300];
    snprintf(line1, sizeof line1, "Delete %s \"%s\"?",
             e->type == FT_DIRECTORY ? "directory" : "file", e->name);
    const char *line2 = e->type == FT_DIRECTORY
                        ? "Everything inside it will be deleted too."
                        : "This cannot be undone.";

    if (!ui_confirm("Delete", line1, line2, CP_ERR, 0)) return;

    if (panel_delete_selected(p) < 0)
        ui_message("Error", p->error);
    panel_reload(&s->panels[!s->active]);
}

static void do_create(AppState *s, int is_dir)
{
    Panel *p = &s->panels[s->active];
    char name[NAME_MAX + 1] = "";

    const char *title = is_dir ? "New directory" : "New file";
    if (!ui_input(title, "Name:", name, sizeof name)) return;
    if (name[0] == '\0') return;

    char line1[300];
    snprintf(line1, sizeof line1, "Create %s \"%s\"?", is_dir ? "directory" : "file", name);
    if (!ui_confirm(title, line1, p->path, CP_OK, 1)) return;

    if (panel_create(p, name, is_dir) < 0)
        ui_message("Error", p->error);
    panel_reload(&s->panels[!s->active]);
}

static void do_symlink(AppState *s)
{
    Panel *p = &s->panels[s->active];
    char target[PATH_MAX] = "";
    char name[NAME_MAX + 1] = "";

    if (p->count && strcmp(p->entries[p->selected].name, "..") != 0) {
        char *full = fs_join(p->path, p->entries[p->selected].name);
        if (full) {
            snprintf(target, sizeof target, "%s", full);
            free(full);
        }
        snprintf(name, sizeof name, "%.240s_link", p->entries[p->selected].name);
    }

    if (!ui_input("New symlink", "Points to (target):", target, sizeof target)) return;
    if (target[0] == '\0') return;
    if (!ui_input("New symlink", "Link name:", name, sizeof name)) return;
    if (name[0] == '\0') return;

    char line1[300], line2[300];
    snprintf(line1, sizeof line1, "Create link \"%.200s\"?", name);
    snprintf(line2, sizeof line2, "-> %.250s", target);
    if (!ui_confirm("New symlink", line1, line2, CP_OK, 1)) return;

    if (panel_create_symlink(p, target, name) < 0)
        ui_message("Error", p->error);
    panel_reload(&s->panels[!s->active]);
}

static int ui_permissions(const char *name, mode_t mode, mode_t *out)
{
    static const char *who[] = { "Owner", "Group", "Others" };
    static const char *what[] = { "Read", "Write", "Exec" };

    WINDOW *win = popup_open(13, 46, "Permissions", CP_OK);
    int w = getmaxx(win);
    mode_t perms = mode & 0777;
    int row = 0, col = 0, result = -1;

    while (result < 0) {
        mvwprintw(win, 2, 2, "File: %.*s", w - 10, name);

        for (int j = 0; j < 3; j++)
            mvwprintw(win, 4, 12 + 7 * j, "%s", what[j]);

        for (int i = 0; i < 3; i++) {
            mvwprintw(win, 5 + i, 2, "%-8s", who[i]);
            for (int j = 0; j < 3; j++) {
                mode_t bit = 1u << (8 - (i * 3 + j));
                if (i == row && j == col) wattron(win, A_REVERSE);
                mvwprintw(win, 5 + i, 12 + 7 * j, "[%c]", (perms & bit) ? 'x' : ' ');
                if (i == row && j == col) wattroff(win, A_REVERSE);
            }
        }

        char ps[10];
        perm_string(perms, ps);
        mvwprintw(win, 9, 2, "Mode: %04o   %s", (unsigned)((mode & 07000) | perms), ps);
        mvwprintw(win, 11, 2, "Space: toggle  Enter: save  Esc: cancel");
        wrefresh(win);

        int ch = wgetch(win);
        switch (ch) {
        case KEY_UP:    if (row > 0) row--; break;
        case KEY_DOWN:  if (row < 2) row++; break;
        case KEY_LEFT:  if (col > 0) col--; break;
        case KEY_RIGHT: if (col < 2) col++; break;
        case ' ': case 'x': case 'X':
            perms ^= 1u << (8 - (row * 3 + col));
            break;
        case '\n': case KEY_ENTER:
            result = 1;
            break;
        case 27: case 'q': case 'Q':
            result = 0;
            break;
        }
    }
    popup_close(win);
    if (result) *out = perms;
    return result;
}

static void do_chmod(AppState *s)
{
    Panel *p = &s->panels[s->active];
    if (p->count == 0) return;
    FileEntry *e = &p->entries[p->selected];

    if (strcmp(e->name, "..") == 0) {
        ui_message("Permissions", "Select a file or a directory first.");
        return;
    }
    if (e->type == FT_SYMLINK) {
        ui_message("Permissions", "Symlinks have no permissions of their own.");
        return;
    }

    mode_t perms;
    if (!ui_permissions(e->name, e->mode, &perms)) return;
    if (perms == (e->mode & 0777)) return;

    if (panel_chmod_selected(p, perms) < 0)
        ui_message("Error", p->error);
    panel_reload(&s->panels[!s->active]);
}

static void view_line(WINDOW *win, int y, int x, int W, const char *s, size_t n, int hscroll)
{
    char out[2048];
    int o = 0, col = 0;

    for (size_t i = 0; i < n && col < hscroll + W && o < (int)sizeof out - 8; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\t') {
            int next = (col / 8 + 1) * 8;
            while (col < next && col < hscroll + W) {
                if (col >= hscroll) out[o++] = ' ';
                col++;
            }
            continue;
        }
        if (c == '\r') continue;
        if ((c & 0xC0) == 0x80) {
            if (col > hscroll) out[o++] = (char)c;
            continue;
        }
        if (c < 32 || c == 127) c = '.';
        if (col >= hscroll) out[o++] = (char)c;
        col++;
    }
    mvwaddnstr(win, y, x, out, o);
}

static void ui_view(AppState *s, const char *name, const char *buf, size_t len, int truncated)
{
    size_t cap = 1024, nlines = 1;
    size_t *starts = malloc(cap * sizeof *starts);
    if (!starts) return;
    starts[0] = 0;
    for (size_t i = 0; i < len; i++) {
        if (buf[i] == '\n' && i + 1 < len) {
            if (nlines == cap) {
                cap *= 2;
                size_t *tmp = realloc(starts, cap * sizeof *starts);
                if (!tmp) break;
                starts = tmp;
            }
            starts[nlines++] = i + 1;
        }
    }

    WINDOW *win = newwin(1, 1, 0, 0);
    keypad(win, TRUE);
    size_t top = 0;
    int hscroll = 0;

    for (;;) {
        int H, W;
        getmaxyx(stdscr, H, W);
        int lw = W / 2;
        int vx = (s->active == 0) ? lw : 0;
        int vw = (s->active == 0) ? W - lw : lw;
        int vh = H - 1;

        draw_panels(s);
        draw_hint_bar(stdscr, H - 1, W, view_hints, sizeof view_hints / sizeof view_hints[0]);
        wnoutrefresh(stdscr);

        wresize(win, vh, vw);
        mvwin(win, 0, vx);
        werase(win);

        size_t rows = (vh > 3) ? (size_t)(vh - 3) : 1;
        int inner_w = vw - 2;

        if (nlines <= rows)            top = 0;
        else if (top > nlines - rows)  top = nlines - rows;

        wattron(win, A_BOLD);
        box(win, 0, 0);
        wattroff(win, A_BOLD);

        int maxt = vw - 6;
        wattron(win, COLOR_PAIR(CP_OK) | A_REVERSE | A_BOLD);
        mvwprintw(win, 0, 2, " %.*s ", maxt, name);
        wattroff(win, COLOR_PAIR(CP_OK) | A_REVERSE | A_BOLD);

        for (size_t r = 0; r < rows && top + r < nlines; r++) {
            size_t a = starts[top + r];
            size_t b = (top + r + 1 < nlines) ? starts[top + r + 1] - 1 : len;
            if (b > a && buf[b - 1] == '\n') b--;
            view_line(win, 1 + (int)r, 1, inner_w, buf + a, b - a, hscroll);
        }

        size_t last = (top + rows < nlines) ? top + rows : nlines;
        mvwprintw(win, vh - 2, 1, "%.*s", inner_w, "");
        mvwprintw(win, vh - 2, 1, "Lines %zu-%zu of %zu%s",
                  top + 1, last, nlines, truncated ? " (first 8 MB)" : "");

        wnoutrefresh(win);
        doupdate();

        int ch = wgetch(win);
        if (ch == 'q' || ch == 'Q' || ch == 27 || ch == KEY_F(3) || ch == KEY_F(10)) break;
        switch (ch) {
        case KEY_UP:    if (top > 0) top--; break;
        case KEY_DOWN:  top++; break;
        case KEY_PPAGE: top = (top > rows) ? top - rows : 0; break;
        case KEY_NPAGE: case ' ': top += rows; break;
        case KEY_HOME:  top = 0; hscroll = 0; break;
        case KEY_END:   top = nlines; break;
        case KEY_LEFT:  hscroll = (hscroll > 8) ? hscroll - 8 : 0; break;
        case KEY_RIGHT: hscroll += 8; break;
        }
    }

    delwin(win);
    touchwin(stdscr);
    free(starts);
}

static void do_view(AppState *s)
{
    Panel *p = &s->panels[s->active];
    if (p->count == 0) return;
    FileEntry *e = &p->entries[p->selected];

    if (e->type == FT_DIRECTORY) {
        ui_message("View", "Select a file to view.");
        return;
    }

    char *buf;
    size_t len;
    int truncated;
    if (panel_read_selected(p, VIEW_MAX, &buf, &len, &truncated) < 0) {
        ui_message("Error", p->error);
        p->error[0] = '\0';
        return;
    }

    size_t probe = (len < 8192) ? len : 8192;
    if (memchr(buf, '\0', probe)) {
        ui_message("View", "This is a binary file, not a text file.");
    } else {
        ui_view(s, e->name, buf, len, truncated);
    }
    free(buf);
}

static void do_transfer(AppState *s, int is_move)
{
    Panel *p = &s->panels[s->active];
    Panel *q = &s->panels[!s->active];
    const char *what = is_move ? "Move" : "Copy";

    if (s->job.active) {
        ui_message(what, "Wait until the current copy finishes.");
        return;
    }
    if (p->count == 0 || strcmp(p->entries[p->selected].name, "..") == 0) {
        ui_message(what, "Select a file or a directory first.");
        return;
    }

    const char *name = p->entries[p->selected].name;
    char line1[300];
    snprintf(line1, sizeof line1, "%s \"%.200s\" to:", what, name);
    if (!ui_confirm(what, line1, q->path, CP_OK, 1)) return;

    if (copy_start(&s->job, p->path, name, q->path, is_move) < 0)
        ui_message("Error", s->job.message);
}

static void check_job(AppState *s)
{
    if (!s->job.active) return;

    off_t copied, total;
    int finished;
    copy_status(&s->job, &copied, &total, &finished);
    if (!finished) return;

    int rc = copy_finish(&s->job);
    panel_reload(&s->panels[0]);
    panel_reload(&s->panels[1]);
    ui_draw(s);

    if (rc < 0)
        ui_message("Error", s->job.message);
    else if (rc > 0)
        ui_message(s->job.is_move ? "Move" : "Copy", "Stopped. The partial copy was deleted.");
}

static int ask_stop_job(AppState *s, const char *line1, const char *line2)
{
    if (!ui_confirm(s->job.is_move ? "Move" : "Copy", line1, line2, CP_ERR, 0)) return 0;
    copy_cancel(&s->job);
    return 1;
}

int ui_handle_key(AppState *s, int ch)
{
    Panel *p = &s->panels[s->active];
    int H, W;
    getmaxyx(stdscr, H, W);
    (void)W;
    size_t page = (H > 5) ? (size_t)(H - 5) : 1;

    check_job(s);
    if (ch == ERR) return 1;

    switch (ch) {
    case 'q': case 'Q':
        if (s->job.active) {
            if (!ask_stop_job(s, "A copy is still running.", "Stop it and quit?")) break;
            copy_finish(&s->job);
        }
        return 0;
    case 27:
        if (s->job.active) {
            char line1[300];
            snprintf(line1, sizeof line1, "Stop %s \"%.200s\"?",
                     s->job.is_move ? "moving" : "copying", s->job.name);
            ask_stop_job(s, line1, "The partial copy will be deleted.");
        }
        break;
    case 'c': case 'C': case KEY_F(5):
        do_transfer(s, 0);
        break;
    case 'x': case 'X': case KEY_F(6):
        do_transfer(s, 1);
        break;
    case '\t':
        s->active ^= 1;
        break;
    case KEY_UP:
        if (p->selected > 0) p->selected--;
        break;
    case KEY_DOWN:
        if (p->selected + 1 < p->count) p->selected++;
        break;
    case KEY_PPAGE:
        p->selected = (p->selected > page) ? p->selected - page : 0;
        break;
    case KEY_NPAGE:
        p->selected += page;
        if (p->selected >= p->count) p->selected = p->count ? p->count - 1 : 0;
        break;
    case KEY_HOME:
        p->selected = 0;
        break;
    case KEY_END:
        p->selected = p->count ? p->count - 1 : 0;
        break;
    case '\n': case KEY_ENTER:
        if (!panel_enter(p) && p->count && p->entries[p->selected].type != FT_DIRECTORY)
            do_view(s);
        break;
    case KEY_BACKSPACE: case 127: case 8: {
        char up[PATH_MAX + 4];
        snprintf(up, sizeof up, "%s/..", p->path);
        panel_load(p, up);
        break;
    }
    case 's': case 'S':
        panel_cycle_sort(p);
        break;
    case 'n': case 'N':
        do_create(s, 0);
        break;
    case 'm': case 'M': case KEY_F(7):
        do_create(s, 1);
        break;
    case 'l': case 'L':
        do_symlink(s);
        break;
    case 'd': case 'D': case KEY_DC: case KEY_F(8):
        do_delete(s);
        break;
    case 'p': case 'P':
        do_chmod(s);
        break;
    case 'v': case 'V': case KEY_F(3):
        do_view(s);
        break;
    case 'r': case 'R':
        panel_reload(p);
        break;
    case KEY_RESIZE:
        break;
    }
    return 1;
}
