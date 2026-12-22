/* USB receive queues and packet boundaries, independent of device ioctls. */
#ifndef PH_USB_RX_H
#define PH_USB_RX_H

#include "evstream.h"
#include "hci.h"
#include "util.h"

#include <string.h>

#define RING 64

typedef struct {
    unsigned char pkt[RING][HCI_PKT_MAX];
    int len[RING];
    int head, count;
} ring;

typedef struct usb_rx {
    ring events, acl;
    evstream es;
} usb_rx;

static inline void ring_put(ring *r, const unsigned char *p, int n)
{
    if (n > HCI_PKT_MAX) n = HCI_PKT_MAX;
    if (r->count == RING) {
        r->head = (r->head + 1) % RING;
        r->count--;
    }
    int slot = (r->head + r->count) % RING;
    memcpy(r->pkt[slot], p, (size_t)n);
    r->len[slot] = n;
    r->count++;
}

static inline int ring_get(ring *r, unsigned char *out, int max)
{
    if (!r->count) return 0;
    int n = r->len[r->head] < max ? r->len[r->head] : max;
    memcpy(out, r->pkt[r->head], (size_t)n);
    r->head = (r->head + 1) % RING;
    r->count--;
    return n;
}

/* Only whole ACL packets within this completion. L2CAP spans packets in on_acl. */
static inline unsigned usb_acl_feed(ring *acl, const unsigned char *p, int n)
{
    unsigned seen = 0;
    while (n >= 4) {
        int total = 4 + (int)le16(p + 2);
        if (total > n) break;
        ring_put(acl, p, total);
        seen++;
        p += total;
        n -= total;
    }
    return seen;
}

/* Completions can race USB STOP. Do not discard the start of a frame
 * waiting in the ACL ring, even before on_acl has seen it. */
static inline int usb_rx_can_pause(const usb_rx *rx)
{
    if (rx->es.len) return 0;
    for (int i = 0; i < rx->acl.count; i++) {
        int slot = (rx->acl.head + i) % RING;
        const unsigned char *p = rx->acl.pkt[slot];
        int n = rx->acl.len[slot];
        if (n < 8 || (le16(p) & 0x3000) == 0x1000 ||
            le16(p + 2) + 4 != (unsigned)n || le16(p + 4) + 8 != (unsigned)n)
            return 0;
    }
    return 1;
}

static inline int usb_rx_pause(usb_rx *rx)
{
    if (!usb_rx_can_pause(rx)) return 0;
    rx->acl.count = 0;
    return 1;
}

#endif
