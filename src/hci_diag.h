#ifndef PH_HCI_DIAG_H
#define PH_HCI_DIAG_H

#include "util.h"

#include <stdio.h>
#include <string.h>

typedef enum { HCI_DIAG_COMMAND, HCI_DIAG_EVENT } hci_diag_kind;
typedef struct {
    unsigned char bytes[24];
    int len;
    hci_diag_kind kind;
} hci_diag_sample;

/* Retain only the prefix before the first key, even for a short packet.
 * Command lengths here exclude the three-byte wire header. */
static inline int hci_diag_params(unsigned op, int len)
{
    int limit;
    switch (op & 0xffff) {
    case 0x040b: limit = 6; break;   /* Link Key Request Reply */
    case 0x0c11: limit = 7; break;   /* Write Stored Link Key */
    case 0x2017: return 0;           /* LE Encrypt */
    case 0x2019: limit = 12; break;  /* LE Start Encryption */
    case 0x201a: limit = 2; break;   /* LE Long Term Key Request Reply */
    case 0x2027: limit = 7; break;   /* LE resolving list: identity keys */
    default: return len;
    }
    return len < limit ? len : limit;
}

static inline int hci_diag_event(const unsigned char *ev, int len)
{
    if (len < 3) return len;
    if (ev[0] == 0x18 && len > 8) return 8; /* Link Key Notification */
    if (ev[0] == 0x15 && len > 9) return 9; /* Return Link Keys */
    if (ev[0] == 0x3e && ev[2] == 9 && len > 4) return 4; /* LE DHKey */
    return len;
}

static inline void hci_diag_capture(hci_diag_sample *sample, hci_diag_kind kind,
                                    const unsigned char *packet, int len)
{
    /* Even a plausible header can be the tail of a lost event. Retain
     * the diagnostic width but no incoming bytes from the shared stream. */
    sample->kind = kind;
    if (kind == HCI_DIAG_EVENT) len = hci_diag_event(packet, len);
    else if (len >= 3) len = 3 + hci_diag_params(le16(packet), len - 3);
    sample->len = len > 24 ? 24 : len > 0 ? len : 0;
    if (kind == HCI_DIAG_COMMAND && sample->len)
        memcpy(sample->bytes, packet, (size_t)sample->len);
}

static inline void hci_diag_format(char hex[3 * 24 + 1], const hci_diag_sample *sample)
{
    hex[0] = 0;
    for (int k = 0; k < sample->len; k++) {
        if (sample->kind == HCI_DIAG_EVENT) memcpy(hex + 3 * k, "-- ", 4);
        else snprintf(hex + 3 * k, 4, "%02x ", sample->bytes[k]);
    }
}

#endif
