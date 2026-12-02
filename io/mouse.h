/* io/mouse.h - PS/2 mouse (8042 AUX channel, IRQ12) with packet parsing */
#ifndef TAVRIX_IO_MOUSE_H
#define TAVRIX_IO_MOUSE_H

#include <stdint.h>
#include <stdbool.h>

/* decoded packet: movement in PS/2 orientation (dy>0 = mouse moved UP)
 * plus the button/overflow bits straight from byte 0 */
typedef struct {
    int      dx, dy;          /* signed deltas this packet               */
    uint8_t  flags;           /* bit0 left, bit1 right, bit2 middle,     */
                              /* bit3 x-overflow, bit4 y-overflow        */
} mouse_event_t;

/* full cursor state (pixel coords, UI clamps into its grid) */
typedef struct {
    int      x, y;
    uint8_t  buttons;         /* live button bits, same layout as flags  */
    uint32_t packets;         /* completed 3-byte packets                */
    uint32_t resyncs;
    uint32_t last_pkt_ms;              /* timer_ms of the last packet */         /* bytes dropped to regain the sync bit    */
} mouse_state_t;

typedef void (*mouse_listener_t)(const mouse_event_t *ev);

void    mouse_init(void);    /* 8042 AUX setup + unmask IRQ12; safe if absent */
bool    mouse_present(void); /* AUX channel answered the init sequence        */
void    mouse_irq_handler(void);  /* called from io/interrupts.c on IRQ12    */
void    mouse_set_listener(mouse_listener_t fn);  /* IRQ context callback    */
void    mouse_get_state(mouse_state_t *out);
/* pure packet decoder (unit-testable without hardware) */
bool    mouse_parse(const uint8_t pkt[3], mouse_event_t *ev);

#endif /* TAVRIX_IO_MOUSE_H */
