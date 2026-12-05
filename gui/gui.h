/* gui/gui.h - TavrixOS widget toolkit (0.26.0).
 *
 * The user_profile GUI skeleton (upload/user_profile_gui.h) is written
 * against a gui/ layer; this is that layer's foundation. Logic only:
 * panels own widgets, hit-testing, focus and text editing. Drawing is
 * the host's job (gem.c renders accounts windows from this state), so
 * the whole toolkit runs in the kernel selftests without a screen.
 *
 * Widgets: GUI_LABEL (static text), GUI_BUTTON (click = armed edge the
 * host consumes), GUI_TEXTLINE (focused keyboard line, optional
 * secret), GUI_LIST (row list with a selected row).
 */
#ifndef TAVRIX_GUI_GUI_H
#define TAVRIX_GUI_GUI_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define GUI_MAX_WIDGETS 18   /* the control panel uses three mode rows */
#define GUI_NONE        0xffffffffu

typedef enum {
    GUI_LABEL = 0,
    GUI_BUTTON,
    GUI_TEXTLINE,
    GUI_LIST
} gui_kind_t;

typedef struct { uint32_t x, y, w, h; } gui_rect_t;

typedef struct gui_widget {
    gui_kind_t kind;
    gui_rect_t r;
    const char *text;                  /* label text / button caption    */
    bool       focus;                  /* textline keyboard target       */
    bool       armed;                  /* button press edge, host clears */
    bool       hidden;                 /* mode rows: click+draw skip it  */
    char      *buf;                    /* textline storage (host-owned)  */
    uint32_t   cap, len;
    bool       secret;                 /* textline: draw dots, not chars */
    uint32_t   rows;                   /* list: row count from the owner */
    uint32_t   sel;                    /* list: selected row             */
} gui_widget_t;

typedef struct {
    gui_widget_t w[GUI_MAX_WIDGETS];
    uint32_t     n;
    int          focus;                /* index of the focused textline  */
} gui_panel_t;

void         gui_panel_init(gui_panel_t *p);
gui_widget_t *gui_add(gui_panel_t *p, gui_kind_t kind, gui_rect_t r,
                      const char *text);
/* bind a host-owned buffer to a textline (secret hides the echo) */
void         gui_textline_buf(gui_widget_t *t, char *buf, uint32_t cap,
                              bool secret);
void         gui_set_hidden(gui_widget_t *w, bool hidden);

/* click in panel-local coordinates: hits a button (sets armed) or a
 * list row (sets sel) or a textline (moves focus); returns the widget
 * index or GUI_NONE */
uint32_t     gui_click(gui_panel_t *p, uint32_t cx, uint32_t cy);
/* keyboard into the focused textline: printable inserts, \b deletes;
 * Enter (\r/\n) is IGNORED here - the host consumes it as its own
 * submit edge (see gem accounts window) */
void         gui_key(gui_panel_t *p, char ch);
const char  *gui_textline_text(const gui_widget_t *t);
void         gui_textline_clear(gui_widget_t *t);
/* list row under a y coordinate (panel-local), GUI_NONE outside */
uint32_t     gui_list_row_at(const gui_widget_t *l, uint32_t cy);
void         gui_list_set_rows(gui_widget_t *l, uint32_t rows);

#endif /* TAVRIX_GUI_GUI_H */
