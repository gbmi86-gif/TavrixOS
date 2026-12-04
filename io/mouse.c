/* io/mouse.c - PS/2 mouse driver on the 8042 AUX channel (IRQ12).
 *
 * Init follows the standard controller sequence: enable the AUX port,
 * turn on its IRQ + clock line in the controller config byte, then send
 * "set defaults" (0xF6) and "enable data reporting" (0xF4) to the device
 * itself. From then on the mouse streams 3-byte packets: byte0 carries
 * the button/overflow/sign bits with bit3 always set (used to resync a
 * lost stream), byte1/byte2 are the signed X/Y deltas.
 *
 * Every command waits with a timeout so a machine without a mouse (or a
 * wedged controller) cannot hang the boot; the driver simply stays inert
 * and mouse_present() reports false.
 */
#include "io/mouse.h"
#include "io/interrupts.h"
#include "io/io.h"
#include "../cpu/spinlock.h"
#include "../time/timer.h"

#define PS2_DATA   0x60
#define PS2_STATUS 0x64
#define PS2_CMD    0x64

#define ST_OUT_FULL 0x01           /* output buffer has a byte          */
#define ST_IN_FULL  0x02           /* input buffer busy                 */
#define ST_AUX_OUT  0x20           /* byte came from the AUX channel    */

#define CTL_ENABLE_AUX   0xA8      /* enable AUX port                   */
#define CTL_READ_CONFIG  0x20
#define CTL_WRITE_CONFIG 0x60
#define CTL_WRITE_AUX    0xD4      /* next 0x60 byte goes to the mouse  */

#define AUX_SET_DEFAULTS 0xF6
#define AUX_SET_RATE     0xF3
#define AUX_ENABLE_DATA  0xF4
#define AUX_ACK          0xFA

#define MOUSE_IRQ  12

#define SPIN_LIMIT 100000

/* ---- busy-wait helpers with timeouts (init runs before IRQs are on) ---- */

static bool wait_read(void) {
    for (int i = 0; i < SPIN_LIMIT; i++)
        if (inb(PS2_STATUS) & ST_OUT_FULL)
            return true;
    return false;
}

static bool wait_write(void) {
    for (int i = 0; i < SPIN_LIMIT; i++)
        if (!(inb(PS2_STATUS) & ST_IN_FULL))
            return true;
    return false;
}

static bool aux_read(uint8_t *out) {
    if (!wait_read())
        return false;
    *out = inb(PS2_DATA);
    return true;
}

static bool aux_write_cmd(uint8_t cmd) {       /* command to the controller */
    if (!wait_write())
        return false;
    outb(PS2_CMD, cmd);
    return true;
}

static bool aux_write_byte(uint8_t b) {        /* byte to the AUX device    */
    if (!aux_write_cmd(CTL_WRITE_AUX))
        return false;
    if (!wait_write())
        return false;
    outb(PS2_DATA, b);
    return true;
}

static bool aux_expect(uint8_t want) {         /* drain until want or fail  */
    for (int i = 0; i < 8; i++) {
        uint8_t b;
        if (!aux_read(&b))
            return false;
        if (b == want)
            return true;
    }
    return false;
}

/* ---- state ---- */

static volatile mouse_state_t ms = { 320, 200, 0, 0, 0, 0 };
static mouse_listener_t listener;
static bool present;
static spinlock_t dec_lock;            /* BUG-037: IRQ12 re-enters on
                                        * the other cpu (EOI is sent
                                        * before the handler), so the
                                        * static packet builder needs a
                                        * lock or two cpus corrupt each
                                        * other's half packets */

bool mouse_present(void) { return present; }

/* pure decoder: resync relies on byte0 bit3 always being 1 in a valid
 * packet; a stream that lost alignment is dropped until the sync bit
 * reappears, so buttons/coords never jump from half a packet */
bool mouse_parse(const uint8_t pkt[3], mouse_event_t *ev) {
    if (!pkt || !ev)
        return false;
    uint8_t b0 = pkt[0];
    if (!(b0 & 0x08))
        return false;
    int dx = (int)(int8_t)pkt[1];
    int dy = (int)(int8_t)pkt[2];
    if (b0 & 0x40)
        dx = (dx < 0) ? -255 : 255;        /* x overflow saturates        */
    if (b0 & 0x80)
        dy = (dy < 0) ? -255 : 255;        /* y overflow saturates        */
    ev->dx = dx;
    ev->dy = dy;
    ev->flags = (uint8_t)(b0 & 0x07);
    if (b0 & 0x40)
        ev->flags |= 0x08;
    if (b0 & 0x80)
        ev->flags |= 0x10;
    return true;
}

void mouse_set_listener(mouse_listener_t fn) { listener = fn; }

void mouse_get_state(mouse_state_t *out) {
    if (!out)
        return;
    __atomic_load(&ms.x, &out->x, __ATOMIC_RELAXED);
    __atomic_load(&ms.y, &out->y, __ATOMIC_RELAXED);
    out->buttons = ms.buttons;
    out->packets = ms.packets;
    out->resyncs = ms.resyncs;
    out->last_pkt_ms = ms.last_pkt_ms;    /* 0.21.0: live-input health  */
}

void mouse_init(void) {
    /* stale output-buffer bytes would poison the ACK handshake */
    for (int i = 0; i < 64 && (inb(PS2_STATUS) & ST_OUT_FULL); i++)
        (void)inb(PS2_DATA);

    present = true;
    if (!aux_write_cmd(CTL_ENABLE_AUX))
        present = false;

    /* controller config: enable the mouse IRQ line, release its clock gate */
    uint8_t cfg = 0;
    if (present && !aux_write_cmd(CTL_READ_CONFIG))
        present = false;
    if (present && !aux_read(&cfg))
        present = false;
    if (present) {
        cfg |= 0x02;
        cfg &= (uint8_t)~0x20;
        if (!aux_write_cmd(CTL_WRITE_CONFIG) || !wait_write())
            present = false;
        else
            outb(PS2_DATA, cfg);
    }
    if (present && (!aux_write_byte(AUX_SET_DEFAULTS) || !aux_expect(AUX_ACK)))
        present = false;
    /* BUG-034: the power-on default sample rate is 10 packets/sec -
     * QEMU aggregates the deltas between samples and saturates them at
     * +-255, so fast pointer motion loses counts (the cursor falls
     * behind and can never reach the bottom/right of the screen) and
     * quick clicks get swallowed between two samples. Raise it to
     * 200 Hz before enabling data reporting. */
    if (present && (!aux_write_byte(AUX_SET_RATE) || !aux_expect(AUX_ACK)))
        present = false;
    if (present && (!aux_write_byte(200) || !aux_expect(AUX_ACK)))
        present = false;
    if (present && (!aux_write_byte(AUX_ENABLE_DATA) || !aux_expect(AUX_ACK)))
        present = false;

    if (present) {
        irq_register(MOUSE_IRQ, mouse_irq_handler);
        irq_clear_mask(MOUSE_IRQ);         /* PIC path (pre-APIC boot)   */
    }
    /* without a device the IRQ stays masked and everything is a no-op */
}

/* one byte through the packet builder (decoder state is locked by the
 * caller); a full packet updates position/buttons and rings the bell */
static void mouse_feed(uint8_t b) {
    static uint8_t pkt[3];
    static unsigned have;

    if (!(b & 0x08) && have == 0) {
        ms.resyncs++;                      /* lost sync: drop the byte   */
        return;
    }
    pkt[have++] = b;
    if (have < 3)
        return;
    have = 0;

    mouse_event_t ev;
    if (!mouse_parse(pkt, &ev))
        return;

    __atomic_fetch_add(&ms.packets, 1u, __ATOMIC_RELAXED);
    ms.buttons = ev.flags & 0x07;
    __atomic_fetch_add(&ms.x, ev.dx, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&ms.y, ev.dy, __ATOMIC_RELAXED);   /* y up = screen down */
    ms.last_pkt_ms = (uint32_t)timer_ms();
    if (listener)
        listener(&ev);
}

/* called from io/interrupts.c:dispatch on IRQ12 (EOI already sent) */
void mouse_irq_handler(void) {
    spin_lock(&dec_lock);
    /* BUG-067 (0.21.0): the old handler read 0x60 unconditionally
     * first - when IRQ1 and IRQ12 are pending together (fast typing
     * while moving the pointer) the mouse could steal a KEYBOARD byte:
     * extended-key prefixes (0xE0) carry bit3 set, so they entered the
     * packet builder as a fake byte0, desynced the stream (cursor jump,
     * phantom buttons) and ate a real keypress. Ownership is decided
     * PER BYTE by the AUX status bit - a non-AUX byte is left in the
     * buffer for IRQ1, and every read is gated like the old drain. */
    for (int i = 0; i < 32; i++) {
        uint8_t st = inb(PS2_STATUS);
        if (!(st & ST_OUT_FULL) || !(st & ST_AUX_OUT))
            break;
        mouse_feed(inb(PS2_DATA));
    }
    spin_unlock(&dec_lock);
}
