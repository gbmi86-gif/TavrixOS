/* ipc/pmitc.h - Pack Messenger Integrity Track Checksum.
 * P = pack, M = messenger, I = integrity (uuid ids), T = track, C = crc32.
 * Each pack carries source/destination/message/track UUIDs plus a crc32
 * of the payload; receivers verify integrity and can answer with a
 * crypto/ack receipt. Track records trace SENT -> DELIVERED -> ACKED. */
#ifndef TAVRIX_PMITC_H
#define TAVRIX_PMITC_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "uuid.h"

#define PMITC_MAGIC    0x43544D50u    /* "PMTC" little-endian */
#define PMITC_VERSION  1u
#define PMITC_MAX_PAYLOAD 256u
#define PMITC_MAX_BOXES   16u
#define PMITC_BOX_DEPTH   16u
#define PMITC_MAX_TRACKS  128u

typedef enum {
    PKT_DATA = 1,
    PKT_ACK  = 2
} pmitc_pkt_type_t;

typedef enum {
    TRACK_SENT = 0,
    TRACK_DELIVERED,
    TRACK_ACKED,
    TRACK_CORRUPT
} pmitc_track_state_t;

typedef struct {
    uint32_t magic;                 /* PMITC_MAGIC                     */
    uint8_t  version;               /* PMITC_VERSION                   */
    uint8_t  type;                  /* pmitc_pkt_type_t                */
    uint16_t flags;
    uint32_t length;                /* payload bytes                   */
    uint32_t crc32;                 /* integrity checksum of payload   */
    uuid_t   src_uuid;              /* sender identity                 */
    uuid_t   dst_uuid;              /* receiver identity               */
    uuid_t   msg_uuid;              /* unique message id               */
    uuid_t   track_uuid;            /* trace id shared on ack          */
    uint64_t seq;                   /* sender sequence counter         */
} pmitc_header_t;

typedef struct {
    pmitc_header_t hdr;
    uint8_t payload[PMITC_MAX_PAYLOAD];
} pmitc_packet_t;

typedef struct {
    uuid_t   track_uuid;
    uint64_t src_tid, dst_tid;
    uint64_t tick;
    uint8_t  state;                 /* pmitc_track_state_t             */
    uint8_t  used;
} pmitc_track_t;

void pmitc_init(void);

/* pack construction + integrity check (messenger wire format) */
bool pmitc_build_pack(pmitc_packet_t *pkt, uint8_t type,
                      const void *payload, uint32_t len);
bool pmitc_check_pack(const pmitc_packet_t *pkt, const void *payload, uint32_t len);

/* messenger API (per-thread mailboxes, non-blocking) */
int  ipc_send(uint64_t dst_tid, const void *data, uint32_t len);
int  ipc_recv(uint64_t tid, void *buf, uint32_t cap, pmitc_header_t *hdr_out);
bool ipc_ack_last(uint64_t tid, const pmitc_header_t *orig);

/* track (trace) table */
uint32_t ipc_track_count(void);
const pmitc_track_t *ipc_track_get(uint32_t i);
void ipc_track_dump(void);

#endif /* TAVRIX_PMITC_H */
