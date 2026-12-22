/* The endpoint picker against the PS5's real descriptor, and event reassembly. */
#include "../src/evstream.h"
#include "../src/hci_diag.h"
#include "../src/usb_desc.h"
#include "../src/usb_rx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static int load_fixture(const char *path, uint8_t *out, int max)
{
    char line[256];
    FILE *f = fopen(path, "r");
    int n = 0;

    if (!f) return -1;
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        if (line[0] == '#') continue;
        while (*p) {
            unsigned v;
            while (*p == ' ' || *p == '\n') p++;
            if (!*p) break;
            if (sscanf(p, "%2x", &v) != 1) break;
            if (n < max) out[n++] = (uint8_t)v;
            p += 2;
        }
    }
    fclose(f);
    return n;
}

static void test_descriptor(void)
{
    uint8_t cfg[512];
    hci_function f[HCI_FUNCTIONS_MAX];
    int len = load_fixture("tests/fixtures/ps5_fw1001_config_descriptor.hex", cfg, sizeof cfg), n, i;

    printf("endpoints from the PS5 fat / firmware 10.01 descriptor\n");
    CHECK(len == 474);
    n = usb_find_hci_functions(cfg, len, f);
    CHECK(n == 2);                                  /* two HCI functions, voice interfaces skipped */
    if (n == 2) {
        /* function A: interface 0 */
        CHECK(f[0].iface == 0);
        CHECK(f[0].ep_events == 0x81 && f[0].mps_events == 16);     /* interrupt IN */
        CHECK(f[0].ep_acl_in == 0x82 && f[0].mps_acl_in == 512);    /* bulk IN */
        CHECK(f[0].ep_acl_out == 0x01 && f[0].mps_acl_out == 512);  /* first bulk OUT */
        CHECK(f[0].n_other == 2 && f[0].other[0] == 0x02 && f[0].other[1] == 0x8F);
        /* function B: interface 3 */
        CHECK(f[1].iface == 3);
        CHECK(f[1].ep_events == 0x8C && f[1].ep_acl_in == 0x8D && f[1].ep_acl_out == 0x0B);
    }

    printf("ACL out: the spare OUT numbered like the IN on the MediaTek chip, the first otherwise\n");
    if (n == 2) CHECK(usb_spare_acl_out(&f[0]) == 0x02);     /* 0x82 in -> 0x02, as WhateverPad always used */
    {
        hci_function m;
        memset(&m, 0, sizeof m);
        m.ep_events = 0x81; m.ep_acl_in = 0x82; m.ep_acl_out = 0x02;     /* first OUT already pairs */
        m.n_other = 1; m.other[0] = 0x01;
        CHECK(usb_spare_acl_out(&m) == 0);
        m.ep_acl_out = 0x01; m.other[0] = 0x03;                          /* a spare that does not pair */
        CHECK(usb_spare_acl_out(&m) == 0);
        m.n_other = 0;                                                   /* no spare at all */
        CHECK(usb_spare_acl_out(&m) == 0);
        CHECK(usb_spare_acl_out(NULL) == 0);
    }

    printf("a truncated or malformed descriptor never reads past its end\n");
    for (i = 0; i <= len; i += 7) usb_find_hci_functions(cfg, i, f);
    cfg[30] = 0;                                    /* a zero-length descriptor: stop */
    CHECK(usb_find_hci_functions(cfg, len, f) <= HCI_FUNCTIONS_MAX);
    CHECK(usb_find_hci_functions(cfg, 0, f) == 0);
}

typedef struct { uint8_t ev[8][300]; int len[8]; int n; } sink;

static void emit(void *ctx, const uint8_t *e, int len)
{
    sink *s = ctx;
    if (s->n < 8) {
        memcpy(s->ev[s->n], e, (size_t)len);
        s->len[s->n++] = len;
    }
}

static void test_evstream(void)
{
    evstream es;
    sink s;
    uint8_t big[257], two[40];
    int i;

    printf("event reassembly\n");
    evstream_init(&es);
    memset(&s, 0, sizeof s);

    /* one short event in one piece */
    {
        static const uint8_t cc[] = { 0x0E, 0x0B, 0x01, 0x05, 0x10, 0x00, 0xFD, 0x03, 0xF0, 0x08, 0x00, 0x08, 0x00 };
        evstream_feed(&es, cc, 13, 1000, emit, &s);
        CHECK(s.n == 1 && s.len[0] == 13 && memcmp(s.ev[0], cc, 13) == 0);
    }

    /* a 255+2 byte event in 16-byte pieces */
    s.n = 0;
    big[0] = 0x2F;
    big[1] = 255;
    for (i = 2; i < 257; i++) big[i] = (uint8_t)i;
    for (i = 0; i < 257; i += 16) evstream_feed(&es, big + i, 257 - i < 16 ? 257 - i : 16, 2000 + i, emit, &s);
    CHECK(s.n == 1 && s.len[0] == 257 && memcmp(s.ev[0], big, 257) == 0);

    /* two events in one piece, and one split across two */
    s.n = 0;
    memset(two, 0, sizeof two);
    two[0] = 0x0F; two[1] = 4;                      /* command status: 6 bytes */
    two[8] = 0x13; two[9] = 5;                      /* number of completed packets: 7 bytes */
    two[6] = 0x0E; two[7] = 0;                      /* a bare 2-byte event between */
    evstream_feed(&es, two, 8, 3000, emit, &s);
    CHECK(s.n == 2 && s.len[0] == 6 && s.len[1] == 2);
    evstream_feed(&es, two + 8, 3, 3001, emit, &s);
    CHECK(s.n == 2);                                /* half an event waits */
    evstream_feed(&es, two + 11, 4, 3002, emit, &s);
    CHECK(s.n == 3 && s.len[2] == 7);

    /* a lost piece: the half event is given up on, the next one is fine */
    s.n = 0;
    evstream_feed(&es, big, 16, 4000, emit, &s);    /* the start of a long event */
    CHECK(s.n == 0);
    {
        static const uint8_t cs[] = { 0x0F, 0x04, 0x00, 0x01, 0x05, 0x04 };
        evstream_feed(&es, cs, 6, 4500, emit, &s);  /* 500 ms later: the old one is dropped */
        CHECK(es.dropped == 1);
        CHECK(s.n == 1 && s.len[0] == 6 && memcmp(s.ev[0], cs, 6) == 0);
    }

    /* noise cannot overrun the buffer */
    for (i = 0; i < 1000; i++) {
        uint8_t junk[16];
        memset(junk, 0xFF, sizeof junk);
        evstream_feed(&es, junk, 16, 5000 + i, emit, &s);
    }
    CHECK(es.len < (int)sizeof es.buf);
}

static void enqueue_event(void *ctx, const uint8_t *event, int len)
{
    ring_put(ctx, event, len);
}

static void test_pause_buffers(void)
{
    usb_rx rx = {0};
    unsigned char out[32];
    /* One complete event and a partial inquiry share the last completion. */
    unsigned char events[6+256] = {0x0f,4,0,1,1,4, 0x2f,255,1,1,2,3,4,5,6,2};
    unsigned char resumed[] = {0, 5,4,0,1,0,0x13};
    unsigned char bulk[] = {1,0x20,2,0,9,8, 2,0x20,3,0,7,6,5};
    evstream_feed(&rx.es, events, sizeof events, 10, enqueue_event, &rx.events);
    CHECK(rx.events.count == 1 && rx.es.len == 256);
    /* Only 11 bytes transferred: bytes 11 and 12 are old USB buffer contents. */
    CHECK(usb_acl_feed(&rx.acl, bulk, 11) == 1 && rx.acl.count == 1);
    CHECK(!usb_rx_pause(&rx) && rx.es.len == 256 && rx.acl.count == 1);
    evstream_feed(&rx.es, resumed, 1, 11, enqueue_event, &rx.events);
    CHECK(!rx.es.len && rx.events.count == 2);
    CHECK(ring_get(&rx.events, out, sizeof out) == 6 && !memcmp(out, events, 6));
    CHECK(rx.events.len[rx.events.head] == 257);
    unsigned char complete[257];
    CHECK(ring_get(&rx.events, complete, sizeof complete) == 257);
    CHECK(!memcmp(complete, events+6, 256) && complete[256] == 0);
    CHECK(!usb_rx_pause(&rx)); /* truncated L2CAP header still waiting for dispatch */
    CHECK(ring_get(&rx.acl, out, sizeof out) == 6);
    unsigned char whole[] = {1,32,5,0, 1,0,66,0,0xa1};
    CHECK(usb_acl_feed(&rx.acl, whole, sizeof whole) == 1);
    evstream_feed(&rx.es, events, 6, 12, enqueue_event, &rx.events);
    CHECK(usb_rx_pause(&rx));
    CHECK(!rx.es.len && !ring_get(&rx.acl, out, sizeof out));
    CHECK(!usb_acl_feed(&rx.acl, bulk+11, 2));
    CHECK(usb_acl_feed(&rx.acl, bulk+6, 7) == 1);
    CHECK(ring_get(&rx.acl, out, sizeof out) == 7 && !memcmp(out, bulk+6, 7));
    /* Complete events stay queued across an admitted pause. */
    evstream_feed(&rx.es, resumed+1, 6, 60012, enqueue_event, &rx.events);
    CHECK(ring_get(&rx.events, out, sizeof out) == 6 && !memcmp(out, events, 6));
    CHECK(ring_get(&rx.events, out, sizeof out) == 6 && !memcmp(out, resumed+1, 6));
    CHECK(!rx.events.count && !rx.es.len);

    /* Even a split new header must survive. */
    CHECK(usb_rx_pause(&rx));
    evstream_feed(&rx.es, resumed+1, 1, 120100, enqueue_event, &rx.events);
    evstream_feed(&rx.es, resumed+2, 5, 120101, enqueue_event, &rx.events);
    CHECK(ring_get(&rx.events, out, sizeof out) == 6 && !memcmp(out, resumed+1, 6));

    /* 65 bytes outstanding: keep reading, including a coalesced disconnect. */
    evstream_feed(&rx.es, events+6, 192, 120102, enqueue_event, &rx.events);
    CHECK(!usb_rx_pause(&rx));
    evstream_feed(&rx.es, events+198, 16, 120103, enqueue_event, &rx.events);
    CHECK(!usb_rx_pause(&rx) && rx.es.len == 208);
    evstream_feed(&rx.es, events+214, 48, 120104, enqueue_event, &rx.events);
    CHECK(!usb_rx_pause(&rx) && rx.es.len == 256);
    evstream_feed(&rx.es, resumed, sizeof resumed, 120105, enqueue_event, &rx.events);
    CHECK(ring_get(&rx.events, complete, sizeof complete) == 257);
    CHECK(ring_get(&rx.events, out, sizeof out) == 6 && !memcmp(out, resumed+1, 6));
    CHECK(!rx.events.count && !rx.es.len);
    CHECK(usb_rx_pause(&rx));
    evstream_feed(&rx.es, resumed+1, 6, 180105, enqueue_event, &rx.events);
    CHECK(ring_get(&rx.events, out, sizeof out) == 6 && !memcmp(out, resumed+1, 6));
    CHECK(!rx.events.count && !rx.es.len);

    /* Refuse even at one header byte. A later clean pause still works. */
    evstream_feed(&rx.es, resumed+1, 1, 180106, enqueue_event, &rx.events);
    CHECK(!usb_rx_pause(&rx) && rx.es.len == 1);
    evstream_feed(&rx.es, resumed+2, 5, 180107, enqueue_event, &rx.events);
    CHECK(ring_get(&rx.events, out, sizeof out) == 6 && !memcmp(out, resumed+1, 6));
    CHECK(usb_rx_pause(&rx));
    evstream_feed(&rx.es, events+6, 256, 240107, enqueue_event, &rx.events);
    CHECK(!rx.events.count && rx.es.len == 256);
    evstream_feed(&rx.es, resumed, 1, 240108, enqueue_event, &rx.events);
    CHECK(rx.events.count == 1 && rx.events.len[rx.events.head] == 257 && !rx.es.len);
}

static void test_key_diagnostics(void)
{
    /* D: synthetic command/event headers, address, marker key and truncations.
     * Exercise the actual USB diagnostic copy and formatter, not the device. */
    static const struct {
        hci_diag_kind kind;
        unsigned char prefix[15];
        int start, len;
    } cases[] = {
        {HCI_DIAG_COMMAND, {0x0b,4,22,1,2,3,4,5,6}, 9,25},
        {HCI_DIAG_COMMAND, {0x11,0x0c,23,1}, 10,26},
        {HCI_DIAG_COMMAND, {0x17,0x20,32}, 3,35},
        {HCI_DIAG_COMMAND, {0x19,0x20,28}, 15,31},
        {HCI_DIAG_COMMAND, {0x1a,0x20,18}, 5,21},
        {HCI_DIAG_COMMAND, {0x27,0x20,39}, 10,42},
        {HCI_DIAG_EVENT, {0x18,23,1,2,3,4,5,6}, 8,25},
        {HCI_DIAG_EVENT, {0x15,23,1,1,2,3,4,5,6}, 9,25},
        {HCI_DIAG_EVENT, {0x3e,34,9,0}, 4,36},
    };
    hci_diag_sample sample;
    char hex[3 * 24 + 1];
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        unsigned char packet[48] = {0}, original[48];
        memcpy(packet, cases[i].prefix, cases[i].start);
        memset(packet + cases[i].start, 0xed, cases[i].len - cases[i].start);
        memcpy(original, packet, sizeof packet);
        for (int len = cases[i].len; len >= cases[i].start; len--) {
            hci_diag_capture(&sample, cases[i].kind, packet, len);
            hci_diag_format(hex, &sample);
            CHECK(!strstr(hex, "ed "));
            CHECK(!memcmp(packet, original, sizeof packet));
            CHECK(strlen(hex) == (size_t)cases[i].start * 3);
        }
    }
    /* D: ordinary command payload must still be diagnosable. */
    unsigned char ordinary[] = {6,4,3,2,0,0xed};
    hci_diag_capture(&sample, HCI_DIAG_COMMAND, ordinary, sizeof ordinary);
    hci_diag_format(hex, &sample);
    CHECK(!strcmp(hex, "06 04 03 02 00 ed "));
}

int main(void)
{
    test_descriptor();
    test_evstream();
    test_pause_buffers();
    test_key_diagnostics();
    printf(g_fail ? "%d check(s) failed\n" : "all usb checks passed\n", g_fail);
    return g_fail != 0;
}
