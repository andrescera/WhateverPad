/* Goodbye commands from the console's handle and page-scan activity values. */
#include "../src/radio.h"
#include "../src/ps5_power.h"
#include "../src/host_int.h"
#include "../src/log.h"
#include "../src/evstream.h"
#include "../src/usb_rx.h"
#include "../src/hci_diag.h"
#include "../src/util.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static int stop_requested(void *ud)
{
    (void)ud;
    return 0;
}

static int stop_before_transport(void *ud)
{
    int *calls = ud;
    return ++*calls == 1;
}

static void test_key_trace(void)
{
    /* D: synthetic key notification and LE encryption command. Stop the
     * raw dialog after logging but before any transport operation. */
    int calls = 0, len, trace = g_tune.trace;
    host_t h = { .ev = { .running=stop_before_transport, .ud=&calls } };
    unsigned char ev[25] = {0x18,23,1,2,3,4,5,6}, params[28] = {2}, reply[16];
    char out[1024];
    unsigned long from = log_seq();
    memset(ev+8, 0xed, 16);
    memset(params+12, 0xed, 16);
    h.hci.framed_events = 1; /* D: explicit whole-event input, not a USB stream */
    h.links[0].used = 1;
    g_tune.trace = 1;
    on_event(&h, ev, sizeof ev);
    CHECK(!host_raw_cmd(&h, 0x2019, params, sizeof params, reply, &len));
    g_tune.trace = trace;
    log_since(from, out, sizeof out);
    CHECK(strstr(out, "18 17 01 02 03 04 05 06 ") && strstr(out, "2019: 02 00 "));
    CHECK(!strstr(out, "ed "));
}

static void opening_stop_table(void)
{
    host_t h = { .ev.running = stop_requested };
    unsigned char reply[16];
    int len = 1;
    /* D: Stop at wait, retry, optional setup, publication or Pair. */
    puts("C03: opening cancellation");
    CHECK(may_continue(0, 0, POWER_UNKNOWN));
    CHECK(may_continue(0, 0, POWER_WORKING));
    CHECK(!may_continue(1, 0, POWER_WORKING));
    CHECK(!may_continue(0, 1, POWER_UNKNOWN));
    CHECK(!may_continue(0, 0, POWER_GOING_TO_REST));
    CHECK(!may_continue(0, 0, POWER_IN_REST));
    /* D: no transport installed: cancellation must precede any use. */
    h.cc_op = OP_READ_BUFFER_SIZE;
    host_poll(&h, 0);
    CHECK(!hci_sync(&h, OP_READ_BUFFER_SIZE, NULL, 0));
    CHECK(!send_cmd(&h, OP_INQUIRY_CANCEL, NULL, 0));
    CHECK(!host_raw_cmd(&h, OP_READ_BUFFER_SIZE, NULL, 0, reply, &len) && len == 0);
    le_setup(&h);
    CHECK(!h.le_pk_pending && !h.reply_waits);
    CHECK(!host_pair(&h, 60) && !h.pair_until);
    CHECK(opening_result(host_running(&h), 1) == OPEN_RELEASE);
    CHECK(opening_result(host_running(&h), 0) == OPEN_ABORT);
    CHECK(opening_result(1, 0) == OPEN_RETRY);
    CHECK(opening_result(1, 1) == OPEN_PUBLISH);
}

static void inquiry_ownership_table(void)
{
    /* D: foreign status admitted during setup, Stop at ordinary send.
     * Also cover late release after opening and a submitted own search. */
    const unsigned char busy[] = { 0x0f, 4, 0x0c, 1, 1, 4 };
    const unsigned char ok[] = { 0x0f, 4, 0, 1, 1, 4 };
    const unsigned char rejected[] = { 0x0f, 4, 1, 1, 1, 4 };
    const unsigned char done[] = { 1, 1, 0 };
    const unsigned char complete[] = { 0x0e, 4, 1, 1, 4, 0 };
    radio_cmd cmds[RADIO_CMD_MAX];
    host_t h = { .opening = 1, .ev.running = stop_requested };
    int n;

    CHECK(!inquiry_status_owned(0, OP_INQUIRY));
    CHECK(inquiry_status_owned(1, OP_INQUIRY));
    CHECK(!inquiry_status_owned(1, OP_INQUIRY_CANCEL));
    on_event(&h, busy, sizeof busy);
    n = host_goodbye(&h, cmds);
    printf("C03: interrupted opening goodbyes=%d first=%#06x\n", n, n ? cmds[0].op : 0);
    CHECK(n == 0 && !h.inquiring);
    on_event(&h, complete, sizeof complete);
    CHECK(!h.cc_op && !h.inquiring);
    h.opening = 0;
    on_event(&h, busy, sizeof busy);
    CHECK(host_goodbye(&h, cmds) == 0);
    h.inquiring = INQUIRY_PENDING;
    CHECK(host_goodbye(&h, cmds) == 1 && cmds[0].op == OP_INQUIRY_CANCEL);
    on_event(&h, ok, sizeof ok);
    on_event(&h, rejected, sizeof rejected);
    CHECK(h.inquiring == INQUIRY_ACTIVE);
    CHECK(host_goodbye(&h, cmds) == 1 && cmds[0].op == OP_INQUIRY_CANCEL);
    on_event(&h, done, sizeof done);
    on_event(&h, busy, sizeof busy);
    CHECK(host_goodbye(&h, cmds) == 0);
    h.inquiring = INQUIRY_PENDING;
    on_event(&h, busy, sizeof busy);
    CHECK(h.inquiring == INQUIRY_BUSY && host_goodbye(&h, cmds) == 0);
}

static long tick;
static long test_time(void) { return tick; }

/* Independent oracle from the pre-code decision table. Letters are new
 * states; symbols are actions without a state change. Last two columns:
 * stale reply and lost Cancel watchdog. */
static void search_cells(void)
{
    const char states[] = "IPABCKFUVRTWQHZ";
    const char *rows[] = {
        /*   new poll sent A R B D X C + - pause quiet veto end stop stale late */
        /* I */ "*>P.....F..Q...Z..",
        /* P */ "*..AIBI<C..!...Z..",
        /* A */ "*.....I<K..!...Z..",
        /* B */ "*.....IIF..!...Z..",
        /* C */ "*..KFFF..IU!...Z.U",
        /* K */ "*.....F..IV!...Z.V",
        /* F */ "*>P......II!...Z.I",
        /* U */ "*>RVIII....!...Z..",
        /* V */ "*>R...I....!...Z..",
        /* R */ "*..AWWP<T..!...Z..",
        /* T */ "*..KKKC..IV!...Z.V",
        /* W */ "*.....IV...!...Z..",
        /* Q */ "!..........!HI.Z..",
        /* H */ "!..........!..IZ..",
        /* Z */ "!..........!......",
    };
    _Static_assert(sizeof states-1 == SEARCH_STATES, "state inventory");
    _Static_assert(sizeof rows / sizeof *rows == SEARCH_STATES, "row inventory");
    int bad = 0;
    for (int s = 0; s < SEARCH_STATES; s++) {
        CHECK(strlen(rows[s]) == SEARCH_EVENTS);
        if (strlen(rows[s]) != SEARCH_EVENTS) continue;
        for (int e = 0; e < SEARCH_EVENTS; e++) {
            char cell = rows[s][e];
            const char *next = strchr(states, cell);
            search_action action = next ? SEARCH_CHANGE : cell == '*' ? SEARCH_ARM :
                cell == '>' ? SEARCH_SEND : cell == '<' ? SEARCH_CANCEL :
                cell == '!' ? SEARCH_DENY : SEARCH_IGNORE;
            search_step got = search_decide(s, e);
            int ok = got.action == action && got.next == (search_state)(next ? next-states : s);
            if (!ok) {
                bad++;
                printf("cell %c event %d expected %c got %d/%d\n", states[s], e, cell, got.next, got.action);
            }
            CHECK(ok);
        }
    }
    printf("search cells: %d tested, %d mismatches\n", SEARCH_STATES*SEARCH_EVENTS, bad);
}

/* Record real host submissions, not scheduler intent. No device or generated
 * replies: the test supplies the review's event bytes directly to on_event. */
typedef struct { int inquiries, cancels, quiet, reads, deny_reads, bad_plan; long last; } search_log;

static int record_command(void *ctx, unsigned op, const void *params, int len)
{
    search_log *log = ctx;
    if (op == OP_INQUIRY) {
        CHECK(len == 5 && ((const unsigned char *)params)[3] == 8);
        log->inquiries++;
        log->last = tick;
    } else if (op == OP_INQUIRY_CANCEL) {
        CHECK(len == 0);
        log->cancels++;
    } else CHECK(0);
    return 1;
}

static int continuous_reads(void *ctx, int ev, int acl, long until, const char *reason)
{
    search_log *log = ctx;
    (void)reason;
    log->reads++;
    if (!ev && !acl) {
        log->quiet++;
        return 1;
    }
    if (ev != 1 || acl != 1 || until != LONG_MAX) log->bad_plan++;
    return !log->deny_reads && ev == 1 && acl == 1;
}

static int no_packets(void *ctx, unsigned char *p, int size)
{
    (void)ctx; (void)p; (void)size;
    return 0;
}

static int poll_now(void *ctx, int timeout)
{
    (void)ctx; (void)timeout;
    return 0;
}

static void regression_missed_complete_renewed_pair(void)
{
    static const hci_ops ops = {.cmd=record_command, .set_reads=continuous_reads,
        .pump=poll_now, .next_event=no_packets, .next_acl=no_packets};
    const unsigned char ok[] = {15,4,0,1,1,4}, done[] = {1,1,0};
    const unsigned char refused[] = {14,4,1,2,4,12}, cancelled[] = {14,4,1,2,4,0};
    const unsigned char input[] = {1,32,15,0,11,0,66,0,161,1,128,128,128,128,8,0,0,0,0};
    int light = g_tune.ps_light;
    g_tune.ps_light = 0; /* R4: no unrelated synchronous page-scan tuning */
    ph_clock_hook = test_time;
    for (int variant = 0; variant < 7; variant++) {
        int watchdog = variant == 1;
        search_log log = {0};
        host_t h = {.hci={.ops=&ops,.ctx=&log}, .ps_check_at=LONG_MAX};
        tick = 1000000;
        link_t *l = link_new(&h, (const unsigned char[]){1,2,3,4,5,6});
        l->connected = l->handle = l->ready = l->announced = 1;
        l->auth_ok = l->enc_on = l->ids_known = l->init_done = 1;
        l->t_secure = l->t_conn = l->last_acl = tick;
        l->ctrl.st = l->intr.st = CH_OPEN;
        l->prof = profile_find(0x054c,0x05c4);
        CHECK(host_pair(&h, 60));
        tick += watchdog ? 0 : variant == 6 ? 59996 : 49756;
        on_acl(&h, input, sizeof input);
        host_poll(&h, 0);
        CHECK(log.inquiries == 1);
        tick += 4;
        if (variant != 6) on_event(&h, ok, sizeof ok);
        tick = watchdog ? 1014244 : 1060000;
        on_acl(&h, input, sizeof input);
        host_poll(&h, 0);
        CHECK(log.cancels == 1);
        tick += 4;
        if (variant == 6) {
            /* R3 through the actual expiry poll, without setting an internal state. */
            on_event(&h, (const unsigned char[]){15,4,12,1,1,4}, 6);
            CHECK(!host_request_pause(&h));
            on_event(&h, refused, sizeof refused);
            CHECK(host_request_pause(&h));
            continue;
        }
        if (variant == 2 || variant == 3 || variant == 5) {
            tick += 2000;
            host_poll(&h, 0);
            CHECK(!host_request_pause(&h));
            if (variant == 2) {
                /* A late success during idle still settles the old round. */
                on_event(&h, cancelled, sizeof cancelled);
                CHECK(host_pause_status(&h, tick) == PAUSE_AVAILABLE);
                continue;
            }
            if (variant == 5) {
                CHECK(host_pair(&h, 60));
                log.deny_reads = 1;
                host_poll(&h, 0);
                CHECK(log.inquiries == 1);
                log.deny_reads = 0;
                on_event(&h, cancelled, sizeof cancelled);
                CHECK(h.inquiring == INQUIRY_IDLE && !h.cancel_pending);
            }
        } else on_event(&h, refused, sizeof refused);
        CHECK(host_pause_status(&h, tick) == PAUSE_SEARCH);
        if (watchdog) {
            host_poll(&h, 0);
            CHECK(log.inquiries == 2);
            if (log.inquiries == 2) {
                on_event(&h, ok, sizeof ok);
                tick += 10240;
                on_event(&h, done, sizeof done);
            }
        }
        if (variant == 4) {
            CHECK(host_pair(&h, 60));
            host_poll(&h, 0);
            CHECK(log.inquiries == 2);
            on_event(&h, (const unsigned char[]){15,4,12,1,1,4}, 6);
            tick += 60000;
            on_acl(&h, input, sizeof input);
            host_poll(&h, 0);
            CHECK(!host_request_pause(&h)); /* replacement refused, old end unknown */
        }
        int before = log.inquiries, cancels = log.cancels;
        CHECK(host_pair(&h, 60));
        long end = tick + 60000;
        for (; tick <= end; tick += 4) {
            on_acl(&h, input, sizeof input);
            if (log.inquiries > before && tick == log.last + 10240)
                on_event(&h, done, sizeof done);
            host_poll(&h, 0);
            if (tick == log.last) {
                if (variant == 3 && log.inquiries == before+1) {
                    /* Old cancel and completion before replacement status. */
                    on_event(&h, cancelled, sizeof cancelled);
                    on_event(&h, done, sizeof done);
                    CHECK(h.inquiring == INQUIRY_PENDING);
                }
                on_event(&h, ok, sizeof ok);
            }
            if (tick < end && host_pause_status(&h, tick) != PAUSE_SEARCH) {
                CHECK(0);
                break;
            }
        }
        printf("R4 variant=%d renewed Classic inquiries=%d\n", variant, log.inquiries-before);
        CHECK(log.inquiries-before == 6 && log.cancels-cancels == 1);
        CHECK(!host_request_pause(&h));
        if (log.cancels > cancels) on_event(&h, cancelled, sizeof cancelled);
        CHECK(host_connected(&h, 0) && host_request_pause(&h));
        if (host_pausing(&h)) {
            host_poll(&h, 0);
            CHECK(log.quiet == 1 && host_pause_left(&h) == 60);
            int reads = log.reads, sent = log.inquiries + log.cancels;
            CHECK(!host_pair(&h, 60));
            tick += 59999;
            host_poll(&h, 0);
            CHECK(log.reads == reads && log.inquiries + log.cancels == sent);
            CHECK(host_pause_left(&h) == 1);
            tick++;
            host_poll(&h, 0);
            CHECK(!host_pausing(&h) && log.reads > reads && log.quiet == 1);
            CHECK(!log.bad_plan);
            CHECK(host_connected(&h, 0) && host_pause_status(&h, tick) == PAUSE_AVAILABLE);
        }
    }
    g_tune.ps_light = light;
    ph_clock_hook = NULL;
}

static void regression_late_inquiry_refusal(void)
{
    /* R3: last Inquiry at +59996, expiry poll at +60000, next drain
     * at +60004. Order variants use the same production reply handlers.
     * A/R: status accepted/refused, D: Inquiry Complete, +/-: Cancel
     * completion, S: scan disabled. Each digit is availability after it. */
    static const struct { const char *before, *after, *available; } cases[] = {
        {"", "RS-", "001"}, {"", "-SR", "001"}, {"", "R-S", "001"},
        {"", "SR+", "001"}, {"", "S+R", "011"}, {"", "S+A", "011"},
        {"", "AS+", "001"}, {"A", "S+", "01"}, {"A", "S-D", "001"},
        {"", "-SAD", "0001"}, {"", "DS-", "001"}, {"A", "D-S", "001"},
        {"A", "RS-D", "0001"}, {"", "S-", "00"}, {"", "SR", "00"},
    };
    const unsigned char accepted[] = {15,4,0,1,1,4}, refused[] = {15,4,12,1,1,4};
    const unsigned char done[] = {1,1,0}, scan[] = {14,4,1,12,32,0};
    const unsigned char cancelled[] = {14,4,1,2,4,0}, failed[] = {14,4,1,2,4,12};
    const unsigned char cancel_error[] = {15,4,12,1,2,4}, inquiry_error[] = {14,4,1,1,4,1};
    ph_clock_hook = test_time;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        volatile int pair = 0;
        host_t h = {.pair_until=60000, .ev.pair_request=&pair};
        h.links[0].used = h.links[0].connected = h.links[0].ready = 1;
        tick = 59996;
        search_submitted(&h, OP_INQUIRY, NULL, 0);
        h.inquiring = INQUIRY_PENDING;
        CHECK(host_pause_status(&h, tick) == PAUSE_SEARCH);
        if (*cases[i].before) on_event(&h, accepted, sizeof accepted);
        tick = 60000;
        CHECK(host_pause_status(&h, tick) == PAUSE_SEARCH);
        search_submitted(&h, OP_LE_SET_SCAN_ENABLE, (const unsigned char[]){0,0}, 2);
        search_submitted(&h, OP_INQUIRY_CANCEL, NULL, 0);
        CHECK(h.inquiring == (*cases[i].before ? CANCEL_ACTIVE : CANCEL_PENDING));
        tick = 60004;
        printf("Inquiry expiry: %s | %s\n", cases[i].before, cases[i].after);
        for (int j = 0; cases[i].after[j]; j++) {
            char c = cases[i].after[j];
            const unsigned char *event = c == 'A' ? accepted : c == 'R' ? refused :
                c == 'S' ? scan : c == 'D' ? done : c == '+' ? cancelled : failed;
            on_event(&h, event, event[1]+2);
            CHECK(h.inquiring == INQUIRY_IDLE || h.inquiring == CANCEL_PENDING ||
                  h.inquiring == CANCEL_ACTIVE || h.inquiring == CANCEL_FINISHED ||
                  h.inquiring == UNCONFIRMED_PENDING || h.inquiring == UNCONFIRMED_ACTIVE);
            CHECK(search_decide(h.inquiring, SEARCH_EXPIRE).action != SEARCH_CANCEL);
            CHECK(host_pause_status(&h, tick) ==
                  (cases[i].available[j] == '1' ? PAUSE_AVAILABLE : PAUSE_SEARCH));
        }
        tick += 600000;
        int settled = cases[i].available[strlen(cases[i].after)-1] == '1';
        CHECK(host_request_pause(&h) == settled);
        if (settled) h.inquiring = search_decide(h.inquiring, SEARCH_VETO).next;
        pair = 1;
        CHECK(host_pause_status(&h, tick) == PAUSE_SEARCH);
        h.closing = 1;
        CHECK(!host_request_pause(&h));
    }
    /* An explicit command error is terminal even in the alternate envelope.
     * A successful Cancel does not authorize a delayed status to act on I2. */
    host_t h = {0};
    h.links[0].used = h.links[0].connected = h.links[0].ready = 1;
    search_submitted(&h, OP_INQUIRY, NULL, 0);
    search_submitted(&h, OP_INQUIRY_CANCEL, NULL, 0);
    on_event(&h, inquiry_error, sizeof inquiry_error);
    CHECK(h.inquiring == CANCEL_FINISHED && host_pause_status(&h, tick) == PAUSE_SEARCH);
    on_event(&h, cancel_error, sizeof cancel_error);
    CHECK(host_pause_status(&h, tick) == PAUSE_AVAILABLE);
    search_submitted(&h, OP_INQUIRY, NULL, 0);
    search_submitted(&h, OP_INQUIRY_CANCEL, NULL, 0);
    on_event(&h, cancelled, sizeof cancelled);
    CHECK(host_pause_status(&h, tick) == PAUSE_AVAILABLE);
    search_submitted(&h, OP_INQUIRY, NULL, 0);
    h.inquiring = INQUIRY_PENDING;
    on_event(&h, refused, sizeof refused);
    CHECK(h.inquiring == INQUIRY_PENDING && host_pause_status(&h, tick) == PAUSE_SEARCH);
    on_event(&h, accepted, sizeof accepted);
    CHECK(h.inquiring == INQUIRY_ACTIVE);
    on_event(&h, done, sizeof done);
    CHECK(host_pause_status(&h, tick) == PAUSE_AVAILABLE);
    /* The poll sees a busy refusal before expiry, not after it. The
     * existing backoff belongs to the search, not to the live command. */
    tick = 59996;
    h.pair_until = 60000;
    search_submitted(&h, OP_INQUIRY, NULL, 0);
    h.inquiring = INQUIRY_PENDING;
    on_event(&h, refused, sizeof refused);
    radio_cmd cmds[RADIO_CMD_MAX];
    CHECK(h.inquiring == INQUIRY_BUSY && host_goodbye(&h, cmds) == 1 && cmds[0].op == OP_DISCONNECT);
    CHECK(host_pause_status(&h, tick) == PAUSE_SEARCH);
    tick = 60000;
    h.inquiring = search_decide(h.inquiring, SEARCH_EXPIRE).next;
    CHECK(host_pause_status(&h, tick) == PAUSE_AVAILABLE);
    /* Another Pair cannot overwrite a submitted or accepted round. */
    search_submitted(&h, OP_INQUIRY, NULL, 0);
    CHECK(!send_cmd(&h, OP_INQUIRY, NULL, 0));
    on_event(&h, refused, sizeof refused - 1);
    CHECK(host_pause_status(&h, tick) == PAUSE_SEARCH);
    on_event(&h, accepted, sizeof accepted);
    CHECK(!send_cmd(&h, OP_INQUIRY, NULL, 0));
    on_event(&h, refused, sizeof refused);
    CHECK(host_pause_status(&h, tick) == PAUSE_SEARCH);
    on_event(&h, done, sizeof done);
    CHECK(host_pause_status(&h, tick) == PAUSE_AVAILABLE);
    ph_clock_hook = NULL;
}

static void count_input(void *ctx, int slot, const pad_state *st)
{
    int *counts = ctx;
    CHECK(slot == 0 || slot == 1);
    if (slot < 0 || slot > 1) return;
    if (!counts[slot]) CHECK(!st->buttons && st->lx == 128);
    counts[slot]++;
}

static void regression_split_report_replay(void)
{
    /* Review's Classic interrupt report and a second, LE ATT notification.
     * Both have the same four missing bytes, none carrying Cross or LX. */
    unsigned char classic[] = {1,0x20,11,0, 11,0,0x42,0, 0xa1,1,20,128,128,128,0x28,0,0,0,0};
    unsigned char le[] = {2,0,13,0, 13,0,4,0, 0x1b,9,0,1,20,128,128,128,0x28,0,0,0,0};
    int counts[2] = {0};
    host_t h = {.ev = {.on_state=count_input, .ud=counts}};
    ph_clock_hook = test_time;
    tick = 3500359;
    for (int i = 0; i < 2; i++) {
        link_t *l = link_new(&h, (const unsigned char[]){1,2,3,4,5,(unsigned char)i});
        l->connected = l->ready = l->announced = 1;
        l->handle = i + 1;
        l->prof = profile_find(0x054c, 0x05c4);
        l->le = i;
        l->intr.st = CH_OPEN;
        l->le_s.nch = 1;
        l->le_s.ch[0] = (gatt_char){.value=9, .uuid=0x2a4d, .rtype=1};
    }
    CHECK(host_request_pause(&h));
    on_acl(&h, classic, sizeof classic - 4);
    on_acl(&h, le, sizeof le - 4);
    CHECK(h.links[0].rx_len == 11 && h.links[0].rx_need == 15);
    CHECK(h.links[1].rx_len == 13 && h.links[1].rx_need == 17);
    /* Discovery on other slots: complete SDP and ATT responses are
     * transaction progress, not input fragments. Retain their offsets. */
    link_t *sdp = &h.links[2], *att = &h.links[3];
    sdp->used = att->used = att->le = 1;
    sdp->sdp_len = 1;
    sdp->sdp_buf[0] = 0x35;
    sdp->sdp_cont_len = 1;
    sdp->sdp_cont[0] = 9;
    sdp->t_sdp = att->le_s.t_req = tick - 20;
    att->le_s.map_len = 1;
    att->le_s.map[0] = 5;
    /* A fragment after the request now vetoes entry. Force the transition
     * separately to retain the original defense-in-depth replay checks. */
    CHECK(host_pause_status(&h, tick) == PAUSE_RECEIVING);
    pause_transition(&h, PAUSE_BEGIN, tick);
    h.pause_until = tick + 60000;
    tick += 59999;
    host_poll(&h, 0);
    pause_transition(&h, PAUSE_END, ++tick);
    CHECK(sdp->sdp_len == 1 && sdp->sdp_buf[0] == 0x35 &&
          sdp->sdp_cont_len == 1 && sdp->sdp_cont[0] == 9 && sdp->t_sdp == tick - 20);
    CHECK(att->le_s.map_len == 1 && att->le_s.map[0] == 5 && att->le_s.t_req == tick - 20);
    tick++;
    for (int i = 0; i < 2; i++) {
        link_t *l = &h.links[i];
        unsigned char tail[] = {(unsigned char)(i+1),0x10,4,0,0,0,0,0};
        CHECK(!l->rx_len && !l->rx_need);
        on_acl(&h, tail, sizeof tail);
        CHECK(counts[i] == 1 && !l->st.buttons && l->st.lx == 128);
        CHECK(l->last_acl == tick - 1);
    }
    classic[2] += 4;
    le[2] += 4;
    on_acl(&h, classic, sizeof classic);
    on_acl(&h, le, sizeof le);
    for (int i = 0; i < 2; i++)
        CHECK(counts[i] == 2 && (h.links[i].st.buttons & PAD_CROSS) && h.links[i].st.lx == 20);
    ph_clock_hook = NULL;
}

static void deliver_event(void *ctx, const uint8_t *ev, int len)
{
    on_event(ctx, ev, len);
}

static void expect_pause_refused(host_t *h)
{
    CHECK(!host_request_pause(h) && !host_pausing(h));
}

static void pause_admission(void)
{
    usb_rx rx = {0};
    volatile int pair = 1;
    host_t h = {.ev.pair_request=&pair, .hci.rx=&rx};
    h.links[0].used = h.links[0].connected = h.links[0].ready = 1;
    expect_pause_refused(&h);
    pair = 0;
    h.pair_until = LONG_MAX;
    expect_pause_refused(&h);
    h.pair_until = 0;
    h.pair_pending_s = 60;
    expect_pause_refused(&h);
    h.pair_pending_s = 0;
    for (int i = INQUIRY_PENDING; i <= INQUIRY_BUSY; i++) {
        h.inquiring = i;
        expect_pause_refused(&h);
    }
    h.inquiring = INQUIRY_IDLE;
    h.le_scanning = 1;
    expect_pause_refused(&h);
    h.le_scanning = 0;
    h.reply_waits = 1;
    expect_pause_refused(&h);
    h.reply_waits = 0;
    search_submitted(&h, OP_INQUIRY, NULL, 0);
    expect_pause_refused(&h);
    search_submitted(&h, OP_INQUIRY_CANCEL, NULL, 0);
    on_event(&h, (const unsigned char[]){1,1,0}, 3);
    expect_pause_refused(&h);
    on_event(&h, (const unsigned char[]){14,4,1,2,4,0}, 6);
    CHECK(h.inquiring == INQUIRY_IDLE && !h.cancel_pending);
    /* An old Cancel completion cannot end a newer inquiry. */
    search_submitted(&h, OP_INQUIRY_CANCEL, NULL, 0);
    search_submitted(&h, OP_INQUIRY, NULL, 0);
    on_event(&h, (const unsigned char[]){14,4,1,2,4,0}, 6);
    expect_pause_refused(&h);
    on_event(&h, (const unsigned char[]){1,1,0}, 3);
    CHECK(host_pause_status(&h, 0) == PAUSE_AVAILABLE);
    h.inquiring = INQUIRY_PENDING;
    search_submitted(&h, OP_INQUIRY, NULL, 0);
    on_event(&h, (const unsigned char[]){15,4,1,1,1,4}, 6);
    CHECK(host_pause_status(&h, 0) == PAUSE_AVAILABLE);
    search_submitted(&h, OP_LE_SET_SCAN_ENABLE, (const unsigned char[]){1,0}, 2);
    expect_pause_refused(&h);
    on_event(&h, (const unsigned char[]){14,4,1,12,32,0}, 6);
    CHECK(!h.scan_pending);
    expect_pause_refused(&h);
    search_submitted(&h, OP_LE_SET_SCAN_ENABLE, (const unsigned char[]){0,0}, 2);
    expect_pause_refused(&h);
    on_event(&h, (const unsigned char[]){14,4,1,12,32,1}, 6);
    expect_pause_refused(&h);
    search_submitted(&h, OP_LE_SET_SCAN_ENABLE, (const unsigned char[]){0,0}, 2);
    on_event(&h, (const unsigned char[]){14,4,1,12,32,0}, 6);
    h.links[3].used = 1;
    h.links[3].rx_need = 15;
    h.links[3].rx_len = 11;
    expect_pause_refused(&h);
    h.links[3].rx_len = h.links[3].rx_need = 0;
    const unsigned char part[] = {1,32,4,0,11,0,66,0};
    CHECK(usb_acl_feed(&rx.acl, part, sizeof part) == 1);
    expect_pause_refused(&h);
    rx.acl.count = 0;
    CHECK(host_request_pause(&h));
    /* The outer poll must veto a new fragment after the HTTP latch. */
    const unsigned char prefix[] = {0x2f,255,1};
    evstream_feed(&rx.es, prefix, sizeof prefix, 1000, deliver_event, &h);
    CHECK(host_pause_status(&h, 1000) == PAUSE_RECEIVING);
    CHECK(!usb_rx_pause(&rx) && rx.es.len == 3);
    CHECK(radio_pause_decide(host_pausing(&h), host_pause_status(&h, 1000) == PAUSE_AVAILABLE,
                             0, 0, 1000) == PAUSE_IDLE);
}

static void regression_nonzero_inquiry_tail(void)
{
    const unsigned char disconnect[] = {5,4,0,1,0,0x13};
    for (int variant = 0; variant < 4; variant++) {
        unsigned char data[257] = {0x2f,255,1,1,2,3,4,5,6,2,0,8,5,0,0,0,0xd0};
        int len = 257, split = 256;
        if (variant == 1) {
            data[17] = 0xdf; data[18] = 0xff; data[19] = 0x4c;
            data[241] = 15; data[242] = 9;
            memcpy(data+243, "Pro Controller", 14);
            split = 240;
        } else if (variant == 2) {
            data[0] = 0x22; data[1] = 15;
            len = 17; split = 16;
        } else if (variant == 3) {
            data[17] = 239; data[18] = 9;
            memset(data+19, 'X', 238);
        }
        usb_rx rx = {0};
        host_t h = {.hci.rx=&rx};
        h.links[0].handle = h.links[0].used = h.links[0].connected = h.links[0].ready = 1;
        for (int i = 0; i < split; i += 16)
            evstream_feed(&rx.es, data+i, 16, 1000+i/16, deliver_event, &h);
        CHECK(rx.es.len == split);
        expect_pause_refused(&h);
        if (variant == 1) evstream_feed(&rx.es, data+split, 16, 1015, deliver_event, &h);
        evstream_feed(&rx.es, data+len-1, 1, 1016, deliver_event, &h);
        CHECK(!rx.es.len && h.round_heard == 1 && !h.bad_inquiry);
        CHECK(host_pause_status(&h, 1016) == PAUSE_AVAILABLE);
        h.ev.running = stop_requested;
        evstream_feed(&rx.es, disconnect, sizeof disconnect, 1017, deliver_event, &h);
        CHECK(!rx.es.len && !h.links[0].used);
    }
}

static void regression_zero_inquiry_tail(void)
{
    unsigned char inquiry[257] = {0x2f,255,1,1,2,3,4,5,6,2,0,8,5,0,0,0,0,2,8,'X'};
    const unsigned char disconnect[] = {5,4,0,1,0,0x13};
    for (int tail = 0; tail <= 1; tail++) {
        usb_rx rx = {0};
        host_t h = {.hci.rx=&rx};
        h.links[0].handle = h.links[0].used = h.links[0].connected = h.links[0].ready = 1;
        for (int i = 0; i < 4; i++)
            evstream_feed(&rx.es, inquiry + 64*i, 64, 3500359+i, deliver_event, &h);
        CHECK(rx.es.len == 256);
        expect_pause_refused(&h);
        CHECK(!usb_rx_pause(&rx) && rx.es.len == 256);
        if (tail) evstream_feed(&rx.es, inquiry + 256, 1, 3500365, deliver_event, &h);
        h.ev.running = stop_requested;
        /* Without the tail, the ordinary stream timeout discards the prefix. */
        evstream_feed(&rx.es, disconnect, sizeof disconnect, tail ? 3500366 : 3560366, deliver_event, &h);
        CHECK(!rx.es.len && !h.links[0].used);
    }
}

static void paused_link(void)
{
    host_t h = {0};
    link_t *l = h.links;
    radio_cmd cmds[RADIO_CMD_MAX];
    radio_reads_in in = {.open=1, .used_links=1, .paused=1, .reply_until=3510359};
    ph_clock_hook = test_time;
    tick = in.now = 3500359;
    CHECK(!host_request_pause(&h));
    l->used = l->ready = l->connected = 1;
    l->st.buttons = PAD_CROSS;
    l->st.l2 = 255;
    l->last_acl = tick - 100;
    l->auth_retry_at = -1;
    l->le_s.retry_at = tick + 200;
    CHECK(host_request_pause(&h) && !host_request_pause(&h));
    /* Exercise timer shifting independently of the stricter entry gate. */
    h.pair_until = 3510359;
    h.fresh.due = 3501359;
    h.repage_at = 3502359;
    CHECK(host_pause_status(&h, tick) == PAUSE_SEARCH);
    CHECK(radio_pause_decide(1, 1, 0, 0, tick) == PAUSE_BEGIN);
    pause_transition(&h, PAUSE_BEGIN, tick);
    CHECK(!l->st.buttons && !l->st.l2 && l->st.lx == 128 && l->st.ly == 128 &&
          l->st.rx == 128 && l->st.ry == 128);
    CHECK(!host_goodbye(&h, cmds) && host_radio_busy(&h));
    CHECK(radio_pause_decide(1, 1, tick, 0, tick) == PAUSE_WAIT);
    h.pause_until = tick + 60000;
    CHECK(!radio_reads_decide(in).events && !radio_reads_decide(in).acl);
    CHECK(!command_admitted(&h, NULL, NULL));
    CHECK(host_pause_left(&h) == 60);
    tick += 59999;
    host_poll(&h, 0); /* no transport: no reads or commands possible */
    CHECK(host_pause_left(&h) == 1 && host_pairing_left(&h) == 10);
    tick++;
    CHECK(!host_pause_left(&h));
    CHECK(radio_pause_decide(1, 1, h.pause_started, h.pause_until, tick) == PAUSE_END);
    pause_transition(&h, PAUSE_END, tick);
    CHECK(!host_pausing(&h) && command_admitted(&h, NULL, NULL));
    CHECK(h.fresh.due == tick + 1000 && h.repage_at == tick + 2000);
    CHECK(l->le_s.retry_at == tick + 200 && l->auth_retry_at == -1);
    CHECK(host_pairing_left(&h) == 10 && l->last_acl == tick - 100);
    CHECK(radio_link_check(tick, l->last_acl, 0, 3) == RADIO_LINK_NOTHING);
    ph_clock_hook = NULL;
}

static void continuous_and_diagnostics(void)
{
    /* 0.9.10 Pair: the first 0x1005 wait ended at 874902. */
    radio_reads_in in = {.open=1, .now=873902, .reply_until=874902};
    CHECK(radio_reads_decide(in).acl == 1);
    in.now = 874902;
    CHECK(radio_reads_decide(in).events == 1);
    const unsigned char status[] = {0x0f,4,0x0c,1,1,4};
    const unsigned char addr[] = {6,0xfa,0xab,0xea,0xb6,0x98};
    host_t h = {0};
    unsigned long from = log_seq();
    char text[512];
    int trace = g_tune.trace;
    g_tune.trace = 1;
    on_event(&h, status, sizeof status);
    g_tune.trace = trace;
    log_since(from, text, sizeof text);
    CHECK(strstr(text, "event=0x0f") && strstr(text, "status=0x0c") && strstr(text, "opcode=0x0401"));
    CHECK(!strcmp(addr_str(addr), "98:B6:EA:AB:FA:06"));
}

static void fragment_output(void *ctx, const uint8_t *ev, int len)
{
    host_t *h = ctx;
    hci_diag_sample sample;
    char hex[3 * 24 + 1];
    hci_diag_capture(&sample, HCI_DIAG_EVENT, ev, len);
    hci_diag_format(hex, &sample);
    CHECK(!strstr(hex, "b1 "));
    CHECK(host_dispatch(h, DISPATCH_EVENT, ev, len));
}

static void test_orphan_key_fragment(void)
{
    /* D: reviewer marker, not a capture. The last nine bytes happen to
     * look like Command Complete. F: production stream timeout and log. */
    const unsigned char packet[] = {0x18,23,1,2,3,4,5,6,
        0xa1,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,0xa8,0x0e,7,1,0xb1,0xb2,0xb3,0xb4,0xb5,4};
    int old_trace = g_tune.trace;
    for (int missing = 0; missing <= 1; missing++) {
        for (int trace = 0; trace <= 1; trace++) {
            evstream s;
            host_t h = {0};
            unsigned char reply[16] = {0};
            char path[] = "/tmp/whateverpad-fragment-XXXXXX", text[1024];
            int fd = mkstemp(path);
            CHECK(fd >= 0);
            if (fd < 0) continue;
            close(fd);
            CHECK(log_open(path));
            unsigned long from = log_seq();
            h.links[0].used = 1;
            g_tune.trace = trace;
            evstream_init(&s);
            if (!missing) evstream_feed(&s, packet, 16, 1000, fragment_output, &h);
            evstream_feed(&s, packet+16, 9, 1101, fragment_output, &h);
            CHECK(s.dropped == (unsigned)!missing);
            CHECK(h.cc_len == 9 && !memcmp(h.cc, packet+16, 9));
            log_since(from, text, sizeof text);
            CHECK(!strstr(text, "b1 "));
            if (h.cc_len == 9) CHECK(dialog_reply(&h, h.cc_op, reply) == 0 && !reply[0]);
            log_since(from, text, sizeof text);
            CHECK(!strstr(text, "b3 "));
            log_close();
            FILE *f = fopen(path, "rb");
            CHECK(f != NULL);
            if (f) {
                size_t n = fread(text, 1, sizeof text - 1, f);
                text[n] = 0;
                CHECK(!strstr(text, "b1 ") && !strstr(text, "b3 "));
                fclose(f);
            }
            CHECK(remove(path) == 0);
        }
    }
    g_tune.trace = old_trace;
}

typedef struct { int pair, latch; long now; } final_change;

static void test_fragment_discovery_echo(void)
{
    /* D: a missing eight-byte prefix leaves 16 synthetic key bytes and
     * the key type. This tail parses as an inquiry result. F: stop before I/O. */
    const unsigned char tail[] = {0x22,15,1,0xb1,0xb2,0xb3,0xb4,0xb5,0xb6,2,0,8,5,0,0,0,4};
    int calls = 0;
    host_t h = { .pair_until=LONG_MAX, .ev={.running=stop_before_transport,.ud=&calls} };
    evstream s;
    char text[1024];
    unsigned long from = log_seq();
    evstream_init(&s);
    evstream_feed(&s, tail, sizeof tail, 1000, fragment_output, &h);
    CHECK(!memcmp(h.last_call, tail+3, 14));
    log_since(from, text, sizeof text);
    CHECK(!strstr(text, "B6:B5") && !strstr(text, "b1 b2"));
}

static int latch_before_send(void *ud)
{
    final_change *change = ud;
    tick = change->now;
    change->pair = change->latch;
    return 1;
}

static void test_final_page_admission(const host_t *confirmed)
{
    /* S: retry fixture above. D: change visible only inside the last
     * running callback after allocation. No command transport installed. */
    for (int edge = 0; edge < 3; edge++) {
        host_t h = *confirmed;
        tick = h.pair_until - 1;
        final_change change = { .latch=edge == 1, .now=tick + (edge == 2) };
        h.ev.pair_request = &change.pair;
        link_t *page = take_repage(&h, tick);
        CHECK(page && !h.fresh.due && !change.pair);
        h.ev.running = latch_before_send;
        h.ev.ud = &change;
        CHECK(command_admitted(&h, NULL, page) == (edge == 0));
        CHECK(db_find(&h, h.last_call) && !take_repage(&h, tick));
        link_t ordinary = { .pairing=1 };
        CHECK(command_admitted(&h, NULL, &ordinary));
    }
}

static void retry_ordering(const host_t *source, const unsigned char *complete)
{
    /* S: task-8 request marker, handle, successful terminal and +34 ms.
     * D: offsets from request, including independently delayed C04 clocks
     * from the timing review. F: clock hook, no transport during cleanup. */
    enum { BEFORE_REQUEST = -1, NO_EVENT = -2 };
    static const struct {
        const char *row;
        int gap, poll, confirmation, pages;
    } orders[] = {
        {"A", 0,-1,34,1},         {"B", 1100,-1,3001,0},
        {"C", 0,10,34,1},         {"D", 1100,10,3001,0},
        {"E", 0,35,34,1},         {"F", 0,7000,34,1},
        {"G", 1100,3010,3001,0},  {"H", 1100,3001,3002,0},
        {"I", 0,3000,BEFORE_REQUEST,0}, {"J", 3100,3135,3134,0},
        {"K", 1100,3001,3000,0},  {"K-tie", 1100,3000,3000,0},
        {"L", 1100,3000,2999,1},  {"L-cancel", 1100,3000,3001,0},
        {"M", 1100,3001,3001,0},  {"M-lost", 1100,3010,NO_EVENT,0},
        {"N", 0,3000,0,1},        {"C04", 1100,3100,3100,0},
        {"gap", 0,7000,7000,0}
    };
    const long start = 31777351;
    for (size_t i = 0; i < sizeof orders / sizeof orders[0]; i++) {
        host_t h = *source;
        link_t *l = h.links;
        int failures = g_fail;
        long poll = start + orders[i].poll;
        long event = start + orders[i].confirmation;
        if (poll < start) CHECK(!take_repage(&h, poll));
        if (orders[i].confirmation != BEFORE_REQUEST) {
            l->disconnecting = 1;
            l->disconnect_until = radio_event_deadline(RADIO_WINDOW_DISCONNECT,
                                                       start + orders[i].gap, 0);
            fresh_disconnect(&h, l, start);
        }
        if (poll >= start && poll < event) {
            CHECK(!take_repage(&h, poll));
            if (poll >= start + 3000) CHECK(!h.fresh.due);
        }
        if (orders[i].confirmation != NO_EVENT) {
            tick = event;
            h.ev.running = stop_requested;
            on_event(&h, complete, 6);
            h.ev.running = NULL;
            CHECK(!l->used);
            if (orders[i].gap == 1100 && orders[i].confirmation < 3100)
                CHECK(h.db[0].reconnect_until > tick); /* normal retirement */
            if (!orders[i].pages) CHECK(!h.fresh.confirmed && !h.fresh.due);
        }
        if (poll >= event && poll < start + 3000) CHECK(!take_repage(&h, poll));
        tick = poll > event ? poll : event;
        if (tick < start + 3000) tick = start + 3000;
        CHECK(!!take_repage(&h, tick) == orders[i].pages);
        CHECK(!h.fresh.due);
        h.ev.running = stop_requested;
        on_event(&h, complete, 6); /* D: duplicate, or first event after cancellation */
        h.ev.running = NULL;
        CHECK(!h.fresh.due && !take_repage(&h, tick + 1) && db_find(&h, source->last_call));
        if (g_fail != failures) printf("  FAIL ordering %s\n", orders[i].row);
    }
}

static void cancelled_drops(const host_t *pending, const unsigned char *complete)
{
    /* D: vary one condition on the S pending disconnect. F: Stop callback
     * prevents transport access only during slot cleanup, not at page time. */
    enum { LOST, LOCAL, FAILED, WRONG_LINK, WRONG_HANDLE, SUPERSEDED, LATE, UNSENT, REFUSED };
    for (int edge = LOST; edge <= REFUSED; edge++) {
        host_t h = *pending;
        link_t *l = h.links;
        unsigned char event[6];
        const unsigned char refused[] = {0x0f,4,1,1,6,4};
        memcpy(event, complete, sizeof event);
        tick = 31777385;
        h.ev.running = stop_requested;
        switch (edge) {
        case LOCAL: link_free(&h, l); break;
        case FAILED: event[2] = 1; break;
        case WRONG_LINK: l->generation++; break;
        case WRONG_HANDLE: event[3]++; break;
        case SUPERSEDED: h.last_link++; break;
        case LATE: tick = l->disconnect_until; link_step(&h, l, tick); break;
        case UNSENT: l->disconnect_until = 0; fresh_disconnect(&h, l, 31777351); break;
        case REFUSED: on_event(&h, refused, sizeof refused); break;
        }
        if (edge != LOST) on_event(&h, event, sizeof event);
        h.ev.running = NULL;
        tick = 31780352;
        CHECK(!h.fresh.confirmed);
        CHECK(!take_repage(&h, tick) && !h.fresh.due);
        CHECK(!take_repage(&h, tick + 1));
    }
}

static void cancelled_pages(const host_t *confirmed)
{
    /* D: changes during the interval after S successful teardown. */
    enum { STOP, EXPIRED, FORGET, EVICT, REPLACED, LE, BAN, NEW_SEARCH, PAIR_LATCHED,
           INCOMING, FULL, OTHER_CALL };
    for (int edge = STOP; edge <= OTHER_CALL; edge++) {
        host_t h = *confirmed;
        const unsigned char *addr = h.last_call;
        volatile int requested = 1;
        tick = 31780352;
        switch (edge) {
        case STOP: h.ev.running = stop_requested; break;
        case EXPIRED: h.pair_until = tick; break;
        case FORGET: CHECK(host_forget(&h, addr)); break;
        case EVICT:
            for (int i = 0; i < DB_MAX; i++) db_put(&h, (unsigned char[6]){i+1});
            CHECK(!db_find(&h, addr));
            break;
        case REPLACED: h.db[0].classic_revision++; break;
        case LE: h.db[0].le = 1; break;
        case BAN: memcpy(h.ban[h.n_ban++], addr, 6); break;
        case NEW_SEARCH: h.search++; break;
        case PAIR_LATCHED: h.ev.pair_request = &requested; break;
        case INCOMING: {
            unsigned char request[12] = {4,10};
            memcpy(request+2, addr, 6);
            request[11] = 1;
            h.ev.running = stop_requested; /* F: incoming slot allocated, accept unsent */
            on_event(&h, request, sizeof request);
            h.ev.running = NULL;
            CHECK(!link_by_addr(&h, addr));
            break;
        }
        case FULL:
            for (int i = 0; i < HOST_MAX_PADS; i++) h.links[i].used = 1;
            break;
        case OTHER_CALL: CHECK(prepare_pair(&h, (unsigned char[14]){1})); break;
        }
        CHECK(!take_repage(&h, tick) && !h.fresh.due);
        CHECK(!take_repage(&h, tick + 1));
        if (edge == FULL) CHECK(db_find(&h, addr));
    }
}

static void unsent_fresh_drop(host_t h)
{
    /* D: constructed ACL response, not captured signaling bytes.
     * S: handle 2, third refusal (4), clock. F: no transport after Stop. */
    const unsigned char refusal[] = {2,0x20,16,0,12,0,1,0,3,1,8,0,0,0,0x40,0,4,0,0,0};
    tick = 31777350;
    h.ev.running = stop_requested;
    h.fresh_left = 1;
    h.links[0].sdp.st = CH_CONNECTING;
    h.links[0].sdp.refused = 2;
    on_acl(&h, refusal, sizeof refusal);
    CHECK(!h.fresh_left && h.links[0].disconnecting && !h.links[0].disconnect_until);
    link_step(&h, h.links, tick);
    CHECK(!h.links[0].used && !h.fresh.due && !h.repage_at && db_find(&h, h.last_call));
}

static void page_timeout(host_t h, int fresh)
{
    /* D: page timeout for S address. Ordinary calls still get two extra
     * tries at 500 ms intervals; the one fresh call never becomes one. */
    unsigned char timeout[13] = {3,11,4};
    memcpy(timeout+5, h.last_call, 6);
    h.ev.running = stop_requested; /* F: no transport during cleanup */
    on_event(&h, timeout, sizeof timeout);
    h.ev.running = NULL;
    if (fresh) {
        CHECK(!h.repage_at && !take_repage(&h, tick+500) && db_find(&h, h.last_call));
        unsigned char rediscovered[14];
        memcpy(rediscovered, h.last_call, sizeof rediscovered);
        CHECK(prepare_pair(&h, rediscovered) != NULL);
    } else {
        CHECK(h.repage_left == 1 && !take_repage(&h, tick+499));
        CHECK(take_repage(&h, tick+500) && h.repage_left == 1);
    }
}

static void fresh_key_retry(void)
{
    /* S: reconstructed task-8-partB-pair, call record, handle and clocks.
     * D: search end, unavailable store path and dummy key (no captured key).
     * F: clock hook and Stop callback keep link retirement transport-free. */
    const unsigned char call[] = {6,0xfa,0xab,0xea,0xb6,0x98,2,0,8,5,0,0x59,0x48,0xd0};
    const unsigned char auth[] = {6,3,0,2,0}, encrypted[] = {8,4,0,2,0,1};
    const unsigned char complete[] = {5,4,0,2,0,0x16};
    unsigned char notification[25] = {0x18,23};
    memcpy(notification + 2, call, 6);
    notification[8] = 1;
    host_t h = { .pair_until=31800000, .db_path="/dev/null/pads.db" };
    ph_clock_hook = test_time;
    tick = 31772969;
    link_t *l = prepare_pair(&h, call);
    page_timeout(h, 0);
    l->connected = 1;
    l->handle = 2;
    l->t_conn = 31773106;
    tick = 31773972;
    on_event(&h, notification, sizeof notification);
    tick = 31773973;
    on_event(&h, auth, sizeof auth);
    tick = 31774023;
    on_event(&h, encrypted, sizeof encrypted);
    CHECK(l->auth_ok && l->enc_on && db_find(&h, call));
    CHECK(classic_key(&h, l) == db_find(&h, call));
    unsent_fresh_drop(h);
    retry_ordering(&h, complete);
    tick = 31777351;
    /* D: submitted disconnect, existing timers, without a radio. */
    l->disconnecting = 1;
    l->disconnect_until = radio_event_deadline(RADIO_WINDOW_DISCONNECT, tick, 0);
    fresh_disconnect(&h, l, tick);
    CHECK(h.fresh.due == 31780351 && !h.fresh.confirmed); /* D: request + 3000 */
    {
        host_t lost = h;
        lost.ev.running = stop_requested;
        link_step(&lost, lost.links, tick + 2000);
        lost.ev.running = NULL;
        CHECK(!lost.links[0].used && !take_repage(&lost, tick + 3000));
        CHECK(prepare_pair(&lost, call) != NULL);
    }
    cancelled_drops(&h, complete);
    tick = 31777385;
    h.ev.running = stop_requested;
    on_event(&h, complete, sizeof complete);
    h.ev.running = NULL;
    CHECK(h.fresh.confirmed && !take_repage(&h, 31780350)); /* D: 1 ms early */
    cancelled_pages(&h);
    test_final_page_admission(&h);
    tick = 31780352;
    l = take_repage(&h, tick);
    CHECK(l && l->pairing && db_find(&h, call) && db_find(&h, call)->key[0] == 1);
    CHECK(l && auth_due((auth_state){.connected=31780567,.pairing=l->pairing},31780567) == AUTH_SEND);
    CHECK(!take_repage(&h, 31780366));
    CHECK(l && classic_key(&h, l) == db_find(&h, call));
    page_timeout(h, 1);
    /* D: silence is not rejection; a request to start SSP ends this try,
     * never an automatic negative reply/new pairing. */
    if (l) {
        unsigned char capabilities[8] = {0x31,6};
        memcpy(capabilities+2, call, 6);
        l->connected = l->auth_sent = 1;
        l->t_conn = 31780567; /* S */
        tick = 31781508; /* S second encryption clock; D no reply here */
        link_step(&h, l, tick);
        CHECK(!l->disconnecting && !l->ssp_stage);
        h.ev.running = stop_requested;
        on_event(&h, capabilities, sizeof capabilities);
        CHECK(l->disconnecting && !l->ssp_stage);
        link_step(&h, l, tick);
        CHECK(!l->used && !prepare_pair(&h, call) && db_find(&h, call));
        CHECK(!host_pairing_left(&h));
    }
    /* D: new Pair during yield opens a saved reconnect window without
     * deletion. Only actual rediscovery with a free slot replaces the key. */
    h.ev.running = NULL;
    h.pair_until = h.db[0].reconnect_until = 0;
    h.yield_at = tick;
    CHECK(host_pair(&h, 60) && db_find(&h, call));
    for (int i = 0; i < HOST_MAX_PADS; i++) h.links[i].used = 1;
    CHECK(!prepare_pair(&h, call) && db_find(&h, call));
    h.links[0].used = 0;
    l = prepare_pair(&h, call);
    CHECK(l && !db_find(&h, call));
    db_put(&h, call)->vid = 0x045e; /* S vendor, D ID-only record */
    CHECK(l && !classic_key(&h, l));
    /* D: an LE link cannot mint a Classic key. */
    if (l) {
        l->connected = l->le = 1;
        l->t_conn = tick;
        on_event(&h, notification, sizeof notification);
        l->le = 0;
        CHECK(!classic_key(&h, l));
    }
    ph_clock_hook = NULL;
}

typedef struct {
    int request_stop, stopped, calls;
} idle_cutover;

static void opening_idle(void *ud)
{
    idle_cutover *cut = ud;
    cut->calls++;
    cut->stopped = cut->request_stop;
}

static int opening_running(void *ud)
{
    idle_cutover *cut = ud;
    return !cut->stopped;
}

static void stop_during_first_wait(void)
{
    /* D: TRYING, first Read Buffer Size wait, successful reply queued
     * before idle. No transport: exercise the pump's actual dispatch steps. */
    const unsigned char success[] = { 0x0e, 11, 1, 5, 0x10, 0, 64, 0, 0, 4, 0, 0, 0 };
    const unsigned char acl[] = { 2, 0x20, 4, 0, 0, 0, 0, 0 };
    ph_clock_hook = test_time;
    tick = 1000;
    for (int stop = 0; stop <= 1; stop++) {
        idle_cutover cut = { .request_stop = stop };
        host_t h = { .opening = 1, .reply_waits = 1, .reply_until = 2000,
                     .ev = { .ud = &cut, .idle = opening_idle, .running = opening_running } };
        CHECK(host_running(&h));
        int proceed = host_dispatch(&h, DISPATCH_IDLE, NULL, 0);
        CHECK(cut.calls == 1 && proceed == !stop);
        /* Offer the queued packet even across a veto to check the second
         * admission boundary independently of the first. */
        int dispatched = host_dispatch(&h, DISPATCH_EVENT, success, sizeof success);
        CHECK(dispatched == !stop);
        open_action action = opening_result(host_running(&h), 1);
        if (stop) {
            CHECK(!h.cc_op && !h.cc_len);
            CHECK(!host_dispatch(&h, DISPATCH_ACL, acl, sizeof acl));
            CHECK(!send_cmd(&h, OP_SET_EVENT_MASK, NULL, 0));
            CHECK(!host_pair(&h, 60) && !h.pair_until && !h.pair_pending_s);
            CHECK(action == OPEN_RELEASE);
            /* Once the partial host is released, the caller gets NULL. */
            CHECK(opening_result(host_running(&h), 0) == OPEN_ABORT);
        } else {
            CHECK(h.cc_op == OP_READ_BUFFER_SIZE && h.cc_len == 13 && h.cc[5] == 0);
            CHECK(host_running(&h) && action == OPEN_PUBLISH);
            /* D: admit Pair during an empty yield, without starting I/O. */
            h.opening = h.reply_waits = 0;
            h.reply_until = 0;
            h.yield_at = tick;
            CHECK(host_pair(&h, 60) && h.pair_pending_s == 60);
        }
        printf("C03: first wait stop=%d dispatch=%d release=%d\n",
               stop, dispatched, action == OPEN_RELEASE);
    }
    ph_clock_hook = NULL;
}

static void removed(void *ud, int slot)
{
    CHECK(slot == 0);
    (*(int *)ud)++;
}

static void disconnect_table(void)
{
    /* D: request at 1000, traffic at 2999, lost or late terminal. */
    const unsigned char acl[] = { 2, 0x20, 4, 0, 0, 0, 0, 0 };
    const unsigned char complete[] = { 5, 4, 0, 2, 0, 0x13 };
    int count = 0;
    host_t h = { .ev = { .running = stop_requested, .on_disconnect = removed, .ud = &count } };
    link_t *l = h.links;
    long end = radio_event_deadline(RADIO_WINDOW_DISCONNECT, 1000, 0);
    puts("C04: disconnect retirement");
    CHECK(disconnect_outcome(2999, end, -1) == DROP_WAIT);
    CHECK(disconnect_outcome(2999, end, 0) == DROP_CONFIRMED);
    CHECK(disconnect_outcome(2999, end, 1) == DROP_LOCAL);
    CHECK(disconnect_outcome(3000, end, -1) == DROP_LOCAL);
    CHECK(disconnect_outcome(3000, end, 0) == DROP_LOCAL);
    CHECK(disconnect_outcome(1000, 0, -1) == DROP_LOCAL);
    ph_clock_hook = test_time;
    tick = 2999;
    *l = (link_t){ .used=1, .connected=1, .announced=1, .handle=2,
                   .disconnecting=1, .disconnect_until=end };
    h.repage_at = 4000;
    on_acl(&h, acl, sizeof acl);
    link_step(&h, l, tick);
    CHECK(l->used && !count);
    link_step(&h, l, ++tick);
    CHECK(!l->used && count == 1 && !h.repage_at);
    on_event(&h, complete, sizeof complete);
    CHECK(!l->used && count == 1);
    *l = (link_t){ .used=1, .connected=1, .le=1, .announced=1, .handle=2 };
    link_disconnect(&h, l, "unsent");
    link_step(&h, l, tick);
    CHECK(!l->used && count == 2);
    /* D: confirmed before expiry preserves the scheduled retry. */
    tick = 2999;
    *l = (link_t){ .used=1, .connected=1, .handle=2, .disconnecting=1, .disconnect_until=end };
    h.repage_at = 4000;
    on_event(&h, complete, sizeof complete);
    CHECK(!l->used && h.repage_at == 4000);
    ph_clock_hook = NULL;
}

static void check_failure_table(void)
{
    /* D: two silent slots, local submission refused; no chip or sent miss. */
    host_t h = { .ev.running = stop_requested };
    link_t *l = h.links;
    const unsigned char acl[] = { 2, 0x20, 4, 0, 0, 0, 0, 0 };
    check_state sent = check_admission((check_state){20000, 1}, 40000, 1);
    puts("C05: failed checks yield");
    *l = (link_t){ .used=1, .connected=1, .handle=2 };
    l[1] = (link_t){ .used=1, .connected=1, .handle=3 };
    check_link(&h, l, 20000);
    CHECK(!h.check_out && l->check_failures == 1 && !l->check_unanswered);
    CHECK(radio_link_check(20004, 0, l->last_check, 0) == RADIO_LINK_NOTHING);
    CHECK(radio_link_check(20004, 0, l[1].last_check, 0) == RADIO_LINK_CHECK);
    check_link(&h, l, 40000);
    CHECK(l->used && l->check_failures == 2 && !l->check_unanswered);
    check_link(&h, l, 60000);
    CHECK(!l->used && !h.check_out && l[1].used);
    CHECK(!sent.failures && sent.last_check == 40000);
    CHECK(radio_link_check(60000, 0, sent.last_check, 1) == RADIO_LINK_CHECK);
    *l = (link_t){ .used=1, .connected=1, .handle=2, .check_failures=2 };
    on_acl(&h, acl, 5);
    CHECK(l->check_failures == 2);
    on_acl(&h, acl, sizeof acl);
    CHECK(!l->check_failures);
}

static void setup_deadline_table(void)
{
    /* S: reconstructed R2 link at 865818, request at 866620.
     * D: rejection at that instant, a second link, all boundary cases. */
    const unsigned char status[] = { 0x0f, 4, 0x0c, 1, 0x11, 4 };
    host_t h = { .ev.running = stop_requested };
    link_t *l = h.links;
    auth_state s = { .connected = 1000 };
    puts("C06: immutable setup deadline");
    ph_clock_hook = test_time;
    tick = 866620;
    *l = (link_t){ .used=1, .connected=1, .auth_sent=1, .t_conn=865818 };
    l[1] = (link_t){ .used=1, .connected=1, .auth_sent=1, .t_conn=865000 };
    on_event(&h, status, sizeof status);
    CHECK(l->auth_sent && l->t_conn + T_SETUP_TIMEOUT == 895818);
    CHECK(l[1].auth_sent && l[1].t_conn == 865000);
    CHECK(auth_due(s, 1799) == AUTH_WAIT);
    CHECK(auth_due(s, 1800) == AUTH_SEND);
    s.pairing = 1;
    CHECK(auth_due(s, 1000) == AUTH_SEND);
    s.sent = 1;
    CHECK(auth_due(s, 30999) == AUTH_WAIT);
    CHECK(auth_due(s, 31000) == AUTH_EXPIRED);
    s.ready = 1;
    CHECK(auth_due(s, 31001) == AUTH_WAIT);
    *l = (link_t){ .used=1, .connected=1, .t_conn=1000, .pairing=1 };
    tick = 30999;
    link_step(&h, l, tick);
    CHECK(l->auth_retry_at == 31799);
    l->ssp_stage = 1;
    link_step(&h, l, ++tick);
    CHECK(l->disconnecting && l->ssp_stage == 1 && !l->auth_sent);
    *l = (link_t){ .used=1, .connected=1, .t_conn=1000 };
    tick = 1800;
    link_step(&h, l, tick);
    CHECK(l->auth_retry_at == 2600);
    tick = 2599;
    link_step(&h, l, tick);
    CHECK(l->auth_retry_at == 2600);
    link_step(&h, l, ++tick);
    CHECK(l->auth_retry_at < 0);
    /* D: queued success exactly at expiry cannot advance setup, but
     * ready-link reauthentication is independent of the setup timer. */
    const unsigned char success[] = { 6, 3, 0, 2, 0 };
    l->handle = 2;
    tick = 31000;
    on_event(&h, success, sizeof success);
    CHECK(!l->auth_ok);
    l->ready = 1;
    on_event(&h, success, sizeof success);
    CHECK(l->auth_ok);
    *l = (link_t){ .used=1, .connected=1, .le=1, .t_conn=1000 };
    link_step(&h, l, tick);
    CHECK(l->disconnecting);
    ph_clock_hook = NULL;
}

static void lifecycle_table(void)
{
    static const struct {
        const char *name;
        radio_input in;
        radio_action want;
    } cases[] = {
        { "startup closed, no request", { .vpad_ok = 1, .now = 758173 }, RADIO_NOTHING },
        { "Pair pressed", { .vpad_ok = 1, .pair_requested = 1 }, RADIO_OPEN },
        { "vpad unavailable", { .pair_requested = 1 }, RADIO_NOTHING },
        { "trying", { .vpad_ok = 1, .trying = 1, .pair_requested = 1 }, RADIO_NOTHING },
        { "window open at 758173", { .open = 1, .busy = 1, .now = 758173 }, RADIO_NOTHING },
        { "window ended at 818173, one ms before linger", { .open = 1, .last_busy = 818173, .now = 848172 }, RADIO_NOTHING },
        { "window ended at 818173, linger elapsed", { .open = 1, .last_busy = 818173, .now = 848173 }, RADIO_CLOSE },
        { "dropout reconnects after 14624 ms", { .open = 1, .last_busy = 886098, .now = 900722 }, RADIO_NOTHING },
        { "open with Pair requested", { .open = 1, .pair_requested = 1, .now = 900722 }, RADIO_NOTHING },
        { "failed closed with request", { .vpad_ok = 1, .pair_requested = 1, .now = 900722 }, RADIO_OPEN },
        { "busy after linger", { .open = 1, .busy = 1, .now = 900722 }, RADIO_NOTHING },
        { "trying while open", { .open = 1, .trying = 1, .now = 900722 }, RADIO_NOTHING },
        { "closed after release without request", { .vpad_ok = 1, .now = 900722 }, RADIO_NOTHING },
    };
    unsigned i;

    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        printf("radio lifecycle: %s\n", cases[i].name);
        CHECK(radio_decide(cases[i].in) == cases[i].want);
    }
}

static void link_check_table(void)
{
    static const struct {
        const char *name;
        long now, last_acl, last_check;
        int unanswered;
        radio_link_action want;
    } cases[] = {
        { "ACL silent 19999 ms", 886098 + 19999, 886098, 886098, 0, RADIO_LINK_NOTHING },
        { "ACL silent 20000 ms, first check", 886098 + 20000, 886098, 886098, 0, RADIO_LINK_CHECK },
        { "ACL silent 20000 ms, third check", 886098 + 20000, 886098, 886098, 2, RADIO_LINK_CHECK },
        { "three unanswered checks", 886098 + 20000, 886098, 886098, 3, RADIO_LINK_GIVE_UP },
        { "recent ACL overrides unanswered", 900722, 900722, 0, 3, RADIO_LINK_NOTHING },
        { "previous check 19999 ms ago", 900722, 0, 900722 - 19999, 3, RADIO_LINK_NOTHING },
        { "previous check 20000 ms ago", 900722, 0, 900722 - 20000, 3, RADIO_LINK_GIVE_UP },
    };
    unsigned i;

    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        printf("radio link check: %s\n", cases[i].name);
        CHECK(radio_link_check(cases[i].now, cases[i].last_acl,
                              cases[i].last_check, cases[i].unanswered) == cases[i].want);
    }
    CHECK(radio_link_unanswered_after(3, 0) == 0);
    CHECK(radio_link_unanswered_after(2, 0x0C) == 3);
    CHECK(radio_link_unanswered_after(0, 0x02) == 1);
}

static void rssi_reply_table(void)
{
    static const struct {
        const char *name;
        unsigned char ev[9];
        int len, outstanding;
        unsigned handle;
        int gone;
    } cases[] = {
        { "gone with RSSI byte", { 0x0e, 7, 1, 5, 0x14, 2, 1, 0, 0 }, 9, 1, 1, 1 },
        { "gone without RSSI byte", { 0x0e, 6, 1, 5, 0x14, 2, 1, 0 }, 8, 1, 1, 1 },
        { "success", { 0x0e, 7, 1, 5, 0x14, 0, 1, 0, 0 }, 9, 1, 1, 0 },
        { "another handle", { 0x0e, 7, 1, 5, 0x14, 2, 2, 0, 0 }, 9, 1, 1, 0 },
        { "nothing outstanding", { 0x0e, 7, 1, 5, 0x14, 2, 1, 0, 0 }, 9, 0, 1, 0 },
        { "incomplete reply", { 0x0e, 4, 1, 5, 0x14, 2 }, 6, 1, 1, 0 },
        { "missing handle byte", { 0x0e, 6, 1, 5, 0x14, 2, 1 }, 7, 1, 1, 0 },
        { "truncated declared payload", { 0x0e, 7, 1, 5, 0x14, 2, 1, 0 }, 8, 1, 1, 0 },
        { "garbled payload length", { 0x0e, 4, 1, 5, 0x14, 2, 1, 0, 0 }, 9, 1, 1, 0 },
        { "other event", { 0x0f, 7, 1, 5, 0x14, 2, 1, 0, 0 }, 9, 1, 1, 0 },
        { "other opcode", { 0x0e, 7, 1, 6, 0x14, 2, 1, 0, 0 }, 9, 1, 1, 0 },
        { "no bytes", { 0 }, 0, 1, 1, 0 },
        { "event code only", { 0x0e }, 1, 1, 1, 0 },
        { "disallowed", { 0x0e, 7, 1, 5, 0x14, 0x0c, 1, 0, 0 }, 9, 1, 1, 0 },
    };
    unsigned i;

    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        printf("radio RSSI reply: %s\n", cases[i].name);
        CHECK(radio_rssi_reply_gone(cases[i].ev, cases[i].len,
                                   cases[i].outstanding, cases[i].handle) == cases[i].gone);
    }
}

static void host_busy_table(void)
{
    host_t h = { 0 };
    int i;

    CHECK(host_radio_busy(&h) == 0);
    h.pair_until = LONG_MAX;
    CHECK(host_radio_busy(&h) == 1);
    h.pair_until = now_ms() - 1;
    CHECK(host_radio_busy(&h) == 0);
    h.pair_pending_s = 60;
    CHECK(host_radio_busy(&h) == 1);
    h.pair_pending_s = 0;
    h.repage_at = 1;
    CHECK(host_radio_busy(&h) == 1);
    h.repage_at = 0;
    h.defer_at = 1;
    CHECK(host_radio_busy(&h) == 1);
    h.defer_at = 0;
    for (i = 0; i < HOST_MAX_PADS; i++) {
        h.links[i].used = 1;
        CHECK(host_radio_busy(&h) == 1);
        h.links[i].connected = h.links[i].ready = 1;
        CHECK(host_radio_busy(&h) == 1);
        h.links[i].disconnecting = 1;
        CHECK(host_radio_busy(&h) == 1);
        memset(&h.links[i], 0, sizeof h.links[i]);
    }
    CHECK(host_radio_busy(&h) == 0);
}

static void goodbye_table(void)
{
    /* Handle 0x001 and page scan 44 00 22 00 are from the baseline console log. */
    static const struct {
        const char *name;
        radio_goodbye_in in;
        int max, count;
        radio_cmd want[RADIO_CMD_MAX];
    } cases[] = {
        { "nothing in use", { 0 }, RADIO_CMD_MAX, 0, { { 0 } } },
        { "dead with a pad", { .dead = 1, .nhandles = 1, .handles = { 0x001 } },
          RADIO_CMD_MAX, 0, { { 0 } } },
        { "one pad", { .nhandles = 1, .handles = { 0x001 } }, RADIO_CMD_MAX, 1,
          { { 0x0406, { 0x01, 0x00, 0x13 }, 3 } } },
        { "inquiry only", { .inquiring = 1 }, RADIO_CMD_MAX, 1,
          { { 0x0402, { 0 }, 0 } } },
        { "all nine commands",
          { .nhandles = 4, .handles = { 0x001, 0x002, 0x003, 0x004 },
            .inquiring = 1, .le_scanning = 1, .le_create_pending = 1,
            .ps_saved = 1, .ps_orig_iv = 0x0044, .ps_orig_win = 0x0022, .mask_conn = 1 },
          RADIO_CMD_MAX, 9,
          { { 0x0406, { 0x01, 0x00, 0x13 }, 3 },
            { 0x0406, { 0x02, 0x00, 0x13 }, 3 },
            { 0x0406, { 0x03, 0x00, 0x13 }, 3 },
            { 0x0406, { 0x04, 0x00, 0x13 }, 3 },
            { 0x0402, { 0 }, 0 },
            { 0x200C, { 0x00, 0x00 }, 2 },
            { 0x200E, { 0 }, 0 },
            { 0x0C1C, { 0x44, 0x00, 0x22, 0x00 }, 4 },
            { 0x0C01, { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x3F }, 8 } } },
        { "max two leaves the rest untouched",
          { .nhandles = 4, .handles = { 0x001, 0x002, 0x003, 0x004 },
            .inquiring = 1, .le_scanning = 1, .le_create_pending = 1,
            .ps_saved = 1, .ps_orig_iv = 0x0044, .ps_orig_win = 0x0022, .mask_conn = 1 },
          2, 2,
          { { 0x0406, { 0x01, 0x00, 0x13 }, 3 },
            { 0x0406, { 0x02, 0x00, 0x13 }, 3 } } },
        { "zero capacity", { .nhandles = 1, .handles = { 0x001 } },
          0, 0, { { 0 } } },
        { "LE scan only", { .le_scanning = 1 }, RADIO_CMD_MAX, 1,
          { { 0x200C, { 0x00, 0x00 }, 2 } } },
        { "LE create only", { .le_create_pending = 1 }, RADIO_CMD_MAX, 1,
          { { 0x200E, { 0 }, 0 } } },
        { "page activity only",
          { .ps_saved = 1, .ps_orig_iv = 0x0044, .ps_orig_win = 0x0022 },
          RADIO_CMD_MAX, 1, { { 0x0C1C, { 0x44, 0x00, 0x22, 0x00 }, 4 } } },
        { "mask only", { .mask_conn = 1 }, RADIO_CMD_MAX, 1,
          { { 0x0C01, { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x3F }, 8 } } },
        { "two-byte handle", { .nhandles = 1, .handles = { 0x0ABC } },
          RADIO_CMD_MAX, 1, { { 0x0406, { 0xBC, 0x0A, 0x13 }, 3 } } },
    };
    unsigned i;

    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        radio_cmd out[RADIO_CMD_MAX + 1], untouched[RADIO_CMD_MAX + 1];
        int j, n;

        printf("radio goodbye: %s\n", cases[i].name);
        memset(out, 0xA5, sizeof out);
        memcpy(untouched, out, sizeof out);
        n = radio_goodbye(&cases[i].in, out, cases[i].max);
        CHECK(n == cases[i].count);
        for (j = 0; j < cases[i].count; j++) {
            CHECK(out[j].op == cases[i].want[j].op);
            CHECK(out[j].len == cases[i].want[j].len);
            CHECK(memcmp(out[j].p, cases[i].want[j].p, (size_t)cases[i].want[j].len) == 0);
        }
        CHECK(memcmp(out + cases[i].count, untouched + cases[i].count,
                     sizeof out - (size_t)cases[i].count * sizeof out[0]) == 0);
    }
}

static void pending_le_table(void)
{
    static const struct {
        const char *name;
        int used, le, connected, create_out;
        long retry_at;
        int pending;
    } cases[] = {
        { "empty host", 0, 0, 0, 0, 0, 0 },
        { "unused LE slot", 0, 1, 0, 1, 0, 0 },
        { "Classic setup", 1, 0, 0, 1, 0, 0 },
        { "connected LE pad", 1, 1, 1, 1, 0, 0 },
        { "LE awaiting command status", 1, 1, 0, 1, 0, 1 },
        { "LE status accepted, event not received", 1, 1, 0, 0, 0, 1 },
        { "LE retry pending", 1, 1, 0, 0, 1, 1 },
    };
    unsigned i;

    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        host_t h = { 0 };
        link_t *l = &h.links[HOST_MAX_PADS - 1];

        l->used = cases[i].used;
        l->le = cases[i].le;
        l->connected = cases[i].connected;
        l->le_s.create_out = cases[i].create_out;
        l->le_s.retry_at = cases[i].retry_at;
        printf("radio LE pending: %s\n", cases[i].name);
        CHECK(le_create_pending(&h) == cases[i].pending);
    }
}

static void event_window_table(void)
{
    /* 0.9.7 capture: ready handle 2 at the native request, D:551.
     * Boundary/absent-reply states below are explicitly varied inputs. */
    radio_reads_out out = radio_reads_decide((radio_reads_in){
        .open = 1, .used_links = 1, .now = 3500359 });
    static const struct {
        const char *name;
        radio_window_kind kind;
        long started, deadline;
        int attempt;
    } windows[] = {
        { "last search command", RADIO_WINDOW_COMMAND, 3392364, 3392464, 0 },
        { "first sync missing reply", RADIO_WINDOW_SYNC, 3290920, 3291920, 1 },
        { "second sync", RADIO_WINDOW_SYNC, 3291924, 3292924, 2 },
        { "third local name sync", RADIO_WINDOW_SYNC, 3315217, 3318217, 3 },
        { "raw varied from RSSI send", RADIO_WINDOW_RAW, 3484005, 3486005, 0 },
        { "RSSI missing reply", RADIO_WINDOW_RSSI, 3484005, 3486005, 0 },
        { "own Disconnect missing terminal", RADIO_WINDOW_DISCONNECT, 3368398, 3370398, 0 },
        { "ACL OUT varied ready", RADIO_WINDOW_OUTPUT, 3357566, 3357626, 0 },
        { "saved link retired", RADIO_WINDOW_RECONNECT, 32022680, 32052680, 0 },
        { "local P256 missing terminal", RADIO_WINDOW_LOCAL_KEY, 3332355, 3336355, 0 },
        { "long monotonic uptime", RADIO_WINDOW_RSSI, 4294967296L, 4294969296L, 0 },
    };
    unsigned i;

    printf("radio windows: ready native request 3500359\n");
    CHECK(out.events == 1);
    CHECK(out.acl == 1);
    CHECK(out.may_yield == 0);
    out = radio_reads_decide((radio_reads_in){
        .open = 1, .used_links = 1, .now = 3475245 });
    CHECK(out.events == 1);
    CHECK(out.acl == 1);
    for (i = 0; i < sizeof windows / sizeof windows[0]; i++) {
        long deadline = radio_event_deadline(windows[i].kind, windows[i].started, windows[i].attempt);
        radio_reads_in in = { .open = 1, .used_links = 1 };
        printf("radio window: %s\n", windows[i].name);
        CHECK(deadline == windows[i].deadline);
        in.reply_until = deadline;
        in.now = windows[i].deadline - 1;
        CHECK(radio_reads_decide(in).events == 1);
        CHECK(radio_reads_decide(in).acl == 1);
        in.now++;
        CHECK(radio_reads_decide(in).events == 1);
        CHECK(radio_reads_decide(in).acl == 1);
        in.reply_until = 0;       /* usable matching reply ends only this wait */
        in.now = windows[i].started + 3;
        CHECK(radio_reads_decide(in).events == 1);
    }
    {
        radio_reads_in in = { .open = 1, .used_links = 2, .now = 3486005,
            .reply_until = 3486005, .output_until = 3486060 };
        CHECK(radio_reads_decide(in).events == 1);
        in.now = 3486060;
        CHECK(radio_reads_decide(in).events == 1);
        CHECK(radio_reads_decide(in).acl == 1);
        in.own_until = 3487000;
        in.closing = 1;
        CHECK(radio_reads_decide(in).events == 0);
        CHECK(radio_reads_decide(in).acl == 0);
    }
    {
        radio_reads_in in = { .open = 1, .now = 3336354, .own_until = 3336355 };
        CHECK(radio_reads_decide(in).events == 1);
        in.now++;
        CHECK(radio_reads_decide(in).events == 1);
        in.reply_until = 3339355;  /* ending a short nested wait retains the outer one */
        in.output_until = 3336415;
        in.now = 3336415;
        CHECK(radio_reads_decide(in).events == 1);
        in.reply_until = 0;
        CHECK(radio_reads_decide(in).events == 1);
        in.now = 3317218;
        in.reply_until = 3318217;
        CHECK(radio_reads_decide(in).events == 1);
    }
    {
        radio_reads_in in = { .open = 1, .now = 32052679,
            .reconnect_until = 32052680 };
        CHECK(radio_reads_decide(in).events == 1);
        CHECK(radio_reads_decide(in).acl == 1);
        in.now++;
        CHECK(radio_reads_decide(in).events == 1);
        in.now++;
        CHECK(radio_reads_decide(in).events == 1);
    }
    /* Acquisition survives CS, the full Pair window, and setup until ready. */
    {
        radio_reads_in in = { .open = 1, .used_links = 1,
            .now = 3356624, .own_until = 3376523 };
        CHECK(radio_reads_decide(in).events == 1);
        CHECK(radio_reads_decide(in).acl == 1);
        in.own_until = 3392363;
        in.now = 3374418;
        CHECK(radio_reads_decide(in).events == 1);
        in.now = 3392362;
        CHECK(radio_reads_decide(in).events == 1);
    }
    {
        radio_scan_in in = { .now = 3392363, .pair_until = 3392363, .unlinked_saved_le = 1 };
        printf("radio scan: saved LE requires live Pair or retirement grace\n");
        CHECK(radio_scan_needed(in) == 0);
        in.reconnect_until = 3422363;
        CHECK(radio_scan_needed(in) == 1);
        in.now = 3422363;
        CHECK(radio_scan_needed(in) == 0);
        in.pair_until = 3482363;
        CHECK(radio_scan_needed(in) == 1);
        in.own_connecting = 1;
        CHECK(radio_scan_needed(in) == 0);
    }
}

static void read_schedule_table(void)
{
    /* Part B times are captured; deadline +/- 1 and empty/multi-pad states
     * are contract variations, not additional console observations. */
    static const struct {
        const char *name;
        radio_reads_in in;
        unsigned events, acl;
        int may_yield;
    } cases[] = {
        { "closed at 31437683", { .now = 31437683 }, 0, 0, 0 },
        { "closed with stale own flags", { .used_links = 1, .own_until = 31803670 }, 0, 0, 0 },
        { "setup 31761543, seven 1021-byte buffers", { .open = 1, .reply_until = 31762543, .now = 31761543 }, 1, 1, 0 },
        { "search 31763670", { .open = 1, .own_until = 31823670, .now = 31763670 }, 1, 1, 0 },
        { "search one ms before full window", { .open = 1, .own_until = 31823670, .now = 31823669 }, 1, 1, 0 },
        { "Create 31772967", { .open = 1, .used_links = 1, .own_until = 31792967, .now = 31772967 }, 1, 1, 0 },
        { "Create CS success 31772971", { .open = 1, .used_links = 1, .own_until = 31792967, .now = 31772971 }, 1, 1, 0 },
        { "connection complete 31780566", { .open = 1, .used_links = 1, .own_until = 31810566, .now = 31780566 }, 1, 1, 0 },
        { "authentication 31781474", { .open = 1, .used_links = 1, .own_until = 31810566, .now = 31781474 }, 1, 1, 0 },
        { "encryption 31781506", { .open = 1, .used_links = 1, .own_until = 31810566, .now = 31781506 }, 1, 1, 0 },
        { "ready and search 31783291", { .open = 1, .used_links = 1, .own_until = 31823670, .now = 31783291 }, 1, 1, 0 },
        { "first 17-byte input 31783299", { .open = 1, .used_links = 1, .own_until = 31823670, .now = 31783299 }, 1, 1, 0 },
        { "ready idle, foreign request 31915545", { .open = 1, .used_links = 1, .now = 31915545 }, 1, 1, 0 },
        { "second foreign request 31962844", { .open = 1, .used_links = 1, .now = 31962844 }, 1, 1, 0 },
        { "linked before yield expiry", { .open = 1, .used_links = 1, .now = 31945544, .yield_until = 31945545 }, 1, 1, 0 },
        { "linked at yield expiry", { .open = 1, .used_links = 1, .now = 31945545, .yield_until = 31945545 }, 1, 1, 0 },
        { "linked second expiry", { .open = 1, .used_links = 1, .now = 31992844, .yield_until = 31992844 }, 1, 1, 0 },
        { "empty queued Pair before expiry", { .open = 1, .now = 31992843, .yield_until = 31992844 }, 1, 1, 0 },
        { "empty at expiry, strict spacing", { .open = 1, .now = 31992844, .yield_until = 31992844 }, 1, 1, 0 },
        { "empty after expiry", { .open = 1, .now = 31992845, .yield_until = 31992844 }, 1, 1, 0 },
        { "third sync wait beyond 2000ms", { .open = 1, .reply_until = 31766553, .now = 31765554 }, 1, 1, 0 },
        { "saved grace 32022680", { .open = 1, .reconnect_until = 32052680, .now = 32022680 }, 1, 1, 0 },
        { "old probe time 32042683", { .open = 1, .reconnect_until = 32052680, .now = 32042683 }, 1, 1, 0 },
        { "closing 32052679 overrides flags", { .open = 1, .closing = 1, .used_links = 1, .own_until = 32052680, .reply_until = 32052680, .now = 32052679 }, 0, 0, 0 },
        { "two pads share one ACL read", { .open = 1, .used_links = 2, .now = 31783299 }, 1, 1, 0 },
        { "P256 or RSSI wait", { .open = 1, .reply_until = 31953970, .now = 31951970 }, 1, 1, 0 },
        { "restoration", { .open = 1, .reply_until = 32023680, .now = 32022680 }, 1, 1, 0 },
    };
    static const long probe_times[] = { 1321225, 1341260, 1361265, 1363268, 1365270 };
    unsigned i;

    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        radio_reads_in in = cases[i].in;
        radio_reads_out out;
        out = radio_reads_decide(in);
        printf("radio reads: %s\n", cases[i].name);
        CHECK(out.events == cases[i].events);
        CHECK(out.acl == cases[i].acl);
        CHECK(out.may_yield == cases[i].may_yield);
        CHECK(radio_reads_decide(in).events == cases[i].events);
    }
    for (i = 0; i < sizeof probe_times / sizeof probe_times[0]; i++) {
        radio_reads_out out = radio_reads_decide((radio_reads_in){
            .open = 1, .used_links = 1, .now = probe_times[i] });
        printf("radio reads: Run2 probe time %ld\n", probe_times[i]);
        CHECK(out.events == 1);
        CHECK(out.acl == 1);
    }
}

static void read_slot_table(void)
{
    static const struct {
        int wanted, busy, cancelling;
        radio_read_action want;
    } cases[] = {
        { 0, 0, 0, RADIO_READ_NONE }, { 1, 0, 0, RADIO_READ_START },
        { 1, 1, 0, RADIO_READ_NONE }, { 0, 1, 0, RADIO_READ_STOP },
        { 0, 1, 1, RADIO_READ_WAIT }, { 1, 1, 1, RADIO_READ_WAIT },
        { 1, 0, 1, RADIO_READ_WAIT }, { 0, 0, 1, RADIO_READ_WAIT },
    };
    unsigned i;
    for (i = 0; i < sizeof cases / sizeof cases[0]; i++)
        CHECK(radio_read_next(cases[i].wanted, cases[i].busy, cases[i].cancelling) == cases[i].want);
}

static void captured_rssi_controls(void)
{
    /* Complete bytes from Part B; handle 1 and outstanding=0 vary the
     * predicate's input, not the recorded reply. */
    static const unsigned char ok_f0[] = { 0x0e, 7, 1, 5, 0x14, 0, 2, 0, 0xf0 };
    static const unsigned char ok_fe[] = { 0x0e, 7, 1, 5, 0x14, 0, 2, 0, 0xfe };
    static const unsigned char gone[] = { 0x0e, 7, 1, 5, 0x14, 2, 2, 0, 0x7f };
    static const unsigned char unmatched[] = { 0x0f, 4, 0, 1, 4, 8 };

    CHECK(radio_rssi_reply_gone(ok_f0, sizeof ok_f0, 1, 2) == 0);
    CHECK(radio_rssi_reply_gone(ok_fe, sizeof ok_fe, 1, 2) == 0);
    CHECK(radio_rssi_reply_gone(unmatched, sizeof unmatched, 1, 2) == 0);
    CHECK(radio_rssi_reply_gone(gone, sizeof gone, 1, 2) == 1);
    CHECK(radio_rssi_reply_gone(gone, sizeof gone, 1, 1) == 0);
    CHECK(radio_rssi_reply_gone(gone, sizeof gone, 0, 2) == 0);
}

static void idle_read_cap(void)
{
    CHECK(host_tune_set(NULL, "idle_reads", 1) == 1);
    CHECK(host_tune_set(NULL, "idle_reads", 0) == 0);
    CHECK(g_tune.idle_reads == 1);
    CHECK(host_tune_set(NULL, "idle_reads", 40) == 0);
    CHECK(g_tune.idle_reads == 1);
    CHECK(host_tune_set(NULL, "idle_reads", 2) == 0);
    CHECK(g_tune.idle_reads == 1);
}

int main(void)
{
    test_orphan_key_fragment();
    continuous_and_diagnostics();
    paused_link();
    regression_split_report_replay();
    pause_admission();
    regression_nonzero_inquiry_tail();
    regression_zero_inquiry_tail();
    test_fragment_discovery_echo();
    test_key_trace();
    fresh_key_retry();
    opening_stop_table();
    inquiry_ownership_table();
    regression_late_inquiry_refusal();
    search_cells();
    regression_missed_complete_renewed_pair();
    stop_during_first_wait();
    disconnect_table();
    check_failure_table();
    setup_deadline_table();
    lifecycle_table();
    link_check_table();
    rssi_reply_table();
    host_busy_table();
    goodbye_table();
    pending_le_table();
    event_window_table();
    read_schedule_table();
    read_slot_table();
    captured_rssi_controls();
    idle_read_cap();
    printf("radio: %d CHECKs, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
