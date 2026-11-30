/* ipc/pmitc.c - Pack Messenger Integrity Track Checksum.
 * Sender: builds a pack (uuid ids + crc32 of payload), stores a track
 * record and drops the packet into the destination thread mailbox.
 * Receiver: pops the packet, verifies magic/version/crc32, marks the
 * track DELIVERED and (for ipc_ack_last) answers with a PKT_ACK whose
 * payload is a crypto/ack receipt. Corrupted packs mark TRACK_CORRUPT.
 */
#include "pmitc.h"
#include "crypto/crc32.h"
#include "crypto/ack.h"
#include "cpu/spinlock.h"
#include "time/timer.h"
#include "memory/heap.h"
#include "kernel/string.h"
#include "kprintf.h"

typedef struct {
    uint64_t           owner_tid;
    uint32_t           head, count;
    pmitc_packet_t    *slots[PMITC_BOX_DEPTH];
} mailbox_t;

static mailbox_t  boxes[PMITC_MAX_BOXES];
static pmitc_track_t tracks[PMITC_MAX_TRACKS];
static uint32_t   track_pos;
static uint64_t   msg_seq;
static bool       pmitc_ready;
static spinlock_t pmitc_lock = SPINLOCK_INIT;

void pmitc_init(void) {
    memset(boxes, 0, sizeof(boxes));
    memset(tracks, 0, sizeof(tracks));
    track_pos = 0;
    msg_seq = 0;
    pmitc_ready = true;
}

static mailbox_t *box_of(uint64_t tid, bool create) {
    for (uint32_t i = 0; i < PMITC_MAX_BOXES; i++)
        if (boxes[i].owner_tid == tid)
            return &boxes[i];
    if (!create)
        return 0;
    for (uint32_t i = 0; i < PMITC_MAX_BOXES; i++) {
        if (boxes[i].owner_tid == 0) {
            boxes[i].owner_tid = tid;
            return &boxes[i];
        }
    }
    return 0;
}

static void track_record(const uuid_t *track, uint64_t src, uint64_t dst,
                         uint8_t state) {
    /* replace the existing entry for this track if present */
    for (uint32_t i = 0; i < PMITC_MAX_TRACKS; i++) {
        if (tracks[i].used && uuid_equal(&tracks[i].track_uuid, track)) {
            tracks[i].state = state;
            tracks[i].tick = timer_ms();
            return;
        }
    }
    pmitc_track_t *t = &tracks[track_pos % PMITC_MAX_TRACKS];
    track_pos++;
    t->track_uuid = *track;
    t->src_tid = src;
    t->dst_tid = dst;
    t->tick = timer_ms();
    t->state = state;
    t->used = 1;
}

bool pmitc_build_pack(pmitc_packet_t *pkt, uint8_t type,
                      const void *payload, uint32_t len) {
    if (!pkt || len > PMITC_MAX_PAYLOAD)
        return false;
    memset(pkt, 0, sizeof(*pkt));
    pkt->hdr.magic    = PMITC_MAGIC;
    pkt->hdr.version  = PMITC_VERSION;
    pkt->hdr.type     = type;
    pkt->hdr.flags    = 0;
    pkt->hdr.length   = len;
    pkt->hdr.crc32    = crc32(payload, len);           /* checksum first */
    uuid_generate(&pkt->hdr.src_uuid);
    uuid_generate(&pkt->hdr.dst_uuid);
    uuid_generate(&pkt->hdr.msg_uuid);
    uuid_generate(&pkt->hdr.track_uuid);
    pkt->hdr.seq = __atomic_fetch_add(&msg_seq, 1ull, __ATOMIC_RELAXED) + 1;
    if (len)
        memcpy(pkt->payload, payload, len);
    return true;
}

bool pmitc_check_pack(const pmitc_packet_t *pkt, const void *payload, uint32_t len) {
    if (!pkt || pkt->hdr.magic != PMITC_MAGIC || pkt->hdr.version != PMITC_VERSION)
        return false;
    if (pkt->hdr.length != len || len > PMITC_MAX_PAYLOAD)
        return false;
    return pkt->hdr.crc32 == crc32(payload, len);
}

int ipc_send(uint64_t dst_tid, const void *data, uint32_t len) {
    if (!pmitc_ready || !data || len > PMITC_MAX_PAYLOAD)
        return -1;
    /* SMP: mailboxes are rings shared by the sender core and the receiver
     * core - all queue and track mutations happen under one lock */
    uint64_t fl = spin_lock_irqsave(&pmitc_lock);
    mailbox_t *mb = box_of(dst_tid, true);
    if (!mb || mb->count >= PMITC_BOX_DEPTH) {
        spin_unlock_irqrestore(&pmitc_lock, fl);
        return -1;
    }

    pmitc_packet_t *pkt = (pmitc_packet_t *)kmalloc(sizeof(pmitc_packet_t));
    if (!pkt) {
        spin_unlock_irqrestore(&pmitc_lock, fl);
        return -1;
    }
    pmitc_build_pack(pkt, PKT_DATA, data, len);
    uuid_generate(&pkt->hdr.dst_uuid);     /* receiver identity (tid-scoped) */

    mb->slots[(mb->head + mb->count) % PMITC_BOX_DEPTH] = pkt;
    mb->count++;

    track_record(&pkt->hdr.track_uuid, 0, dst_tid, TRACK_SENT);
    spin_unlock_irqrestore(&pmitc_lock, fl);
    return (int)pkt->hdr.seq;
}

int ipc_recv(uint64_t tid, void *buf, uint32_t cap, pmitc_header_t *hdr_out) {
    if (!pmitc_ready)
        return -1;
    uint64_t fl = spin_lock_irqsave(&pmitc_lock);
    mailbox_t *mb = box_of(tid, false);
    if (!mb || mb->count == 0) {
        spin_unlock_irqrestore(&pmitc_lock, fl);
        return -1;
    }

    pmitc_packet_t *pkt = mb->slots[mb->head];
    mb->head = (mb->head + 1) % PMITC_BOX_DEPTH;
    mb->count--;

    uint32_t len = pkt->hdr.length;
    int rc = -1;
    if (len <= cap && buf) {
        if (pmitc_check_pack(pkt, pkt->payload, len)) {
            memcpy(buf, pkt->payload, len);
            track_record(&pkt->hdr.track_uuid, pkt->hdr.seq, tid, TRACK_DELIVERED);
            if (hdr_out)
                *hdr_out = pkt->hdr;
            rc = (int)len;
        } else {
            track_record(&pkt->hdr.track_uuid, pkt->hdr.seq, tid, TRACK_CORRUPT);
            kprintf("[pmitc] corrupt pack seq=%llu\n",
                    (unsigned long long)pkt->hdr.seq);
        }
    }
    kfree(pkt);
    spin_unlock_irqrestore(&pmitc_lock, fl);
    return rc;
}

/* receiver-side receipt: builds a PKT_ACK back to the original sender
 * using crypto/ack (crc32 + sha256-bound digest) */
bool ipc_ack_last(uint64_t tid, const pmitc_header_t *orig) {
    if (!orig)
        return false;
    ack_t receipt;
    uint8_t payload[sizeof(ack_t)];
    /* the receipt is over the track id, binding ack to the message */
    ack_generate(&receipt, orig->msg_uuid.b, 16,
                 orig->track_uuid.b, 16);
    memcpy(payload, &receipt, sizeof(receipt));

    uint64_t fl = spin_lock_irqsave(&pmitc_lock);
    mailbox_t *mb = box_of(tid, true);
    if (!mb || mb->count >= PMITC_BOX_DEPTH) {
        spin_unlock_irqrestore(&pmitc_lock, fl);
        return false;
    }
    pmitc_packet_t *pkt = (pmitc_packet_t *)kmalloc(sizeof(pmitc_packet_t));
    if (!pkt) {
        spin_unlock_irqrestore(&pmitc_lock, fl);
        return false;
    }
    pmitc_build_pack(pkt, PKT_ACK, payload, sizeof(payload));
    pkt->hdr.track_uuid = orig->track_uuid;   /* same trace id */

    mb->slots[(mb->head + mb->count) % PMITC_BOX_DEPTH] = pkt;
    mb->count++;
    track_record(&orig->track_uuid, orig->seq, tid, TRACK_ACKED);
    spin_unlock_irqrestore(&pmitc_lock, fl);
    return true;
}

uint32_t ipc_track_count(void) {
    uint64_t fl = spin_lock_irqsave(&pmitc_lock);
    uint32_t n = 0;
    for (uint32_t i = 0; i < PMITC_MAX_TRACKS; i++)
        if (tracks[i].used)
            n++;
    spin_unlock_irqrestore(&pmitc_lock, fl);
    return n;
}

const pmitc_track_t *ipc_track_get(uint32_t i) {
    uint64_t fl = spin_lock_irqsave(&pmitc_lock);
    const pmitc_track_t *t =
        i < PMITC_MAX_TRACKS && tracks[i].used ? &tracks[i] : 0;
    spin_unlock_irqrestore(&pmitc_lock, fl);
    return t;
}

static const char *state_name(uint8_t s) {
    switch (s) {
    case TRACK_SENT:     return "sent";
    case TRACK_DELIVERED: return "delivered";
    case TRACK_ACKED:    return "acked";
    case TRACK_CORRUPT:  return "corrupt";
    }
    return "?";
}

void ipc_track_dump(void) {
    kprintf("[pmitc] track uuid state src_seq dst tick\n");
    for (uint32_t i = 0; i < PMITC_MAX_TRACKS; i++) {
        if (!tracks[i].used)
            continue;
        char s[UUID_STR_LEN + 1];
        uuid_to_str(&tracks[i].track_uuid, s);
        kprintf("[pmitc] %s %s seq=%llu tid=%llu t=%llums\n",
                s, state_name(tracks[i].state),
                (unsigned long long)tracks[i].src_tid,
                (unsigned long long)tracks[i].dst_tid,
                (unsigned long long)tracks[i].tick);
    }
}
