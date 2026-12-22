#include "evstream.h"

#include <string.h>

void evstream_init(evstream *s)
{
    memset(s, 0, sizeof *s);
}

void evstream_pause(evstream *s)
{
    if (!s->len) return;
    /* Keep only the bound, never splice old bytes into a new event. */
    int remaining = s->len == 1 ? 256 : 2 + s->buf[1] - s->len;
    unsigned dropped = s->dropped + 1;
    evstream_init(s);
    s->interrupted = remaining;
    s->dropped = dropped;
}

void evstream_feed(evstream *s, const uint8_t *piece, int len, long now,
                   evstream_emit emit, void *ctx)
{
    if (len <= 0) return;
    /* Zero cannot start an HCI event. An interrupted inquiry can leave
     * padding alone or before a new header in the same read. Another
     * reader may have taken any or all of it: never skip a possible type,
     * even if the new header itself is split across reads. */
    while (s->interrupted && len && !piece[0]) {
        s->interrupted--;
        piece++;
        len--;
    }
    if (!len) return;
    s->interrupted = 0;
    if (s->len && now - s->t_last > EVSTREAM_TIMEOUT) {
        s->len = 0;                 /* the rest of that event is not coming */
        s->dropped++;
    }
    s->t_last = now;

    while (len > 0) {
        int room = (int)sizeof s->buf - s->len, take = len < room ? len : room;

        memcpy(s->buf + s->len, piece, (size_t)take);
        s->len += take;
        piece += take;
        len -= take;

        for (;;) {
            int need;
            if (s->len < 2) break;
            need = 2 + s->buf[1];
            if (s->len < need) break;
            emit(ctx, s->buf, need);
            memmove(s->buf, s->buf + need, (size_t)(s->len - need));
            s->len -= need;
        }
    }
}
