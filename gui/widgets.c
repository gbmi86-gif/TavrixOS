/* gui/widgets.c - widget toolkit logic (0.26.0).
 *
 * Pure state machine: geometry, focus, text editing, list selection.
 * No drawing, no I/O - the host (gem accounts window) renders the
 * state and feeds click/key events, the kernel selftests drive it
 * without a screen. Bounds-checked throughout: a full textline just
 * stops accepting input, row math rejects out-of-range clicks.
 */
#include "gui.h"
#include "../kernel/string.h"

void gui_panel_init(gui_panel_t *p) {
    for (uint32_t i = 0; i < GUI_MAX_WIDGETS; i++) {
        gui_widget_t *w = &p->w[i];
        w->kind   = GUI_LABEL;
        w->r.x = w->r.y = w->r.w = w->r.h = 0;
        w->text   = 0;
        w->focus  = w->armed = w->secret = w->hidden = false;
        w->buf    = 0;
        w->cap = w->len = 0;
        w->rows   = 0;
        w->sel    = 0;
    }
    p->n = 0;
    p->focus = -1;
}

gui_widget_t *gui_add(gui_panel_t *p, gui_kind_t kind, gui_rect_t r,
                      const char *text) {
    if (p->n >= GUI_MAX_WIDGETS)
        return 0;
    gui_widget_t *w = &p->w[p->n++];
    w->kind = kind;
    w->r    = r;
    w->text = text;
    if (kind == GUI_TEXTLINE && p->focus < 0) {
        w->focus = true;               /* first textline takes focus    */
        p->focus = (int)(p->n - 1);
    }
    return w;
}

void gui_set_hidden(gui_widget_t *w, bool hidden) {
    if (w)
        w->hidden = hidden;
}

void gui_textline_buf(gui_widget_t *t, char *buf, uint32_t cap,
                      bool secret) {
    if (!t || t->kind != GUI_TEXTLINE || !buf || cap < 2)
        return;
    t->buf    = buf;
    t->cap    = cap;
    t->buf[0] = 0;
    t->len    = 0;
    t->secret = secret;
}

static bool inside(const gui_rect_t *r, uint32_t cx, uint32_t cy) {
    return cx >= r->x && cx < r->x + r->w && cy >= r->y &&
           cy < r->y + r->h;
}

uint32_t gui_click(gui_panel_t *p, uint32_t cx, uint32_t cy) {
    for (uint32_t i = 0; i < p->n; i++) {
        gui_widget_t *w = &p->w[i];
        if (w->hidden)                 /* mode rows never take clicks   */
            continue;
        if (!inside(&w->r, cx, cy))
            continue;
        switch (w->kind) {
        case GUI_BUTTON:
            w->armed = true;           /* one edge, the host consumes   */
            if (p->focus >= 0) {       /* click leaves the textline     */
                p->w[p->focus].focus = false;
                p->focus = -1;
            }
            break;
        case GUI_TEXTLINE:
            if (p->focus >= 0 && p->focus != (int)i)
                p->w[p->focus].focus = false;
            w->focus = true;
            p->focus = (int)i;
            break;
        case GUI_LIST: {
            uint32_t row = gui_list_row_at(w, cy);
            if (row != GUI_NONE)
                w->sel = row;
            if (p->focus >= 0) {
                p->w[p->focus].focus = false;
                p->focus = -1;
            }
            break;
        }
        case GUI_LABEL:
            break;
        }
        return i;
    }
    return GUI_NONE;
}

uint32_t gui_list_row_at(const gui_widget_t *l, uint32_t cy) {
    if (l->kind != GUI_LIST || l->r.h == 0 || l->rows == 0)
        return GUI_NONE;
    if (cy < l->r.y || cy >= l->r.y + l->r.h)
        return GUI_NONE;
    uint32_t row_h = l->r.h / l->rows;
    if (row_h == 0)
        row_h = 1;
    uint32_t row = (cy - l->r.y) / row_h;
    return row < l->rows ? row : GUI_NONE;
}

void gui_list_set_rows(gui_widget_t *l, uint32_t rows) {
    if (!l || l->kind != GUI_LIST)
        return;
    l->rows = rows;
    if (l->rows && l->sel >= l->rows)
        l->sel = l->rows - 1;
}

void gui_key(gui_panel_t *p, char ch) {
    if (p->focus < 0)
        return;
    gui_widget_t *t = &p->w[p->focus];
    if (t->kind != GUI_TEXTLINE || !t->buf)
        return;
    if (ch == '\r' || ch == '\n')
        return;                        /* Enter is a host-level edge    */
    if (ch == '\b' || ch == 0x7f) {
        if (t->len) {
            t->buf[--t->len] = 0;
        }
        return;
    }
    if ((unsigned char)ch < 0x20 || ch >= 0x7f)
        return;                        /* printable ASCII only          */
    if (t->len + 2 < t->cap) {         /* keep room for NUL             */
        t->buf[t->len++] = ch;
        t->buf[t->len]   = 0;
    }
}

const char *gui_textline_text(const gui_widget_t *t) {
    return t && t->buf ? t->buf : "";
}

void gui_textline_clear(gui_widget_t *t) {
    if (t && t->buf) {
        t->buf[0] = 0;
        t->len    = 0;
    }
}
