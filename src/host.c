#include "host_int.h"
#include "hci_diag.h"
#include "log.h"
#include "radio.h"
#include "usb_rx.h"
#include "util.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const pad_output k_player_colours[HOST_MAX_PADS] = {
    { 0, 0, 0x00, 0x00, 0x40, 1 },      /* blue */
    { 0, 0, 0x40, 0x00, 0x00, 2 },      /* red */
    { 0, 0, 0x00, 0x40, 0x00, 3 },      /* green */
    { 0, 0, 0x20, 0x00, 0x20, 4 },      /* pink */
};


/* ---- helpers -------------------------------------------------------------- */

const char *addr_str(const unsigned char *a)
{
    static char text[18];
    snprintf(text, sizeof text, "%02X:%02X:%02X:%02X:%02X:%02X",
             a[5], a[4], a[3], a[2], a[1], a[0]);
    return text;
}

/* mask_conn is off by default: leaving Connection Request out is not proven
 * to hand the call to the system, and could keep a DualSense from reconnecting
 * (external audit, 9 Oct). It stays as a dialog-mode experiment. */
tune_t g_tune = { 1, PS_PAIR_INTERVAL, PS_PAIR_WINDOW, 0, 8, 0, RADIO_EVENT_READS, 16 };

static int pairing_busy(const host_t *h, long now);
static link_t *link_by_handle(host_t *h, unsigned handle);

int host_running(const host_t *h)
{
    return !h->ev.running || h->ev.running(h->ev.ud);
}

static int apply_read_plan(host_t *h)
{
    if (!host_running(h)) return 0;
    radio_reads_out plan = radio_reads_decide((radio_reads_in){
        .open = !h->dead, .closing = h->closing, .paused = h->pause_drain || h->pause_started });
    return h->hci.ops->set_reads(h->hci.ctx, plan.events, plan.acl, plan.events ? LONG_MAX : 0,
                                 plan.events ? "continuous" : host_pausing(h) ? "pause" : "closed");
}

static void log_hex(const char *what, unsigned op, const unsigned char *p, int len, int visible)
{
    char hex[3 * 48 + 1];
    int k;

    for (k = 0; k < visible && k < 48; k++) snprintf(hex + 3 * k, 4, "%02x ", p[k]);
    hex[3 * k] = 0;
    if (op) log_line("%s %04x: %s(len %d)", what, op, hex, len);
    else log_line("%s: %s(len %d)", what, hex, len);
}

static auth_action link_auth(const link_t *l, long now)
{
    return auth_due((auth_state){l->t_conn, l->auth_retry_at, l->ready, l->pairing, l->auth_sent}, now);
}

int setup_expired(const link_t *l, long now)
{
    return l->connected && !l->ready && link_auth(l, now) == AUTH_EXPIRED;
}

enum submission { NOT_SENT, SUBMITTED, UNCERTAIN };

static fresh_action fresh_admission(host_t *h, const link_t *page, long now, int confirming);

int command_admitted(host_t *h, const link_t *setup, const link_t *page)
{
    /* running() may latch Pair and still return true. Read both the latch
     * and the clock after it, not before read setup or tracing. */
    if (h->pause_started || !host_running(h) || (setup && setup_expired(setup, now_ms()))) return 0;
    if (!page || !page->retry_revision) return 1;
    return fresh_admission(h, page, now_ms(), 0) == FRESH_PAGE;
}

static search_action advance_search(host_t *h, search_event event)
{
    search_step step = search_decide(h->inquiring, event);
    h->inquiring = step.next;
    return step.action;
}

/* Preview the overdue transition. Only a real submission transfers
 * ownership; a read-admission failure must leave a late Cancel usable. */
static search_state inquiry_origin(const host_t *h, long now)
{
    if (h->cancel_pending && now - h->cancel_at >= 2000)
        return search_decide(h->inquiring, SEARCH_CANCEL_LATE).next;
    return h->inquiring;
}

/* Count replies separately from permission to search. A lost reply
 * can veto Pause, but must not disable the next Pair. */
void search_submitted(host_t *h, unsigned op, const unsigned char *params, int len)
{
    if (op == OP_INQUIRY) {
        long now = now_ms();
        search_state origin = inquiry_origin(h, now);
        if (origin == UNCONFIRMED_PENDING) h->retired_statuses++;
        h->inquiring = search_decide(origin, SEARCH_SENT).next;
        h->inq_started = now;
    }
    if (op == OP_INQUIRY_CANCEL) {
        h->cancel_pending++;
        h->cancel_at = now_ms();
        advance_search(h, SEARCH_CANCEL_SENT);
    }
    if (op == OP_LE_SET_SCAN_ENABLE && len == 2) {
        h->scan_pending++;
        h->scan_state = params[0] ? SCAN_ON : SCAN_DISABLING;
    }
}

static enum submission submit_cmd(host_t *h, unsigned op, const void *p, int len, const link_t *page)
{
    long previous = h->command_until;
    int short_tail = !h->reply_waits && op != 0x1405 && op != OP_DISCONNECT && op != 0x2025;
    int ok;
    link_t *result_link = op == 0x2026 ? h->dhkey_owner :
        ((op == OP_AUTH_REQUESTED || op == OP_SET_ENCRYPTION || op == 0x2019) && len >= 2 ?
         link_by_handle(h, le16(p)) : NULL);
    long previous_result = result_link ? result_link->result_until : 0;
    link_t *setup_link = result_link;

    if (len >= 6 && (op == OP_IO_CAP_REPLY || op == OP_USER_CONFIRM_REPLY ||
                     op == OP_LINK_KEY_REPLY || op == OP_LINK_KEY_NEG_REPLY || op == OP_PIN_CODE_REPLY))
        setup_link = link_by_addr(h, p);
    if (op == OP_INQUIRY && search_decide(inquiry_origin(h, now_ms()), SEARCH_TICK).action != SEARCH_SEND)
        return NOT_SENT;
    if (setup_link && setup_expired(setup_link, now_ms())) return NOT_SENT;
    if (result_link) {
        long until = now_ms() + (result_link->le ? 4000 : T_SETUP_TIMEOUT);
        long cap = result_link->ready && result_link->security_until ?
                   result_link->security_until : result_link->t_conn + T_SETUP_TIMEOUT;
        if (result_link->ready && !result_link->security_until) cap = until;
        result_link->result_until = until < cap ? until : cap;
    }
    if (short_tail) h->command_until = radio_event_deadline(RADIO_WINDOW_COMMAND, now_ms(), 0);
    if (h->dead || h->closing || !apply_read_plan(h)) {
        h->command_until = previous;
        if (result_link) result_link->result_until = previous_result;
        if (!h->closing) apply_read_plan(h);
        log_line("command %#06x: receive prerequisite not ready", op);
        return NOT_SENT;
    }
    if (g_tune.trace)
        log_hex("trace cmd", op, p, len, h->hci.framed_events ? hci_diag_params(op, len) : 0);
    int admitted = command_admitted(h, setup_link, page);
    ok = admitted && h->hci.ops->cmd(h->hci.ctx, op, p, len);
    if (admitted) search_submitted(h, op, p, len);
    if (!ok) {
        h->command_until = previous;
        if (result_link) result_link->result_until = previous_result;
        apply_read_plan(h);
    }
    return ok ? SUBMITTED : admitted ? UNCERTAIN : NOT_SENT;
}

int send_cmd(host_t *h, unsigned op, const void *p, int len)
{
    return submit_cmd(h, op, p, len, NULL) == SUBMITTED;
}

int slot_of(host_t *h, const link_t *l) { return (int)(l - h->links); }

link_t *link_by_addr(host_t *h, const unsigned char *a)
{
    int i;

    for (i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used && memcmp(h->links[i].addr, a, 6) == 0) return &h->links[i];
    return NULL;
}

static link_t *link_by_handle(host_t *h, unsigned handle)
{
    int i;

    handle &= 0x0FFF;
    for (i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used && h->links[i].connected && h->links[i].handle == handle)
            return &h->links[i];
    return NULL;
}

static void chan_init(chan *c, unsigned psm, unsigned scid)
{
    memset(c, 0, sizeof *c);
    c->psm = psm;
    c->scid = scid;
}

link_t *link_new(host_t *h, const unsigned char *addr)
{
    int i;

    for (i = 0; i < HOST_MAX_PADS; i++) {
        link_t *l = &h->links[i];
        if (l->used) continue;
        memset(l, 0, sizeof *l);
        l->used = 1;
        l->generation = ++h->next_link;
        if (h->fresh.due && !memcmp(h->fresh.call, addr, 6))
            h->fresh.due = 0; /* an incoming replacement wins even if it later fails */
        memcpy(l->addr, addr, 6);
        l->t_create = now_ms();
        chan_init(&l->sdp, PSM_SDP, CID_SDP);
        chan_init(&l->ctrl, PSM_HID_CTRL, CID_CTRL);
        chan_init(&l->intr, PSM_HID_INTR, CID_INTR);
        pad_state_reset(&l->st);
        l->out = k_player_colours[i];
        return l;
    }
    return NULL;
}

static void finish_link(host_t *h, link_t *l, drop_action outcome, long observed)
{
    db_rec *saved = db_find(h, l->le && l->le_s.bonded ? l->le_s.id_addr : l->addr);
    fresh_retry *r = &h->fresh;
    if (r->due && r->link == l->generation && !r->confirmed) {
        if (outcome == DROP_CONFIRMED && l->disconnecting && r->handle == l->handle &&
            !memcmp(r->call, l->addr, 6) &&
            fresh_admission(h, NULL, observed, 1) == FRESH_CONFIRM)
            r->confirmed = 1;
        else
            r->due = 0;
    }
    if (outcome == DROP_CONFIRMED) l->disconnecting = 0;
    if (l->disconnecting && !memcmp(h->last_call, l->addr, 6))
        h->repage_at = 0;  /* local retirement is not a confirmed disconnect */
    if (!h->dead && !h->closing && !l->disconnecting && l->connected && saved)
        saved->reconnect_until = radio_event_deadline(RADIO_WINDOW_RECONNECT, now_ms(), 0);
    if (h->dhkey_owner == l) h->dhkey_owner = NULL;
    if (h->check_out && l->connected && l->handle == h->check_handle) h->check_out = 0;
    if (l->announced && h->ev.on_disconnect) h->ev.on_disconnect(h->ev.ud, slot_of(h, l));
    memset(l, 0, sizeof *l);
    if (!h->closing) apply_read_plan(h);
}

void link_free(host_t *h, link_t *l)
{
    finish_link(h, l, DROP_LOCAL, 0);
}

static void retire_local(host_t *h, link_t *l)
{
    log_line("slot %d: retired locally, disconnect unconfirmed", slot_of(h, l));
    l->disconnecting = 1;
    link_free(h, l);
}

/* Return the same request time used for the teardown deadline. */
long link_disconnect(host_t *h, link_t *l, const char *why)
{
    unsigned char p[3];

    if (!l->connected) {
        log_line("pad %s: dropped (%s)", addr_str(l->addr), why);
        link_free(h, l);
        return 0;
    }
    if (l->disconnecting) return 0;
    log_line("pad %s: disconnecting (%s)", addr_str(l->addr), why);
    put16(p, l->handle);
    p[2] = 0x13;                        /* remote user terminated */
    long requested = now_ms();
    l->disconnect_until = radio_event_deadline(RADIO_WINDOW_DISCONNECT, requested, 0);
    /* Dispatch can still hold references into this slot. Reap in link_step. */
    l->disconnecting = 1;
    l->security_until = l->result_until = 0;
    if (!send_cmd(h, OP_DISCONNECT, p, 3))
        l->disconnect_until = 0;
    return requested;
}

/* ---- paired-pad store ----------------------------------------------------- */

db_rec *db_find(host_t *h, const unsigned char *addr)
{
    int i;

    for (i = 0; i < h->ndb; i++)
        if (memcmp(h->db[i].addr, addr, 6) == 0) return &h->db[i];
    return NULL;
}

const db_rec *classic_key(host_t *h, const link_t *l)
{
    const db_rec *r = db_find(h, l->addr);
    if (l->le || !r || r->le || !r->classic_revision) return NULL;
    if (l->retry_revision && l->retry_revision != r->classic_revision) return NULL;
    return r;
}

/* Only the SDP resource-refusal path calls this, after requesting teardown.
 * Reserve the address while a confirmed, key-preserving retry is pending.
 * A lost terminal or failed page must not block later discovery. */
void fresh_disconnect(host_t *h, link_t *l, long requested)
{
    const db_rec *key = classic_key(h, l);
    fresh_retry *r = &h->fresh;
    *r = (fresh_retry){ .link=l->generation, .search=l->search, .handle=l->handle,
                       .expires=h->pair_until };
    memcpy(r->call, h->last_call, sizeof r->call);
    h->repage_at = 0;
    if (l->disconnecting && l->disconnect_until && l->enc_on && l->auth_ok &&
        key && key->classic_revision == l->notified_revision) {
        r->revision = l->notified_revision;
        r->due = requested + T_FRESH_LINK;
    }
}

/* The store file: a magic string, then one fixed-size record per pad:
 *   addr 6, key 16, key type 1, vid 2, pid 2, le 1, addr type 1, ediv 2,
 *   rand 8, irk 16, has irk 1, padding */
void db_save(host_t *h)
{
    char tmp[300];
    FILE *f;
    int i, ok;

    /* Written beside, then renamed over: a crash leaves the old or the new
     * store, never half of one. */
    snprintf(tmp, sizeof tmp, "%s.new", h->db_path);
    f = fopen(tmp, "wb");
    if (!f) {
        log_line("store: cannot write %s: errno %d", tmp, errno);
        return;
    }
    fwrite(DB_MAGIC, 1, 8, f);
    for (i = 0; i < h->ndb; i++) {
        const db_rec *d = &h->db[i];
        unsigned char r[DB_REC];

        memset(r, 0, sizeof r);
        memcpy(r, d->addr, 6);
        memcpy(r + 6, d->key, 16);
        r[22] = d->type;
        put16(r + 23, d->vid);
        put16(r + 25, d->pid);
        r[27] = d->le;
        r[28] = d->addr_type;
        put16(r + 29, d->ediv);
        memcpy(r + 31, d->rand, 8);
        memcpy(r + 39, d->irk, 16);
        r[55] = d->has_irk;
        fwrite(r, 1, sizeof r, f);
    }
    ok = fflush(f) == 0 && !ferror(f);
    if (fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, h->db_path) != 0) {
        log_line("store: could not save %s: errno %d", h->db_path, errno);
        remove(tmp);
    }
}

static void db_load(host_t *h)
{
    FILE *f = fopen(h->db_path, "rb");
    unsigned char r[DB_REC];

    h->ndb = 0;
    if (!f) return;
    if (fread(r, 1, 8, f) != 8 || memcmp(r, DB_MAGIC, 8) != 0) {
        log_line("store: %s is not a WhateverPad PS5 store, ignored", h->db_path);
        fclose(f);
        return;
    }
    while (h->ndb < DB_MAX && fread(r, 1, sizeof r, f) == sizeof r) {
        db_rec *d = &h->db[h->ndb++];
        memcpy(d->addr, r, 6);
        memcpy(d->key, r + 6, 16);
        d->type = r[22];
        d->vid = (uint16_t)le16(r + 23);
        d->pid = (uint16_t)le16(r + 25);
        d->le = r[27];
        d->addr_type = r[28];
        d->ediv = (uint16_t)le16(r + 29);
        memcpy(d->rand, r + 31, 8);
        memcpy(d->irk, r + 39, 16);
        d->has_irk = r[55];
        /* Reopening in this session: ID-only records have zero key bytes.
         * Loaded keys never count as notifications on a new link. */
        if (!d->le && memcmp(d->key, (unsigned char[16]){0}, 16))
            d->classic_revision = ++h->next_revision;
    }
    fclose(f);
    log_line("store: %d paired pad(s)", h->ndb);
}

db_rec *db_put(host_t *h, const unsigned char *addr)
{
    db_rec *d = db_find(h, addr);

    if (d) return d;
    if (h->ndb == DB_MAX) {             /* full: forget the oldest */
        if (!memcmp(h->fresh.call, h->db[0].addr, 6)) h->fresh.due = 0;
        memmove(h->db, h->db + 1, sizeof h->db[0] * (DB_MAX - 1));
        h->ndb--;
    }
    d = &h->db[h->ndb++];
    memset(d, 0, sizeof *d);
    memcpy(d->addr, addr, 6);
    return d;
}

void db_forget(host_t *h, const unsigned char *addr)
{
    db_rec *d = db_find(h, addr);

    if (!d) return;
    if (!memcmp(h->fresh.call, addr, 6)) h->fresh.due = 0;
    memmove(d, d + 1, sizeof *d * (size_t)(h->ndb - (d - h->db) - 1));
    h->ndb--;
    db_save(h);
}

/* ---- ACL out ---------------------------------------------------------------- */

static void pool_expire(acl_pool *p)
{
    long now = now_ms();

    while (p->count && now - p->inflight[p->head] > INFLIGHT_MS) {
        p->head = (p->head + 1) % INFLIGHT_MAX;
        p->count--;
        if (p->credits < p->max) p->credits++;
    }
}

/* Packets the controller reports sent: their buffers are free again. */
static void pool_done(acl_pool *p, int n)
{
    int i;

    for (i = 0; i < n && p->count; i++) {
        p->head = (p->head + 1) % INFLIGHT_MAX;
        p->count--;
    }
    p->credits += n;
    if (p->credits > p->max) p->credits = p->max;
}

static acl_pool *pool_of(host_t *h, const link_t *l)
{
    return l->le && h->le_separate ? &h->lep : &h->br;
}

/* Sends one L2CAP frame, unfragmented. With no controller buffer free the
 * frame is dropped; everything sent here is retried or refreshed. */
int l2_send(host_t *h, link_t *l, unsigned cid, const unsigned char *d, int len)
{
    unsigned char pkt[HCI_PKT_MAX];
    long submitted;
    acl_pool *pool = pool_of(h, l);
    unsigned mtu = l->le && h->le_separate ? h->le_mtu : h->acl_mtu;

    if (!l->connected || l->disconnecting || h->dead || h->closing || h->pause_started) return 0;
    if (8 + len > (int)sizeof pkt || (mtu && 4 + len > (int)mtu)) {
        log_line("l2cap: %d-byte frame too large", len);
        return 0;
    }
    pool_expire(pool);
    if (pool->credits <= 0) {
        log_line("l2cap: no controller buffer free, frame dropped");
        return 0;
    }
    /* Start of a frame: auto-flushable on Classic, non-flushable on LE. */
    put16(pkt, (l->handle & 0x0FFF) | (l->le ? 0x0000 : 0x2000));
    put16(pkt + 2, (unsigned)(4 + len));
    put16(pkt + 4, (unsigned)len);
    put16(pkt + 6, cid);
    memcpy(pkt + 8, d, (size_t)len);
    if (!host_running(h) || setup_expired(l, now_ms()) ||
        !h->hci.ops->acl_send(h->hci.ctx, pkt, 8 + len, &submitted)) return 0;
    h->output_until = radio_event_deadline(RADIO_WINDOW_OUTPUT, submitted, 0);

    pool->credits--;
    if (pool->count == INFLIGHT_MAX) {
        pool->head = (pool->head + 1) % INFLIGHT_MAX;
        pool->count--;
    }
    pool->inflight[(pool->head + pool->count) % INFLIGHT_MAX] = now_ms();
    pool->count++;
    return 1;
}

static int sig_send(host_t *h, link_t *l, unsigned char code, unsigned char id,
                    const unsigned char *d, int len)
{
    unsigned char p[64];

    if (len > (int)sizeof p - 4) return 0;
    p[0] = code;
    p[1] = id;
    put16(p + 2, (unsigned)len);
    if (len) memcpy(p + 4, d, (size_t)len);
    return l2_send(h, l, CID_SIGNALING, p, 4 + len);
}

static unsigned char next_sig_id(host_t *h)
{
    if (++h->sig_id == 0) h->sig_id = 1;
    return h->sig_id;
}

/* ---- L2CAP channels ------------------------------------------------------- */

static chan *chan_by_scid(link_t *l, unsigned cid)
{
    if (l->sdp.st != CH_CLOSED && l->sdp.scid == cid) return &l->sdp;
    if (l->ctrl.st != CH_CLOSED && l->ctrl.scid == cid) return &l->ctrl;
    if (l->intr.st != CH_CLOSED && l->intr.scid == cid) return &l->intr;
    return NULL;
}

static chan *chan_by_psm(link_t *l, unsigned psm)
{
    if (psm == PSM_HID_CTRL) return &l->ctrl;
    if (psm == PSM_HID_INTR) return &l->intr;
    return NULL;            /* SDP is only ever opened by us */
}

static void chan_set(chan *c, chan_state st)
{
    if (st == CH_CLOSED || st == CH_CONNECTING) c->early_cfg = 0;
    c->st = st;
    c->t_state = now_ms();
    if (st != CH_OPEN) c->cfg_ours_ok = c->cfg_theirs_ok = 0;
    if (st == CH_CONFIG) c->cfg_tries = 0;
}

static void chan_send_cfg(host_t *h, link_t *l, chan *c)
{
    unsigned char r[4];

    put16(r, c->dcid);
    put16(r + 2, 0);                    /* flags; no options: defaults */
    if (!sig_send(h, l, SIG_CFG_REQ, next_sig_id(h), r, 4)) return;
    c->t_cfg = now_ms();
    c->cfg_tries++;
}

static void chan_check_open(link_t *l, chan *c)
{
    if (c->st == CH_CONFIG && c->cfg_ours_ok && c->cfg_theirs_ok) {
        chan_set(c, CH_OPEN);
        c->refused = 0;
        c->retry_at = 0;
        log_line("pad %s: channel %#x open", addr_str(l->addr), c->psm);
    }
}

static void chan_connect(host_t *h, link_t *l, chan *c)
{
    unsigned char r[4];

    if (now_ms() < c->retry_at) return;
    put16(r, c->psm);
    put16(r + 2, c->scid);
    if (sig_send(h, l, SIG_CONN_REQ, next_sig_id(h), r, 4)) chan_set(c, CH_CONNECTING);
}

static void chan_close(host_t *h, link_t *l, chan *c)
{
    unsigned char r[4];

    if (c->st == CH_OPEN || c->st == CH_CONFIG) {
        put16(r, c->dcid);
        put16(r + 2, c->scid);
        sig_send(h, l, SIG_DISC_REQ, next_sig_id(h), r, 4);
    }
    chan_set(c, CH_CLOSED);
}

/* The pad closed a channel, or it never finished: without both HID
 * channels the pad is of no use. */
static void chan_lost(host_t *h, link_t *l, chan *c)
{
    chan_set(c, CH_CLOSED);
    if (c != &l->sdp && l->ready) link_disconnect(h, l, "HID channel closed");
}

static void chan_tick(host_t *h, link_t *l, chan *c, long now)
{
    if (c->st == CH_CONNECTING && now - c->t_state > T_CHAN_CONNECT) {
        log_line("pad %s: channel %#x: no connection response", addr_str(l->addr), c->psm);
        chan_set(c, CH_CLOSED);         /* opened again by the link's step */
    } else if (c->st == CH_CONFIG && now - c->t_state > T_CFG_TIMEOUT) {
        /* Only the pad can repeat its configuration request; if it went to
         * the system's driver, start the channel over. */
        log_line("pad %s: channel %#x: configuration stuck, reopening (ours %d theirs %d tries %d dcid %#x)", addr_str(l->addr), c->psm, c->cfg_ours_ok, c->cfg_theirs_ok, c->cfg_tries, c->dcid);
        chan_close(h, l, c);
    } else if (c->st == CH_CONFIG && !c->cfg_ours_ok && now - c->t_cfg >= T_CFG_RESEND) {
        if (c->cfg_tries >= CFG_TRIES) {
            log_line("pad %s: channel %#x: configuration never answered", addr_str(l->addr), c->psm);
            chan_close(h, l, c);
        } else {
            chan_send_cfg(h, l, c);
        }
    }
}

static void on_signaling(host_t *h, link_t *l, const unsigned char *d, int len)
{
    while (len >= 4 && !l->disconnecting && !setup_expired(l, now_ms())) {
        unsigned char code = d[0], id = d[1], r[16];
        int clen = (int)le16(d + 2);
        const unsigned char *c = d + 4;
        chan *ch;

        if (4 + clen > len) break;

        switch (code) {
        case SIG_CONN_REQ:      /* psm, source cid */
            if (clen < 4) break;
            ch = chan_by_psm(l, le16(c));
            put16(r + 2, le16(c + 2));
            put16(r + 6, 0);
            if (!ch) {
                put16(r, 0);
                put16(r + 4, 0x0002);   /* PSM not supported */
                sig_send(h, l, SIG_CONN_RSP, id, r, 8);
                break;
            }
            /* The pad opens its own channel: take it, even over one of
             * ours still being set up. */
            put16(r, ch->scid);
            put16(r + 4, 0);            /* success */
            if (!sig_send(h, l, SIG_CONN_RSP, id, r, 8)) break;
            ch->early_cfg = 0;
            chan_set(ch, CH_CONFIG);
            ch->dcid = le16(c + 2);
            chan_send_cfg(h, l, ch);
            log_line("pad %s: accepted channel %#x", addr_str(l->addr), ch->psm);
            break;

        case SIG_CONN_RSP:      /* dcid, scid, result, status */
            if (clen < 8) break;
            ch = chan_by_scid(l, le16(c + 2));
            if (!ch || ch->st != CH_CONNECTING) break;
            if (le16(c + 4) == 1) break;            /* pending */
            if (le16(c + 4) != 0) {
                log_line("pad %s: channel %#x refused (%u)", addr_str(l->addr), ch->psm, le16(c + 4));
                long delay = 250L << (ch->refused < 4 ? ch->refused : 4);
                ch->refused++;
                chan_set(ch, CH_CLOSED);
                ch->retry_at = now_ms() + delay;
                /* "No resources" for the first channel (SDP) again and again on
                 * a link just made: the pad is busy with something of its own
                 * (the 8BitDo refused 8 times on its first link, twice on the
                 * console, with and without a call of its own turned down, and
                 * a new link worked at once both times). A fresh link is made
                 * instead of waiting out the eight refusals: at most
                 * FRESH_LINK_TRIES per search, then the refusals run out as before. */
                if (le16(c + 4) == 4 && l->pairing && ch->psm == 0x01 && ch->refused >= 3 &&
                    h->fresh_left > 0 && !l->retry_revision && l->search == h->search &&
                    l->generation == h->last_link && memcmp(h->last_call, l->addr, 6) == 0 &&
                    now_ms() < h->pair_until) {
                    h->fresh_left--;                    /* the search window is not stretched */
                    long requested = link_disconnect(h, l, "no resources for a channel: a fresh link is made");
                    fresh_disconnect(h, l, requested);
                    break;
                }
                if (ch->refused >= 8)
                    link_disconnect(h, l, "channel refused eight times");
                break;
            }
            ch->dcid = le16(c);
            chan_set(ch, CH_CONFIG);
            chan_send_cfg(h, l, ch);
            if (ch->early_cfg) {
                put16(r, ch->dcid);
                put16(r + 2, 0); put16(r + 4, 0);
                if (!sig_send(h, l, SIG_CFG_RSP, ch->early_cfg_id, r, 6)) break;
                ch->early_cfg = 0;
                ch->cfg_theirs_ok = 1;
                chan_check_open(l, ch);
                log_line("pad %s: early default config answered on PSM %#x", addr_str(l->addr), ch->psm);
            }
            break;

        case SIG_CFG_REQ:       /* dcid (ours), flags, options */
            if (clen < 4) break;
            ch = chan_by_scid(l, le16(c));
            if (!ch) break;
            if (ch->st == CH_CONNECTING) {
                /* Only the default, complete request needs no option parsing.
                 * Keep its identifier until our peer CID is known. Requests
                 * with options/continuation retain the previous retry path. */
                if (clen == 4 && le16(c + 2) == 0) {
                    ch->early_cfg_id = id;
                    ch->early_cfg = 1;
                }
                break;
            }
            put16(r, ch->dcid);
            put16(r + 2, 0);
            put16(r + 4, 0);            /* success, options as asked */
            if (!sig_send(h, l, SIG_CFG_RSP, id, r, 6)) break;
            ch->cfg_theirs_ok = 1;
            chan_check_open(l, ch);
            break;

        case SIG_CFG_RSP:       /* scid (ours), flags, result */
            if (clen < 6) break;
            ch = chan_by_scid(l, le16(c));
            if (!ch) break;
            if (le16(c + 4) == 0) {
                ch->cfg_ours_ok = 1;
                chan_check_open(l, ch);
            } else {
                log_line("pad %s: channel %#x configuration result %u",
                         addr_str(l->addr), ch->psm, le16(c + 4));
            }
            break;

        case SIG_DISC_REQ:      /* dcid (ours), scid */
            if (clen < 4) break;
            sig_send(h, l, SIG_DISC_RSP, id, c, 4);
            ch = chan_by_scid(l, le16(c));
            if (ch) chan_lost(h, l, ch);
            break;

        case SIG_DISC_RSP:
            break;

        case SIG_ECHO_REQ:
            sig_send(h, l, SIG_ECHO_RSP, id, c, clen < 32 ? clen : 32);
            break;

        case SIG_INFO_REQ:
            if (clen < 2) break;
            memset(r, 0, sizeof r);
            put16(r, le16(c));
            if (le16(c) == 2) {                 /* extended features: none */
                sig_send(h, l, SIG_INFO_RSP, id, r, 8);
            } else if (le16(c) == 3) {          /* fixed channels: signaling */
                r[4] = 0x02;
                sig_send(h, l, SIG_INFO_RSP, id, r, 12);
            } else {
                put16(r + 2, 1);                /* not supported */
                sig_send(h, l, SIG_INFO_RSP, id, r, 4);
            }
            break;

        case SIG_REJECT:
            log_line("pad %s: command rejected (reason %u)", addr_str(l->addr),
                     clen >= 2 ? le16(c) : 0);
            break;

        default:
            break;
        }
        d += 4 + clen;
        len -= 4 + clen;
    }
}

/* ---- SDP client: the Device ID record ------------------------------------- */

/* One data element header: sets type and content length, returns the
 * header length or 0 if it does not fit. */
static int de_header(const unsigned char *p, int avail, int *type, int *clen)
{
    static const int fixed[5] = { 1, 2, 4, 8, 16 };
    int size;

    if (avail < 1) return 0;
    *type = p[0] >> 3;
    size = p[0] & 7;
    if (*type == 0) { *clen = 0; return 1; }
    if (size < 5) { *clen = fixed[size]; return 1 + *clen <= avail ? 1 : 0; }
    if (size == 5) { if (avail < 2) return 0; *clen = p[1]; return 2 + *clen <= avail ? 2 : 0; }
    if (size == 6) { if (avail < 3) return 0; *clen = (int)be16(p + 1); return 3 + *clen <= avail ? 3 : 0; }
    if (avail < 5) return 0;
    {   /* 32-bit length: compared unsigned, as a huge one is no int */
        uint32_t big = be32(p + 1);
        if (big > (uint32_t)(avail - 5)) return 0;
        *clen = (int)big;
    }
    return 5;
}

/* Walks an attribute list depth-first, flattening the sequences: the
 * Device ID's vendor (0x0201) and product (0x0202) are each an attribute
 * id followed by a 16-bit value. Returns 1 if both were found. */
int sdp_find_ids(const unsigned char *p, int n, uint16_t *vid, uint16_t *pid)
{
    int i = 0, want = 0, got = 0;

    while (i < n) {
        int type, clen, hl = de_header(p + i, n - i, &type, &clen);

        if (!hl) return 0;
        if (type == 6 || type == 7) {   /* sequence: step inside */
            i += hl;
            continue;
        }
        if (type == 1 && clen == 2) {
            unsigned v = be16(p + i + hl);
            if (want == 1) { *vid = (uint16_t)v; got |= 1; want = 0; }
            else if (want == 2) { *pid = (uint16_t)v; got |= 2; want = 0; }
            else if (v == 0x0201) want = 1;
            else if (v == 0x0202) want = 2;
        } else {
            want = 0;
        }
        i += hl + clen;
    }
    return got == 3;
}

/* The HID descriptor list: {{0x22, descriptor bytes}}. Finds the bytes
 * that follow a one-byte 0x22 (report descriptor type). */
static int sdp_find_descriptor(const unsigned char *p, int n, const unsigned char **desc, int *dlen)
{
    int i = 0, after_type = 0;

    while (i < n) {
        int type, clen, hl = de_header(p + i, n - i, &type, &clen);

        if (!hl) return 0;
        if (type == 6 || type == 7) {
            i += hl;
            continue;
        }
        if (type == 4 && after_type) {          /* text string: the descriptor */
            *desc = p + i + hl;
            *dlen = clen;
            return 1;
        }
        after_type = type == 1 && clen == 1 && p[i + hl] == 0x22;
        i += hl + clen;
    }
    return 0;
}

static void sdp_send_request(host_t *h, link_t *l)
{
    /* Service Search Attribute requests, each answer up to 256 bytes:
     *   ids:  {UUID 0x1200 PnP Information}, attributes 0x0200-0x0205
     *   desc: {UUID 0x1124 HID}, attribute 0x0206 HIDDescriptorList */
    static const unsigned char ids[] = {
        0x35, 0x03, 0x19, 0x12, 0x00,  0x01, 0x00,
        0x35, 0x05, 0x0A, 0x02, 0x00, 0x02, 0x05,
    };
    static const unsigned char desc[] = {
        0x35, 0x03, 0x19, 0x11, 0x24,  0x01, 0x00,
        0x35, 0x03, 0x09, 0x02, 0x06,
    };
    const unsigned char *body = l->sdp_query == SDP_Q_IDS ? ids : desc;
    int blen = l->sdp_query == SDP_Q_IDS ? (int)sizeof ids : (int)sizeof desc;
    unsigned char req[64], two[24];
    unsigned char pdu = 0x06;           /* Service Search Attribute */
    int n = 5;

    if (l->sdp_two_step && !l->sdp_have_records) {
        /* Service Search: the same pattern, up to SDP_RECORDS handles */
        memcpy(two, body, 5);
        two[5] = 0x00;
        two[6] = SDP_RECORDS;
        body = two;
        blen = 7;
        pdu = 0x02;
    } else if (l->sdp_two_step) {
        /* Service Attribute: one record's handle, then the same byte limit
         * and attribute list as in the one-step request */
        uint32_t rec = l->sdp_rec[l->sdp_irec];
        two[0] = (unsigned char)(rec >> 24);
        two[1] = (unsigned char)(rec >> 16);
        two[2] = (unsigned char)(rec >> 8);
        two[3] = (unsigned char)rec;
        memcpy(two + 4, body + 5, (size_t)(blen - 5));
        body = two;
        blen = 4 + blen - 5;
        pdu = 0x04;
    }
    memcpy(req + n, body, (size_t)blen);
    n += blen;
    req[n++] = (unsigned char)l->sdp_cont_len;
    memcpy(req + n, l->sdp_cont, (size_t)l->sdp_cont_len);
    n += l->sdp_cont_len;

    l->sdp_tid = (l->sdp_tid + 1) & 0xFFFF;
    req[0] = pdu;
    req[1] = (unsigned char)(l->sdp_tid >> 8);
    req[2] = (unsigned char)l->sdp_tid;
    req[3] = (unsigned char)((n - 5) >> 8);
    req[4] = (unsigned char)(n - 5);
    if (!l2_send(h, l, l->sdp.dcid, req, n)) return;
    l->sdp_sent = 1;
    l->sdp_tries++;
    l->t_sdp = now_ms();
}

static void sdp_start(link_t *l, int query)
{
    l->sdp_query = query;
    l->sdp_sent = l->sdp_tries = 0;
    l->sdp_len = l->sdp_cont_len = 0;
    l->sdp_have_records = l->sdp_nrec = l->sdp_irec = 0;
}

/* A query is over: use what it brought, or what failing means. A pad that
 * did not answer the one-step query is asked again in two steps first. */
static int ids_from_name(const char *name, uint16_t *vid, uint16_t *pid);

static void sdp_finish(host_t *h, link_t *l, int ok)
{
    int query = l->sdp_query;

    if (!ok && !l->sdp_two_step && query) {
        l->sdp_two_step = 1;
        log_line("pad %s: no answer to the one-step SDP query; asking in two steps", addr_str(l->addr));
        sdp_start(l, query);
        return;
    }
    l->sdp_query = 0;
    if (query == SDP_Q_IDS) {
        uint16_t vid = 0, pid = 0;
        if (ok && sdp_find_ids(l->sdp_buf, l->sdp_len, &vid, &pid)) {
            db_rec *r = db_put(h, l->addr);
            r->vid = vid;
            r->pid = pid;
            db_save(h);
            log_line("pad %s: vendor %04x product %04x", addr_str(l->addr), vid, pid);
        } else {
            log_line("pad %s: no Device ID record, treating it as generic", addr_str(l->addr));
        }
        if (!vid && !pid && ids_from_name(l->name, &vid, &pid))
            log_line("pad %s: name matched %04x:%04x", addr_str(l->addr), vid, pid);
        l->vid = vid;
        l->pid = pid;
        l->ids_known = 1;
    } else if (query == SDP_Q_DESC) {
        const unsigned char *desc;
        int dlen;
        if (ok && sdp_find_descriptor(l->sdp_buf, l->sdp_len, &desc, &dlen) &&
            generic_setup(l->pctx.bytes, desc, dlen, l->vid, l->pid, h->map_dir)) {
            l->prof = &generic_profile;
        } else {
            link_disconnect(h, l, "no usable HID descriptor");
        }
    }
}

/* Two steps, first answer: the matching records' handles. */
static void sdp_on_records(host_t *h, link_t *l, const unsigned char *d, int len)
{
    int count, end, cl, i;

    if (len < 10) { sdp_finish(h, l, 0); return; }
    count = (int)be16(d + 7);
    end = 9 + 4 * count;
    if (end >= len) { sdp_finish(h, l, 0); return; }
    for (i = 0; i < count && l->sdp_nrec < SDP_RECORDS; i++)
        l->sdp_rec[l->sdp_nrec++] = be32(d + 9 + 4 * i);
    cl = d[end];
    if (cl > (int)sizeof l->sdp_cont || end + 1 + cl > len) { sdp_finish(h, l, 0); return; }
    if (cl && l->sdp_nrec < SDP_RECORDS) {          /* more handles to come */
        memcpy(l->sdp_cont, d + end + 1, (size_t)cl);
        l->sdp_cont_len = cl;
        l->sdp_tries = 0;
        sdp_send_request(h, l);
        return;
    }
    if (!l->sdp_nrec) {                             /* no such record: like an empty answer */
        sdp_finish(h, l, 1);
        return;
    }
    l->sdp_have_records = 1;
    l->sdp_irec = 0;
    l->sdp_cont_len = l->sdp_len = 0;
    l->sdp_tries = 0;
    sdp_send_request(h, l);
}

/* Two steps: one record read; was what we look for in it? */
static int sdp_found(link_t *l)
{
    uint16_t vid, pid;
    const unsigned char *desc;
    int dlen;

    if (l->sdp_query == SDP_Q_IDS) return sdp_find_ids(l->sdp_buf, l->sdp_len, &vid, &pid);
    return sdp_find_descriptor(l->sdp_buf, l->sdp_len, &desc, &dlen);
}

static void on_sdp(host_t *h, link_t *l, const unsigned char *d, int len)
{
    int bytes, cl;
    unsigned char want = !l->sdp_two_step ? 0x07 : l->sdp_have_records ? 0x05 : 0x03;

    if (!l->sdp_query || !l->sdp_sent || len < 5) return;
    if (be16(d + 1) != l->sdp_tid) return;          /* an answer to an older try */
    if (d[0] != want || len < 8) {
        sdp_finish(h, l, 0);
        return;
    }
    if (want == 0x03) {
        sdp_on_records(h, l, d, len);
        return;
    }
    bytes = (int)be16(d + 5);
    if (8 + bytes > len || l->sdp_len + bytes > (int)sizeof l->sdp_buf) {
        sdp_finish(h, l, 0);
        return;
    }
    memcpy(l->sdp_buf + l->sdp_len, d + 7, (size_t)bytes);
    l->sdp_len += bytes;
    cl = d[7 + bytes];
    if (cl > (int)sizeof l->sdp_cont || 8 + bytes + cl > len) {
        sdp_finish(h, l, 0);
        return;
    }
    if (cl) {                                       /* more to come: ask for it */
        memcpy(l->sdp_cont, d + 8 + bytes, (size_t)cl);
        l->sdp_cont_len = cl;
        l->sdp_tries = 0;
        sdp_send_request(h, l);
        return;
    }
    if (want == 0x05 && !sdp_found(l) && l->sdp_irec + 1 < l->sdp_nrec) {
        l->sdp_irec++;                              /* not in this record: the next one */
        l->sdp_cont_len = l->sdp_len = 0;
        l->sdp_tries = 0;
        sdp_send_request(h, l);
        return;
    }
    sdp_finish(h, l, 1);
}

/* Moves an SDP query along: channel, request, retries. */
static void sdp_step(host_t *h, link_t *l, long now)
{
    chan_tick(h, l, &l->sdp, now);
    if (l->sdp.st == CH_CLOSED) {
        chan_connect(h, l, &l->sdp);
    } else if (l->sdp.st == CH_OPEN && (!l->sdp_sent || now - l->t_sdp > T_SDP_RESEND)) {
        if (l->sdp_tries >= SDP_TRIES) {
            log_line("pad %s: SDP not answered", addr_str(l->addr));
            sdp_finish(h, l, 0);
        } else {
            sdp_send_request(h, l);
        }
    }
}

/* ---- HID ------------------------------------------------------------------ */

/* Sends an output report: buf[1..n] is the report, id first; buf[0] is
 * room for the Classic HID header. */
static int send_report(host_t *h, link_t *l, unsigned char *buf, int n)
{
    if (l->le) return le_send_report(h, l, buf + 1, n);
    buf[0] = HID_DATA_OUTPUT;
    return l2_send(h, l, l->intr.dcid, buf, n + 1);
}

static int send_output(host_t *h, link_t *l)
{
    unsigned char buf[128];
    int n;

    if (!l->ready || !l->prof->build_output) return 0;
    n = l->prof->build_output(l->pctx.bytes, &l->out, buf + 1, (int)sizeof buf - 1);
    if (n <= 0) return 0;
    if (!send_report(h, l, buf, n)) return 0;
    l->t_out = now_ms();
    return 1;
}

/* Tells a Classic pad to forget this host (HID "virtual cable unplug"):
 * otherwise it keeps calling this controller every time it is switched on,
 * even after being forgotten here, and the system answers in our place. */
static void send_unplug(host_t *h, link_t *l)
{
    unsigned char b[1] = { HID_CONTROL_UNPLUG };

    if (l->le || !l->connected || l->ctrl.st != CH_OPEN) return;
    if (l2_send(h, l, l->ctrl.dcid, b, 1))
        log_line("pad %s: told to forget this host", addr_str(l->addr));
}

static void on_hid(host_t *h, link_t *l, const chan *c, const unsigned char *d, int len)
{
    if (len < 1) return;
    if (c == &l->ctrl) {
        if (d[0] == HID_CONTROL_UNPLUG) link_disconnect(h, l, "virtual cable unplugged");
        return;                         /* handshakes and feature data unused */
    }
    if (d[0] != HID_DATA_INPUT || len < 2) return;
    link_input(h, l, d + 1, len - 1);
}

static void announce(host_t *h, link_t *l, int report_id, int len);
static void note_report(link_t *l, int id);

/* One input report, id first, from either transport. */
void link_input(host_t *h, link_t *l, const unsigned char *rep, int len)
{
    int r;

    if (!l->prof || len < 1) return;
    note_report(l, rep[0]);
    r = l->prof->parse(l->pctx.bytes, rep, len, &l->st);
    if (r == PARSE_REINIT) {
        /* It dropped its report mode (a Wii pad after a status report):
         * the wake-up sequence is sent again at once. */
        l->full = 0;
        l->init_done = 0;
        l->init_step = 0;
        l->init_rounds = 0;
        l->t_init = now_ms() - T_INIT_STEP;
        return;
    }
    if (r == PARSE_FULL) l->full = 1;
    if (r != PARSE_NONE && l->ready && !l->announced) announce(h, l, rep[0], len);
    if (r != PARSE_NONE && l->ready && h->ev.on_state)
        h->ev.on_state(h->ev.ud, slot_of(h, l), &l->st);
}

void link_ready(host_t *h, link_t *l)
{
    pad_info info;

    if (l->disconnecting || setup_expired(l, now_ms())) return;
    l->ready = 1;
    if (l->retry_revision && l->search == h->search) h->fresh = (fresh_retry){0};
    l->retry_revision = 0;
    l->ssp_stage = 0;
    if (memcmp(h->last_call, l->addr, 6) == 0) {    /* the call worked: no extra tries left */
        h->repage_left = 0;
        h->repage_at = 0;
    }
    memset(&info, 0, sizeof info);
    info.vid = l->vid;
    info.pid = l->pid;
    info.profile = l->prof->name;
    memcpy(info.addr, l->addr, 6);
    (void)info;
    log_line("pad %s: ready as %s in slot %d", addr_str(l->addr), l->prof->name, slot_of(h, l));
}

/* The pad's virtual DualSense is created at its first input, not when its
 * link is ready: a pad that links but stays silent (the 8BitDo coming back
 * from sleep) would otherwise leave a virtual pad that never moves, and
 * the console's user screen would wait on it and take no other pad. */
static void announce(host_t *h, link_t *l, int report_id, int len)
{
    pad_info info;

    l->announced = 1;
    memset(&info, 0, sizeof info);
    info.vid = l->vid;
    info.pid = l->pid;
    info.profile = l->prof->name;
    memcpy(info.addr, l->addr, 6);
    log_line("pad %s: first input (report %#04x, %d bytes): virtual DualSense created", addr_str(l->addr), report_id, len);
    if (h->ev.on_connect) h->ev.on_connect(h->ev.ud, slot_of(h, l), &info);
}

/* Which reports a pad sends, for the log when it does not wake up. */
static void note_report(link_t *l, int id)
{
    int i;

    for (i = 0; i < 4; i++) {
        if (l->seen_n[i] && l->seen_id[i] == id) { l->seen_n[i]++; return; }
        if (!l->seen_n[i]) { l->seen_id[i] = (unsigned char)id; l->seen_n[i] = 1; return; }
    }
}

/* Asks for a feature report on the control channel (HID GET_REPORT). Some
 * DualShock 4 clones stay in their short report 0x01 until their
 * calibration (0x05) is read, as the PS4 itself does when one connects. */
static void ask_feature(host_t *h, link_t *l, unsigned char id)
{
    unsigned char b[2] = { 0x43, 0 };   /* GET_REPORT, feature */

    if (l->le || !l->connected || l->ctrl.st != CH_OPEN) return;
    b[1] = id;
    if (l2_send(h, l, l->ctrl.dcid, b, 2) && l->init_rounds == 1)
        log_line("pad %s: still in its short report; asking for its feature report %#04x", addr_str(l->addr), id);
}

/* Sends the pad's wake-up sequence one report at a time, and repeats it
 * while the pad has not switched to its full report. */
void init_tick(host_t *h, link_t *l, long now)
{
    unsigned char buf[128];
    int n;

    if (l->init_done || !l->prof->init_report) return;
    if (l->init_step < 0) {                     /* between rounds */
        if (l->full) l->init_done = 1;
        else if (now - l->t_init >= (l->init_rounds >= INIT_ROUNDS ? T_INIT_SLOW : T_INIT_RETRY)) {
            l->init_step = 0;
            if (l->prof->wake_feature) ask_feature(h, l, l->prof->wake_feature);
        }
        return;
    }
    if (now - l->t_init < T_INIT_STEP) return;

    n = l->prof->init_report(l->pctx.bytes, l->init_step, &l->out, buf + 1, (int)sizeof buf - 1);
    if (n > 0) {
        if (!send_report(h, l, buf, n)) return;
        l->init_step++;
        l->t_init = now;
        return;
    }
    l->init_rounds++;
    if (!l->prof->needs_full || l->full) {
        l->init_done = 1;
    } else {
        /* A pad left in its simple report sends buttons and sticks in another
         * layout (it "goes mad" until it switches): never give up, keep
         * asking every few seconds once the quick rounds are spent. */
        if (l->init_rounds == INIT_ROUNDS) {
            char seen[64];
            int i, pos = 0;
            seen[0] = 0;
            for (i = 0; i < 4 && l->seen_n[i]; i++)
                pos += snprintf(seen + pos, sizeof seen - (size_t)pos, " %#04x x%d", l->seen_id[i], l->seen_n[i]);
            log_line("pad %s: not in its full report yet; asking again every %d s (reports seen:%s)",
                     addr_str(l->addr), T_INIT_SLOW / 1000, pos ? seen : " none");
        }
        l->init_step = -1;
        l->t_init = now;
    }
}

/* ---- inbound ACL ---------------------------------------------------------- */

static void on_frame(host_t *h, link_t *l, unsigned cid, const unsigned char *d, int len)
{
    chan *c;

    if (l->le) {
        le_on_frame(h, l, cid, d, len);
        return;
    }
    if (cid == CID_SIGNALING) {
        on_signaling(h, l, d, len);
        return;
    }
    c = chan_by_scid(l, cid);
    if (!c) return;
    if (c == &l->sdp) on_sdp(h, l, d, len);
    else on_hid(h, l, c, d, len);
}

void on_acl(host_t *h, const unsigned char *pkt, int len)
{
    unsigned hdr;
    int pb, dlen;
    link_t *l;

    if (len < 4) return;
    hdr = le16(pkt);
    pb = (int)(hdr >> 12) & 3;
    dlen = (int)le16(pkt + 2);
    l = link_by_handle(h, hdr);
    if (!l || l->disconnecting || 4 + dlen > len) return;
    if (pb == 1) {                      /* continuation */
        if (!l->rx_need || l->rx_len + dlen > (int)sizeof l->rx) {
            l->rx_len = l->rx_need = 0;
            return;
        }
        memcpy(l->rx + l->rx_len, pkt + 4, (size_t)dlen);
        l->rx_len += dlen;
    } else {                            /* start: a lost tail is abandoned */
        if (dlen < 4 || dlen > (int)sizeof l->rx) return;
        memcpy(l->rx, pkt + 4, (size_t)dlen);
        l->rx_len = dlen;
        l->rx_need = 4 + (int)le16(pkt + 4);
    }
    l->last_acl = now_ms();
    l->check_unanswered = l->check_failures = 0;
    if (l->rx_need && l->rx_len >= l->rx_need) {
        int need = l->rx_need;
        l->rx_len = l->rx_need = 0;
        if (!setup_expired(l, l->last_acl))
            on_frame(h, l, le16(l->rx + 2), l->rx + 4, need - 4);
    }
}

/* ---- HCI events ----------------------------------------------------------- */

static int is_banned(const host_t *h, const unsigned char *addr);

static int send_io_cap_reply(host_t *h, const unsigned char *addr)
{
    unsigned char p[9];

    memcpy(p, addr, 6);
    p[6] = 0x03;                        /* NoInputNoOutput */
    p[7] = 0x00;                        /* no OOB data */
    p[8] = 0x04;                        /* general bonding, no MITM */
    return send_cmd(h, OP_IO_CAP_REPLY, p, 9);
}

static int owns_inquiry(const host_t *h)
{
    return search_decide(h->inquiring, SEARCH_EXPIRE).action == SEARCH_CANCEL;
}

static void end_inquiry(host_t *h)
{
    if (advance_search(h, SEARCH_EXPIRE) == SEARCH_CANCEL)
        send_cmd(h, OP_INQUIRY_CANCEL, NULL, 0);
}

static link_t *prepare_call(host_t *h, const unsigned char *rec, unsigned long reuse)
{
    link_t *l;

    if (h->discovery_blocked || is_banned(h, rec) || link_by_addr(h, rec) ||
        (h->collision_blocked && memcmp(h->collision_addr, rec, 6) == 0)) return NULL;
    if (!reuse && h->fresh.link && !memcmp(h->fresh.call, rec, 6) &&
        (h->fresh.due || now_ms() >= h->pair_until)) return NULL;
    l = link_new(h, rec);
    if (!l) {
        log_line("pairing: no free slot");
        return NULL;
    }
    h->fresh.due = 0;
    if (!reuse && db_find(h, rec)) {
        log_line("pad %s: in pairing mode again, forgetting its old key", addr_str(rec));
        db_forget(h, rec);
    }
    l->retry_revision = reuse;
    l->search = h->search;
    h->last_link = l->generation;
    l->pairing = 1;
    l->cod = (uint32_t)rec[8] | (uint32_t)rec[9] << 8 | (uint32_t)rec[10] << 16;
    memcpy(h->last_call, rec, sizeof h->last_call);
    return l;
}

link_t *prepare_pair(host_t *h, const unsigned char *rec)
{
    link_t *l = prepare_call(h, rec, 0);
    if (l) h->repage_left = REPAGE_TRIES;
    return l;
}

static fresh_action fresh_admission(host_t *h, const link_t *page, long now, int confirming)
{
    const fresh_retry *r = &h->fresh;
    const db_rec *key = db_find(h, r->call);
    fresh_context c = {
        .confirming=confirming,
        .search=h->search, .last_link=h->last_link,
        .prepared=page ? page->generation : 0,
        .revision=key && !key->le ? key->classic_revision : 0,
        .running=!h->closing && !h->dead && now < h->pair_until &&
                 !(h->ev.pair_request && *h->ev.pair_request),
        .blocked=h->discovery_blocked || is_banned(h, r->call) ||
                 (page && (page->search != r->search || page->retry_revision != r->revision)),
        .occupied=link_by_addr(h, r->call) != page
    };
    return fresh_retry_action(*r, c, now);
}

link_t *take_repage(host_t *h, long now)
{
    fresh_retry *r = &h->fresh;
    if (r->due) {
        fresh_action action = host_running(h) ? fresh_admission(h, NULL, now, 0) : FRESH_CANCEL;
        if (action == FRESH_WAIT) return NULL;
        r->due = 0;
        if (action != FRESH_PAGE) return NULL;
        h->reject_pending = 0;
        return prepare_call(h, r->call, r->revision);
    }
    unsigned char rec[14];
    if (!h->repage_at || now < h->repage_at) return NULL;
    memcpy(rec, h->last_call, sizeof rec);
    h->repage_at = 0;
    h->reject_pending = 0;
    return prepare_call(h, rec, 0);
}

static void pair_with(host_t *h, link_t *l)
{
    unsigned char p[13];
    const unsigned char *rec = h->last_call;
    if (!l) return;
    end_inquiry(h);

    memcpy(p, rec, 6);
    put16(p + 6, 0xCC18);               /* DM1..DH5 */
    p[8] = rec[6];                      /* page scan repetition mode */
    p[9] = 0;
    put16(p + 10, le16(rec + 11) | 0x8000);   /* clock offset, valid */
    p[12] = 1;                          /* allow role switch */
    if ((l->retry_revision && (now_ms() >= h->fresh.expires ||
         (h->ev.pair_request && *h->ev.pair_request))) ||
        submit_cmd(h, OP_CREATE_CONNECTION, p, 13, l) != SUBMITTED) {
        /* No submitted call: the candidate may be an orphan event tail. */
        log_line("pairing: connection attempt not sent");
        link_free(h, l);
        return;
    }
    if (h->hci.framed_events) {
        char hex[3 * 14 + 1];
        int k;
        for (k = 0; k < 14; k++) snprintf(hex + 3 * k, 4, "%02x ", rec[k]);
        log_line("pad %s: call data: page-scan mode %u, clock offset %04x, answer %s", addr_str(rec),
                 (unsigned)rec[6], (unsigned)le16(rec + 11), hex);
    }
    log_line("pad %s: connecting to pair", addr_str(rec));
}

/* ---- banned addresses ---------------------------------------------------------
 *
 * <data dir>/ban.txt lists Bluetooth addresses (one per line, "AA:BB:CC:DD:EE:FF"
 * or "AABBCCDDEEFF", '#' starts a comment) that the search must never look at:
 * the console's own DualSense controllers. A banned address is skipped as soon
 * as the search reports it, before anything else is done with it. With no
 * ban.txt nothing changes. */

static int is_banned(const host_t *h, const unsigned char *addr)
{
    int i;

    for (i = 0; i < h->n_ban; i++)
        if (memcmp(h->ban[i], addr, 6) == 0) return 1;
    return 0;
}

static void ban_load(host_t *h)
{
    char line[96];
    FILE *f = fopen(h->ban_path, "r");

    if (!f) return;
    while (h->n_ban < 16 && fgets(line, sizeof line, f)) {
        unsigned v[6];
        char *hash = strchr(line, '#');
        int i;

        if (hash) *hash = '\0';
        if (sscanf(line, " %2x:%2x:%2x:%2x:%2x:%2x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6 &&
            sscanf(line, " %2x%2x%2x%2x%2x%2x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
            continue;
        for (i = 0; i < 6; i++) h->ban[h->n_ban][5 - i] = (unsigned char)v[i];     /* shown MSB first */
        h->n_ban++;
    }
    fclose(f);
    log_line("ban list: %d address(es) the search will never look at", h->n_ban);
}

/* An inquiry record: addr 6, page scan mode 1, reserved 1, class 3,
 * clock offset 2, RSSI 1. */
/* What a pad in range says about itself before any connection (its
 * extended inquiry response): name, services, maybe its model. Logged
 * during a search, for pads of the game pad class, to learn which models
 * can be told apart without connecting. */
static void log_eir(host_t *h, const unsigned char *rec, const unsigned char *eir, int n)
{
    uint32_t cod = (uint32_t)rec[8] | (uint32_t)rec[9] << 8 | (uint32_t)rec[10] << 16;
    char out[200];
    int pos = 0, i;

    if (!h->hci.framed_events || now_ms() >= h->pair_until || !profile_class_is_gamepad(cod)) return;
    for (i = 0; i + 1 < n && eir[i] > 0 && i + 1 + eir[i] <= n; i += 1 + eir[i]) {
        int type = eir[i + 1], dlen = eir[i] - 1, k;
        const unsigned char *d = eir + i + 2;
        if (pos > (int)sizeof out - 40) break;
        if (type == 0x08 || type == 0x09) {
            pos += snprintf(out + pos, sizeof out - (size_t)pos, " name=\"%.*s\"", dlen > 40 ? 40 : dlen, (const char *)d);
        } else {
            pos += snprintf(out + pos, sizeof out - (size_t)pos, " %02x:", type);
            for (k = 0; k < dlen && k < 12 && pos < (int)sizeof out - 4; k++)
                pos += snprintf(out + pos, sizeof out - (size_t)pos, "%02x", d[k]);
            if (dlen > 12 && pos < (int)sizeof out - 4) pos += snprintf(out + pos, sizeof out - (size_t)pos, "..");
        }
    }
    log_line("inquiry: %s class %06x eir%s", addr_str(rec), (unsigned)cod, pos ? out : " (empty)");
}

/* The model a pad announces about itself in its extended inquiry response
 * (the Device ID record, type 0x10: source, vendor, product, version).
 * Returns 1 and the ids when it is there. */
static int eir_device_id(const unsigned char *eir, int n, unsigned *vid, unsigned *pid)
{
    int i;

    if (!eir) return 0;
    for (i = 0; i + 1 < n && eir[i] > 0 && i + 1 + eir[i] <= n; i += 1 + eir[i]) {
        if (eir[i + 1] == 0x10 && eir[i] >= 9) {
            *vid = le16(eir + i + 4);
            *pid = le16(eir + i + 6);
            return 1;
        }
    }
    return 0;
}

/* Sony's own pads for the console (DualSense and DualSense Edge): the
 * system pairs and keeps them, and a second pairing with another host breaks
 * them. They are never touched, on any console. */
static int model_is_dualsense(unsigned vid, unsigned pid)
{
    return vid == 0x054C && (pid == 0x0CE6 || pid == 0x0DF2);
}

/* Whether an extended answer carries at least one field. */
/* The pad's name from its search answer (complete or short name), "" if none. */
static void eir_name(const unsigned char *eir, int n, char *out, int max)
{
    int i;

    out[0] = 0;
    if (!eir) return;
    for (i = 0; i + 1 < n && eir[i] > 0 && i + 1 + eir[i] <= n; i += 1 + eir[i]) {
        int type = eir[i + 1], len = eir[i] - 1;
        if ((type == 0x09 || type == 0x08) && len > 0) {
            if (len > max - 1) len = max - 1;
            memcpy(out, eir + i + 2, (size_t)len);
            out[len] = 0;
            if (type == 0x09) return;   /* the complete name wins */
        }
    }
}

/* Which PIN a pad asking for one gets: our address for Nintendo's Wii
 * pads (named "Nintendo RVL-...", or with the Wii Remote's class, or that
 * already refused "0000"), "0000" for the rest. */
static int pin_is_address(const host_t *h, const link_t *l)
{
    if (strncmp(l->name, "Nintendo RVL-", 13) == 0) return 1;
    if (l->cod == 0x002504) return 1;               /* peripheral, joystick: the Wii Remote */
    return h->pin_addr_set && memcmp(h->pin_addr, l->addr, 6) == 0;
}

/* Pads that give no vendor and product (some clones answer the Device ID
 * question empty) but say what they are in their name: read as the pad
 * they copy. */
static int ids_from_name(const char *name, uint16_t *vid, uint16_t *pid)
{
    static const struct { const char *name; uint16_t vid, pid; } k[] = {
        { "Wireless Controller",      0x054C, 0x05C4 },     /* DualShock 4 and its clones */
        { "Pro Controller",           0x057E, 0x2009 },     /* Switch Pro and pads emulating it */
        { "Xbox Wireless Controller", 0x045E, 0x02E0 },     /* Xbox One S, and clones in Xbox mode */
    };
    size_t i;

    for (i = 0; name[0] && i < sizeof k / sizeof k[0]; i++)
        if (strcmp(name, k[i].name) == 0) {
            *vid = k[i].vid;
            *pid = k[i].pid;
            return 1;
        }
    return 0;
}

static int eir_has_fields(const unsigned char *eir, int n)
{
    return n >= 2 && eir[0] > 0 && 1 + eir[0] <= n;
}

static void on_found(host_t *h, const unsigned char *rec, const unsigned char *eir, int eir_len)
{
    uint32_t cod = (uint32_t)rec[8] | (uint32_t)rec[9] << 8 | (uint32_t)rec[10] << 16;
    unsigned vid, pid;

    if (now_ms() >= h->pair_until) return;
    if (h->discovery_blocked || is_banned(h, rec)) return;          /* banned: not even looked at */
    if (!profile_class_is_gamepad(cod)) {
        log_line("inquiry: not a gamepad, ignored");
        return;
    }
    if (eir_device_id(eir, eir_len, &vid, &pid) && model_is_dualsense(vid, pid)) {
        static unsigned char last[6];
        static long last_at;
        if (memcmp(last, rec, 6) != 0 || now_ms() - last_at > 30000) {
            memcpy(last, rec, 6);
            last_at = now_ms();
            log_line("inquiry: DualSense left alone");
        }
        /* Remember the identity for this host session, including later replies
         * without EIR. Never persist this learned list to ban.txt. */
        if (h->n_ban < 16) memcpy(h->ban[h->n_ban++], rec, 6);
        else {
            h->discovery_blocked = 1;
            log_line("inquiry: exclusion list full; new Classic pairing blocked for this session");
        }
        /* It may have answered cut short before (no data, so no model then):
         * that pending call is cancelled, never made. */
        if (h->defer_at && memcmp(h->defer_rec, rec, 6) == 0) {
            h->defer_at = 0;
            log_line("inquiry: pending call to %s cancelled: it is a DualSense", addr_str(rec));
        }
        return;
    }
    /* Empty EIR is not proof of USB truncation. Keep the existing bounded
     * wait heuristic, but validate framing separately before reaching here. */
    if (eir && !eir_has_fields(eir, eir_len)) {
        if (!h->defer_at) {
            memcpy(h->defer_rec, rec, sizeof h->defer_rec);
            h->defer_at = now_ms();
            log_line("inquiry: %s answered without data; waiting up to %d s for a complete answer before calling it",
                     addr_str(rec), T_EIR_WAIT / 1000);
        }
        return;
    }
    if (h->defer_at && memcmp(h->defer_rec, rec, 6) == 0) h->defer_at = 0;
    log_line("found gamepad after %ld ms of search", now_ms() - h->search_started);
    pair_with(h, prepare_pair(h, rec));
    {
        link_t *nl = link_by_addr(h, rec);
        if (nl) eir_name(eir, eir_len, nl->name, (int)sizeof nl->name);
    }
}

/* An unknown existing handle may belong to the system. Never sweep handles
 * to recover a refused connection: there is no proof of ownership here. */
static void report_existing_link(host_t *h)
{
    if (h->purge_at && now_ms() - h->purge_at < 60000) return;
    h->purge_at = now_ms();
    log_line("connection already exists: preserving unknown/system links; stop pairing and reconnect the target pad");
}

/* A shared USB read can start mid-packet. Never dump a candidate payload,
 * even when its length matches. Only decode fixed diagnostic fields. */
static void event_summary(const char *label, const unsigned char *ev, int len)
{
    unsigned type = ev[0];
    if (ev[1] + 2 == len) {
        if ((type == 0x0f && len == 6) || (type == 0x0e && len >= 6)) {
            unsigned op = le16(ev + (type == 0x0f ? 4 : 3));
            if (op >= 0x0400 && op < 0x2400) {
                log_line("%s: event=0x%02x len=%d opcode=0x%04x status=0x%02x",
                         label, type, len, op, ev[type == 0x0f ? 2 : 5]);
                return;
            }
        } else if (type == 5 && len == 6) {
            log_line("%s: event=0x05 len=6 status=0x%02x handle=0x%04x reason=0x%02x",
                     label, ev[2], le16(ev + 3), ev[5]);
            return;
        } else if ((type == 3 && len == 13) || (type == 8 && len == 6) ||
                   ((type == 6 || type == 0x30) && len == 5)) {
            log_line("%s: event=0x%02x len=%d status=0x%02x handle=0x%04x",
                     label, type, len, ev[2], le16(ev + 3));
            return;
        } else if (type == 0x3e && len >= 4 &&
                   (ev[2] == 1 || ev[2] == 10 || ev[2] == 8 || ev[2] == 9)) {
            log_line("%s: event=0x3e len=%d subevent=0x%02x status=0x%02x",
                     label, len, ev[2], ev[3]);
            return;
        }
    }
    log_line("%s: event=0x%02x len=%d", label, type, len);
}

/* Diagnostics only: while a pad is linking (connected or being paged, not yet
 * ready), the events that matter for connecting and pairing are written to the
 * log, a limited number of them per run, to see where a pairing stalls. */
static void trace_linking(host_t *h, const unsigned char *ev, int len)
{
    static int budget = 300;
    char hex[3 * 12 + 1];
    int i, linking = 0, k;

    if (budget <= 0) return;
    switch (ev[0]) {
    case 0x03: case 0x05: case 0x06: case 0x08: case 0x0E: case 0x0F: case 0x17:
    case 0x18: case 0x31: case 0x32: case 0x33: case 0x36: break;
    default: return;
    }
    for (i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used && !h->links[i].ready) linking = 1;   /* pairing or reconnecting */
    if (!linking) return;
    budget--;
    if (!h->hci.framed_events) {
        if (!g_tune.trace) event_summary("link event", ev, len);
        return;
    }
    int visible = h->hci.framed_events ? hci_diag_event(ev, len) : 0;
    for (k = 0; k < visible && k < 12; k++)
        snprintf(hex + 3 * k, 4, "%02x ", ev[k]);
    hex[3 * k] = 0;
    log_line("link event: %s(len %d)", hex, len);
}

/* Validate only discovery events. A plausible header is not proof of
 * framing, so never scan payload bytes for a guessed next HCI event. */
static int inquiry_record_valid(const unsigned char *rec)
{
    int i, any = 0, all_ff = 1;
    for (i = 0; i < 6; i++) {
        any |= rec[i];
        if (rec[i] != 0xff) all_ff = 0;
    }
    return any && !all_ff && rec[6] <= 2;
}

static int inquiry_valid(const unsigned char *ev, int len)
{
    int i, n;
    if (len < 3 || len != 2 + ev[1]) return 0;
    n = ev[2];
    if (ev[0] == 0x2f) {
        if (len != 257 || n != 1 || !inquiry_record_valid(ev + 3)) return 0;
        for (i = 17; i < len && ev[i]; i += 1 + ev[i])
            if (i + 1 + ev[i] > len) return 0;
        return 1;
    }
    if (n < 1 || len != 3 + 14 * n) return 0;
    for (i = 0; i < n; i++)
        if (!inquiry_record_valid(ev + 3 + 14 * i)) return 0;
    return 1;
}

static int accepts_security(const link_t *l)
{
    return l && !l->disconnecting && !setup_expired(l, now_ms());
}

static void inquiry_answer(host_t *h, unsigned op, unsigned status)
{
    if (!inquiry_status_owned(h->inquiring != INQUIRY_IDLE || h->retired_statuses, op)) return;
    if (h->retired_statuses) {
        h->retired_statuses--;
        advance_search(h, SEARCH_STALE);
        return;
    }
    search_event event = !status ? SEARCH_ACCEPT : status == 0x0C ? SEARCH_BUSY : SEARCH_REFUSE;
    if (advance_search(h, event) == SEARCH_IGNORE) return;
    log_line("inquiry: controller answered (status=0x%02x)", status);
    if (h->inquiring == INQUIRY_BUSY || h->inquiring == RECHECK_BUSY)
        h->inq_started = now_ms();
}

static void cancel_answer(host_t *h, unsigned status)
{
    if (!h->cancel_pending || --h->cancel_pending) return;
    if (!status && (h->inquiring == CANCEL_PENDING || h->inquiring == CANCEL_RECHECK))
        h->retired_statuses++;
    advance_search(h, status ? SEARCH_CANCEL_FAIL : SEARCH_CANCEL_OK);
}

void on_event(host_t *h, const unsigned char *ev, int len)
{
    unsigned char p[32];
    link_t *l;
    int i;

    if (len < 2) return;
    if (g_tune.trace && ev[0] != 0x13) {
        if (h->hci.framed_events) log_hex("trace ev", 0, ev, len, hci_diag_event(ev, len));
        else event_summary("trace ev", ev, len);
    }
    if ((ev[0] == 0x02 || ev[0] == 0x22 || ev[0] == 0x2f) && !inquiry_valid(ev, len)) {
        h->bad_inquiry++;
        if (h->bad_inquiry <= 5 || (h->bad_inquiry & (h->bad_inquiry - 1)) == 0)
            log_line("inquiry: malformed result ignored (bytes %d, total %u)", len, h->bad_inquiry);
        return;
    }
    trace_linking(h, ev, len);
    switch (ev[0]) {
    case 0x01:  /* Inquiry Complete */
        if (len != 3 || ev[1] != 1) break;
        if (advance_search(h, SEARCH_COMPLETE) == SEARCH_IGNORE) break;
        log_line("inquiry: finished");
        /* Something is always in range (at home, a TV at least): a whole
         * round with nothing heard means the radio is busy elsewhere. The
         * page scan is looked at again at once instead of in a few seconds. */
        if (ev[2] == 0 && h->round_heard == 0 && now_ms() < h->pair_until) {
            log_line("inquiry: nothing at all heard in a whole round: radio busy, or nothing in range (page scan checked again)");
            h->ps_check_at = 0;
        }
        break;

    case 0x02:  /* Inquiry Result: addr, scan mode, 2 reserved, class, clock */
        h->round_heard++;
        for (i = 0; i < ev[2] && 3 + (i + 1) * 14 <= len; i++) {
            const unsigned char *r = ev + 3 + i * 14;
            unsigned char rec[14];
            memcpy(rec, r, 7);          /* to the RSSI layout on_found reads */
            rec[7] = 0;
            memcpy(rec + 8, r + 9, 5);
            rec[13] = 0;
            on_found(h, rec, NULL, 0);
        }
        break;

    case 0x22:  /* Inquiry Result with RSSI */
        h->round_heard++;
        for (i = 0; i < ev[2] && 3 + (i + 1) * 14 <= len; i++) on_found(h, ev + 3 + i * 14, NULL, 0);
        break;

    case 0x2F:  /* Extended Inquiry Result */
        h->round_heard++;
        if (len >= 17) {
            log_eir(h, ev + 3, ev + 17, len - 17);
            on_found(h, ev + 3, ev + 17, len - 17);
        }
        break;

    case 0x04:  /* Connection Request: addr, class, link type */
        if (len < 12 || ev[11] != 1) break;
        {
            db_rec *r = db_find(h, ev + 2);
            if (!r && !link_by_addr(h, ev + 2)) {
                /* Somebody that is not a paired pad is paging this controller:
                 * usually a DualSense reconnecting to the console, which uses
                 * this controller for that. It is the system's to answer, so it
                 * is left alone (turning it down left the DualSense blinking);
                 * only noted, once in a while. */
                static unsigned char last[6];
                static long last_at;
                if (memcmp(last, ev + 2, 6) != 0 || now_ms() - last_at > 30000) {
                    memcpy(last, ev + 2, 6);
                    last_at = now_ms();
                    log_line("incoming connection %s: not ours, left to the system", addr_str(ev + 2));
                }
                break;
            }
            if (!r || r->le) break;                                 /* not ours */
            l = link_by_addr(h, ev + 2);
            if (l) {
                /* The controller lets no one call over a link it still has:
                 * a paired pad calling while its link is open here means that
                 * link is gone and its end never reached us (some pads drop
                 * without a word, or the event went to the system). The old
                 * one is let go and the call taken; it would otherwise wait
                 * unanswered and the pad stay dead until switched off. */
                if (!l->connected || !l->ready || l->disconnecting) break;   /* still being set up: not this */
                log_line("pad %s: calling again while its old link was still open here: that link is gone, taking the call",
                         addr_str(ev + 2));
                link_free(h, l);
            }
        }
        l = link_new(h, ev + 2);
        memcpy(p, ev + 2, 6);
        if (!l) {
            p[6] = 0x0D;                /* limited resources */
            send_cmd(h, OP_REJECT_CONNECTION, p, 7);
            break;
        }
        l->cod = (uint32_t)ev[8] | (uint32_t)ev[9] << 8 | (uint32_t)ev[10] << 16;
        p[6] = 0x00;                    /* become central, as a host does */
        if (!send_cmd(h, OP_ACCEPT_CONNECTION, p, 7)) {
            log_line("pad %s: incoming attempt not accepted", addr_str(l->addr));
            link_free(h, l);
            break;
        }
        log_line("pad %s: reconnecting", addr_str(ev + 2));
        break;

    case 0x03:  /* Connection Complete: status, handle, addr, type, enc */
        if (len < 13 || !(l = link_by_addr(h, ev + 5)) || l->connected) break;
        if (ev[2] != 0) {
            log_line("pad %s: connection failed (status=0x%02x)", addr_str(l->addr), ev[2]);
            /* A pad found in this search that did not answer the page is not
             * given up on: it is called again, up to REPAGE_TRIES more times,
             * and the search is held open meanwhile. Found late and called
             * once, it would otherwise be lost for a whole new search. */
            if (ev[2] == 0x04 && l->pairing && !l->le && !l->retry_revision && h->repage_left > 0 &&
                memcmp(h->last_call, l->addr, 6) == 0) {
                long hold = now_ms() + T_REPAGE_WAIT + T_CONN_TIMEOUT + 5000;
                h->repage_left--;
                h->repage_at = now_ms() + T_REPAGE_WAIT;
                if (h->pair_until < hold) h->pair_until = hold;
                log_line("pad %s: no answer to the call; calling it again (%d more after this)",
                         addr_str(l->addr), h->repage_left);
            }
            link_free(h, l);
            break;
        }
        l->connected = 1;
        {
            db_rec *saved = db_find(h, l->addr);
            if (saved) saved->reconnect_until = 0;
        }
        l->handle = le16(ev + 3) & 0x0FFF;
        l->t_conn = now_ms();
        l->last_acl = l->t_conn;
        log_line("pad %s: connected", addr_str(l->addr));
        break;

    case 0x05: {  /* Disconnection Complete: status, handle, reason */
        if (len != 6 || ev[1] != 4 || !(l = link_by_handle(h, le16(ev + 3))) ||
            l->handle != le16(ev + 3)) break;
        long observed = now_ms();
        if (ev[2] || (l->disconnecting &&
            disconnect_outcome(observed, l->disconnect_until, ev[2]) != DROP_CONFIRMED)) {
            retire_local(h, l);
            break;
        }
        log_line("pad %s: disconnected (reason=0x%02x)", addr_str(l->addr), ev[5]);
        finish_link(h, l, DROP_CONFIRMED, observed);
        break;
    }

    case 0x06:  /* Authentication Complete: status, handle */
        if (len < 5 || !accepts_security(l = link_by_handle(h, le16(ev + 3)))) break;
        l->security_until = l->result_until = 0;
        l->ssp_stage = 0;
        if (ev[2] == 0) {
            l->auth_ok = 1;
            l->t_auth_ok = now_ms();
            break;
        }
        log_line("pad %s: authentication failed (status=0x%02x)", addr_str(l->addr), ev[2]);
        if (l->pin_zero) {
            /* "0000" refused: its next try gets our address, as Wii pads want. */
            memcpy(h->pin_addr, l->addr, 6);
            h->pin_addr_set = 1;
            log_line("pad %s: it refused the PIN 0000; next time this console's address", addr_str(l->addr));
        }
        if (!l->pairing) db_forget(h, l->addr);     /* the pad lost its key */
        link_disconnect(h, l, "authentication failed");
        break;

    case 0x08:  /* Encryption Change: status, handle, enabled */
        if (len < 6 || !accepts_security(l = link_by_handle(h, le16(ev + 3)))) break;
        l->security_until = l->result_until = 0;
        if (l->le) {
            le_on_encryption(h, l, ev[2], ev[5]);
            break;
        }
        if (ev[2] == 0 && ev[5]) {
            l->enc_on = 1;
            l->auth_ok = 1;             /* encryption implies it */
        }
        break;

    case 0x30:  /* Encryption Key Refresh Complete: status, handle */
        if (len < 5 || !accepts_security(l = link_by_handle(h, le16(ev + 3))) || !l->le) break;
        l->security_until = l->result_until = 0;
        le_on_encryption(h, l, ev[2], ev[2] == 0);
        break;

    case 0x3E:  /* LE Meta */
        if (len >= 3) le_on_meta(h, ev + 2, len - 2);
        break;

    case 0x0E:  /* Command Complete: credits, opcode, return parameters */
        if (len == 6 && ev[1] == 4) {
            unsigned op = le16(ev + 3);
            if (op == OP_INQUIRY_CANCEL) cancel_answer(h, ev[5]);
            if (ev[5]) inquiry_answer(h, op, ev[5]);
            if (op == OP_LE_SET_SCAN_ENABLE && h->scan_pending) {
                h->scan_pending--;
                if (!h->scan_pending && !ev[5] && h->scan_state == SCAN_DISABLING)
                    h->scan_state = SCAN_OFF;
            }
        }
        if (len >= 5 && le16(ev + 3) == OP_INQUIRY &&
            h->inquiring != INQUIRY_PENDING) break;
        if (len >= 5 && le16(ev + 3) == 0x1405) {
            if (len < 8 || ev[1] + 2 != len || !h->check_out ||
                le16(ev + 6) != h->check_handle ||
                !(l = link_by_handle(h, h->check_handle))) {
                log_line("link check: reply not usable");
            } else {
                int gone = radio_rssi_reply_gone(ev, len, h->check_out, h->check_handle);
                h->check_out = 0;
                l->check_unanswered = radio_link_unanswered_after(l->check_unanswered, ev[5]);
                if (gone) {
                    log_line("pad %s: link is gone (the chip no longer knows it)", addr_str(l->addr));
                    link_free(h, l);
                }
            }
        }
        if (len < 6) break;
        h->cc_op = le16(ev + 3);
        h->cc_len = len < (int)sizeof h->cc ? len : (int)sizeof h->cc;
        memcpy(h->cc, ev, (size_t)h->cc_len);
        break;

    case 0x0F:  /* Command Status: status, credits, opcode */
        /* No handle: veto reuse on ambiguous failure, never retire a slot by opcode. */
        if (len == 6 && ev[1] == 4 && ev[2] && le16(ev + 4) == OP_DISCONNECT &&
            !h->fresh.confirmed) h->fresh.due = 0;
        if (len >= 6 && le16(ev + 4) == 0x2025 && ev[2] != 0) h->le_pk_pending = 0;
        if (len == 6 && ev[1] == 4) {
            unsigned op = le16(ev + 4);
            if (op == OP_INQUIRY_CANCEL && ev[2]) cancel_answer(h, ev[2]);
            inquiry_answer(h, op, ev[2]);
        }
        if (len >= 6 && le16(ev + 4) == 0x200D) {     /* LE: its own handling */
            le_on_create_status(h, ev[2]);
            break;
        }
        if (len < 6 || ev[2] == 0) break;
        if (le16(ev + 4) == OP_CREATE_CONNECTION && ev[2] == 0x0B) report_existing_link(h);
        if (le16(ev + 4) == OP_CREATE_CONNECTION || le16(ev + 4) == 0x200D) {
            int want_le = le16(ev + 4) == 0x200D;
            for (i = 0; i < HOST_MAX_PADS; i++) {
                l = &h->links[i];
                if (l->used && !l->connected && l->le == want_le &&
                    (l->pairing || want_le)) {
                    if (!want_le && ev[2] == 0x0b && !l->retry_revision && h->turned_down < TURNDOWN_TRIES) {
                        /* Usually the pad itself is calling the console: it
                         * thinks it is still linked from an earlier session,
                         * and its call stays pending for the connection accept
                         * timeout (29 s), blocking ours. It is turned down
                         * and called at once. If no call was pending, the
                         * reply to the rejection says so, and it is a real
                         * link: then it is left alone, as before. */
                        unsigned char r[7];
                        long hold = now_ms() + T_TURNDOWN_WAIT + T_CONN_TIMEOUT + 5000;
                        memcpy(r, l->addr, 6);
                        r[6] = 0x0D;            /* limited resources: it may call again later */
                        if (!send_cmd(h, OP_REJECT_CONNECTION, r, 7)) break;
                        memcpy(h->reject_addr, l->addr, 6);
                        h->reject_pending = 1;
                        h->turned_down++;
                        h->repage_at = now_ms() + T_TURNDOWN_WAIT;
                        if (h->pair_until < hold) h->pair_until = hold;
                        log_line("pad %s: its own call to the console was pending (it thinks it is still linked): "
                                 "turned down, calling it again", addr_str(l->addr));
                    } else if (!want_le && ev[2] == 0x0b) {
                        memcpy(h->collision_addr, l->addr, 6);
                        h->collision_blocked = 1;
                    }
                    log_line("pad %s: connection refused (status=0x%02x)", addr_str(l->addr), ev[2]);
                    link_free(h, l);
                }
            }
        } else if (le16(ev + 4) == OP_REJECT_CONNECTION && h->reject_pending) {
            /* There was no call to turn down: a real link holds the pad. */
            h->reject_pending = 0;
            h->repage_at = 0;
            memcpy(h->collision_addr, h->reject_addr, 6);
            h->collision_blocked = 1;
            log_line("pad %s: no call of its own was pending; a link exists, left alone", addr_str(h->reject_addr));
        }
        /* Authentication Requested status carries no handle. Wait for
         * the per-link event or the original deadline, even on error. */
        break;

    case 0x13:  /* Number Of Completed Packets: (handle, count) pairs */
        for (i = 0; i < ev[2] && 3 + i * 4 + 4 <= len; i++) {
            int done = (int)le16(ev + 3 + i * 4 + 2);
            l = link_by_handle(h, le16(ev + 3 + i * 4));
            if (l) pool_done(pool_of(h, l), done);
        }
        break;

    case 0x16:  /* PIN Code Request: legacy pairing */
        if (len < 8 || !accepts_security(l = link_by_addr(h, ev + 2))) break;
        if (l->retry_revision) goto re_pair;
        if (!l->security_until) l->security_until = now_ms() + T_SETUP_TIMEOUT;
        memset(p, 0, sizeof p);
        memcpy(p, ev + 2, 6);
        if (pin_is_address(h, l)) {
            /* Nintendo's Wii pads paired with their Sync button take the
             * host's address as their PIN, its 6 bytes as sent (wiibrew). */
            p[6] = 6;
            memcpy(p + 7, h->bdaddr, 6);
            l->pin_zero = 0;
            log_line("pad %s: PIN requested; answering with this console's address (Wii pads)", addr_str(l->addr));
        } else {
            p[6] = 4;
            memcpy(p + 7, "0000", 4);
            l->pin_zero = 1;
        }
        send_cmd(h, OP_PIN_CODE_REPLY, p, 23);
        break;

    case 0x17:  /* Link Key Request */
        if (len < 8 || !accepts_security(l = link_by_addr(h, ev + 2)) || l->le) break;
        if (!l->security_until) l->security_until = now_ms() + T_SETUP_TIMEOUT;
        {
            const db_rec *r = classic_key(h, l);
            if (r) {
                memcpy(p, ev + 2, 6);
                memcpy(p + 6, r->key, 16);
                send_cmd(h, OP_LINK_KEY_REPLY, p, 22);
            } else {
                if (l->retry_revision) goto re_pair;
                if (!send_cmd(h, OP_LINK_KEY_NEG_REPLY, ev + 2, 6)) break;
                l = link_by_addr(h, ev + 2);
                if (l) { l->ssp_stage = 1; l->t_ssp = now_ms(); }
            }
        }
        break;

    case 0x18:  /* Link Key Notification: addr, key, type */
        if (len != 25 || ev[1] != 23 || !accepts_security(l = link_by_addr(h, ev + 2)) ||
            l->le || !l->connected) break;
        if (!l->security_until) l->security_until = now_ms() + T_SETUP_TIMEOUT;
        {
            db_rec *r = db_put(h, ev + 2);
            if (r->le) break;
            memcpy(r->key, ev + 8, 16);
            r->type = ev[24];
            r->classic_revision = l->notified_revision = ++h->next_revision;
            db_save(h);
        }
        log_line("pad %s: paired, key stored", addr_str(ev + 2));
        break;

    case 0x31:  /* IO Capability Request */
        if (len < 8 || !accepts_security(l = link_by_addr(h, ev + 2))) break;
        if (l->retry_revision) goto re_pair;
        if (!l->security_until) l->security_until = now_ms() + T_SETUP_TIMEOUT;
        if (!send_io_cap_reply(h, ev + 2)) break;
        l->ssp_stage = 2;
        l->t_ssp = now_ms();
        break;

    case 0x33:  /* User Confirmation Request */
        if (len < 8 || !accepts_security(l = link_by_addr(h, ev + 2))) break;
        if (l->retry_revision) goto re_pair;
        if (!l->security_until) l->security_until = now_ms() + T_SETUP_TIMEOUT;
        if (!send_cmd(h, OP_USER_CONFIRM_REPLY, ev + 2, 6)) break;
        l->ssp_stage = 3;
        break;

    re_pair:
        /* The saved key was explicitly refused. Make Pair available now. */
        h->pair_until = now_ms();
        h->defer_at = 0;
        link_disconnect(h, l, "fresh link needs new pairing; press Pair again");
        break;

    default:
        break;
    }
}

/* ---- per-link state machine ---------------------------------------------- */

/* Advances one link from whatever has happened so far. Each step waits
 * first for the pad to take it, then takes it itself, so it works for pads
 * that drive their own reconnection and for those that wait to be asked. */
void link_step(host_t *h, link_t *l, long now)
{
    unsigned char p[3];
    auth_action auth;

    if (l->disconnecting) {
        if (disconnect_outcome(now, l->disconnect_until, -1) == DROP_LOCAL)
            retire_local(h, l);
        return;
    }
    auth = link_auth(l, now);
    if (l->connected && auth == AUTH_EXPIRED) {
        link_disconnect(h, l, "setup did not finish");
        return;
    }
    if (l->le) {
        le_step(h, l, now);
        return;
    }
    if (!l->connected) {
        if (now - l->t_create > T_CONN_TIMEOUT) link_disconnect(h, l, "no connection");
        return;
    }
    /* A pairing event lost on the way (taken by the system's driver, which
     * reads the same pipe) would leave the pairing waiting for the whole
     * setup time. The answer to the step that did not come is given anyway:
     * if the controller never asked, it ignores it. */
    if (l->ssp_stage && l->ssp_stage < 3 && !l->auth_ok && now - l->t_ssp > T_SSP_STALL) {
        if (l->ssp_stage == 1) {
            log_line("pad %s: no capability request after the key was refused; answering it anyway", addr_str(l->addr));
            if (!send_io_cap_reply(h, l->addr)) return;
            l->ssp_stage = 2;
        } else {
            log_line("pad %s: no confirmation request after our capabilities; confirming anyway", addr_str(l->addr));
            if (!send_cmd(h, OP_USER_CONFIRM_REPLY, l->addr, 6)) return;
            l->ssp_stage = 3;
        }
        l->t_ssp = now;
    }
    /* Authentication and encryption. */
    if (!l->auth_ok) {
        if (auth == AUTH_SEND) {
            put16(p, l->handle);
            switch (submit_cmd(h, OP_AUTH_REQUESTED, p, 2, NULL)) {
            case SUBMITTED: l->auth_sent = 1; break;
            case UNCERTAIN: l->auth_retry_at = -1; break;
            case NOT_SENT:
                l->auth_retry_at = l->auth_retry_at ? -1 : now_ms() + T_SELF_AUTH;
                break;
            }
        }
        return;
    }
    if (!l->enc_on) {
        if (!l->enc_sent && now - l->t_auth_ok >= (l->pairing ? 0 : T_SELF_ENCRYPT)) {
            put16(p, l->handle);
            p[2] = 1;
            if (send_cmd(h, OP_SET_ENCRYPTION, p, 3)) l->enc_sent = 1;
        }
        return;
    }
    if (!l->t_secure) {
        l->t_secure = now;
        log_line("pad %s: link encrypted", addr_str(l->addr));
    }

    /* Which pad is it: the store, the pad's Device ID record, and for pads
     * with no profile, the pad's own HID descriptor. */
    if (!l->ids_known && !l->sdp_query) {
        db_rec *r = db_find(h, l->addr);
        if (r && (r->vid || r->pid)) {
            l->vid = r->vid;
            l->pid = r->pid;
            l->ids_known = 1;
        } else {
            sdp_start(l, SDP_Q_IDS);
        }
    }
    if (l->ids_known && !l->prof && !l->sdp_query) {
        l->prof = profile_find(l->vid, l->pid);
        if (l->prof && l->prof->setup) l->prof->setup(l->pctx.bytes, l->vid, l->pid);
        if (!l->prof) {
            log_line("pad %s: %04x:%04x has no profile, reading its HID descriptor",
                     addr_str(l->addr), l->vid, l->pid);
            sdp_start(l, SDP_Q_DESC);
        }
    }
    if (l->sdp_query) {
        sdp_step(h, l, now);
        return;
    }
    if (l->disconnecting || !l->prof) return;
    if (l->sdp.st == CH_OPEN) chan_close(h, l, &l->sdp);

    /* HID channels: control, then interrupt. */
    chan_tick(h, l, &l->ctrl, now);
    chan_tick(h, l, &l->intr, now);
    if (l->ctrl.st == CH_CLOSED && now - l->t_secure >= T_SELF_CHANNELS)
        chan_connect(h, l, &l->ctrl);
    if (l->ctrl.st == CH_OPEN && l->intr.st == CH_CLOSED &&
        now - l->ctrl.t_state >= T_INTR_AFTER)
        chan_connect(h, l, &l->intr);

    if (!l->ready) {
        if (l->ctrl.st == CH_OPEN && l->intr.st == CH_OPEN) link_ready(h, l);
        return;
    }

    init_tick(h, l, now);
    if (l->prof->rumble_refresh_ms && (l->out.strong || l->out.weak) &&
        now - l->t_out >= l->prof->rumble_refresh_ms)
        send_output(h, l);
}

/* ---- pumping ---------------------------------------------------------------- */

/* Idle can observe Stop even when a successful reply is already queued.
 * Check again for each packet: a signal can arrive during the drain. */
int host_dispatch(host_t *h, dispatch_kind kind, const unsigned char *buf, int len)
{
    switch (kind) {
    case DISPATCH_IDLE:
        if (h->ev.idle) h->ev.idle(h->ev.ud);
        return host_running(h);
    case DISPATCH_EVENT:
        if (!host_running(h)) return 0;
        on_event(h, buf, len);
        return 1;
    case DISPATCH_ACL:
        if (!host_running(h)) return 0;
        on_acl(h, buf, len);
        return 1;
    }
    return 0;
}

static int pump(host_t *h, int timeout_ms)
{
    unsigned char buf[HCI_PKT_MAX];
    int n;

    apply_read_plan(h);
    if (!host_running(h)) return 0;
    if (h->hci.ops->pump(h->hci.ctx, timeout_ms) < 0) h->dead = 1;
    if (!host_running(h)) return 0;
    if (!host_dispatch(h, DISPATCH_IDLE, NULL, 0)) return 0;
    while ((n = h->hci.ops->next_event(h->hci.ctx, buf, (int)sizeof buf)) > 0) {
        if (!host_dispatch(h, DISPATCH_EVENT, buf, n)) return 0;
    }
    while ((n = h->hci.ops->next_acl(h->hci.ctx, buf, (int)sizeof buf)) > 0) {
        if (!host_dispatch(h, DISPATCH_ACL, buf, n)) return 0;
    }
    apply_read_plan(h);
    return host_running(h);
}

static void start_inquiry(host_t *h)
{
    /* General inquiry, ~10 s, unlimited responses. */
    unsigned char inq[5] = { 0x33, 0x8B, 0x9E, 0x08, 0x00 };

    inq[3] = (unsigned char)g_tune.inq_len;

    if (send_cmd(h, OP_INQUIRY, inq, 5)) {
        h->round_heard = 0;
        log_line("inquiry: started");
    } else {
        static int fails;
        if (fails++ < 5) log_line("inquiry: the command could not be sent");
    }
}

/* The system can leave the controller listening for calls nearly all the
 * time: page scan of 334 slots every 668, interlaced (two windows back to
 * back), so the radio has almost no time left for anything else. Then a
 * search hears almost nothing and a call to a pad gets no answer. In the logs
 * of 46 runs (every version, 0.5.25 to 0.6.15): 0.34 devices heard per search
 * round and 16 calls with no answer in that mode, against 0.98 and none with
 * the system's other value (18 slots every 2160). What decided a good or a bad
 * run was this, not the version. While pairing, it is set to a light value
 * (18 slots every 1.28 s, the most the specification allows for R1, so a
 * DualSense still reconnects at once), and the system's value is put back
 * when pairing ends. */
/* The heavy page scan was seen on the MediaTek chip. On a Marvell/NXP one
 * the system's setting is left alone, as programs that work on it do. */
static int chip_is_marvell(const host_t *h)
{
    return h->hci.ops->chip_vendor && h->hci.ops->chip_vendor(h->hci.ctx) == 0x1286;
}

static void page_scan_for_pairing(host_t *h)
{
    unsigned char light[4];
    unsigned iv, win;

    if (!g_tune.ps_light || chip_is_marvell(h)) return;
    light[0] = (unsigned char)g_tune.ps_iv;
    light[1] = (unsigned char)(g_tune.ps_iv >> 8);
    light[2] = (unsigned char)g_tune.ps_win;
    light[3] = (unsigned char)(g_tune.ps_win >> 8);
    if (!hci_sync(h, OP_READ_PAGE_SCAN_ACT, NULL, 0) || h->cc_len < 10) return;
    iv = le16(h->cc + 6);
    win = le16(h->cc + 8);
    if (win * 8 <= iv) return;          /* light already: the radio is free enough */
    if (iv == g_tune.ps_iv && win == g_tune.ps_win) return;
    if (!h->ps_saved) {
        h->ps_saved = 1;
        h->ps_orig_iv = iv;
        h->ps_orig_win = win;
    }
    if (!hci_sync(h, OP_WRITE_PAGE_SCAN_ACT, light, 4)) return;
    h->ps_restore_tries = 0;
    h->ps_restore_at = 0;
    h->ps_set_iv = g_tune.ps_iv;
    h->ps_set_win = g_tune.ps_win;
    h->ps_lightened++;
    if (h->ps_lightened <= 5 || (h->ps_lightened & (h->ps_lightened - 1)) == 0)
        log_line("radio: page scan lightened to %u of %u while pairing (%d)",
                 g_tune.ps_win, g_tune.ps_iv, h->ps_lightened);
}

/* Puts back the system's page scan, unless the system changed it meanwhile. */
static void page_scan_restore(host_t *h)
{
    unsigned char p[4];

    if (!h->ps_saved || now_ms() < h->ps_restore_at) return;
    /* Kept as pending until done: a reply lost on the way is tried again. */
    if (!hci_sync(h, OP_READ_PAGE_SCAN_ACT, NULL, 0) || h->cc_len < 10) {
        if (++h->ps_restore_tries >= 5) {
            log_line("radio: the system's page scan could not be read back; left as is");
            h->ps_saved = 0;
        }
        h->ps_restore_at = now_ms() + T_PS_CHECK;
        return;
    }
    if (le16(h->cc + 6) != h->ps_set_iv || le16(h->cc + 8) != h->ps_set_win) {
        log_line("radio: page scan changed by the system meanwhile, left as is");
        h->ps_saved = 0;
        return;
    }
    p[0] = (unsigned char)h->ps_orig_iv;
    p[1] = (unsigned char)(h->ps_orig_iv >> 8);
    p[2] = (unsigned char)h->ps_orig_win;
    p[3] = (unsigned char)(h->ps_orig_win >> 8);
    if (hci_sync(h, OP_WRITE_PAGE_SCAN_ACT, p, 4)) {
        log_line("radio: the system's page scan put back");
        h->ps_saved = 0;
    } else if (++h->ps_restore_tries >= 5) {
        log_line("radio: the system's page scan could not be put back; left light");
        h->ps_saved = 0;
    } else {
        h->ps_restore_at = now_ms() + T_PS_CHECK;
    }
}

/* Pairing in progress: a search window open, a call to repeat, or a pad
 * being linked. */
static int pairing_busy(const host_t *h, long now)
{
    int i;

    if (now < h->pair_until || h->repage_at || h->defer_at) return 1;
    for (i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used && h->links[i].pairing && !h->links[i].ready) return 1;
    return 0;
}

int host_radio_busy(const host_t *h)
{
    int i;

    if (pairing_busy(h, now_ms()) || h->pair_pending_s) return 1;
    for (i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used) return 1;
    return 0;
}

/* The radio is kept light while pairing and while pads of ours are connected:
 * with the system's heavy page scan, a connected pad gets few slots left and
 * lags (console, 9 Oct: the DS4 lagged badly until the page scan was made
 * light again, then went fine). */
static int radio_wanted(const host_t *h, long now)
{
    int i;

    if (pairing_busy(h, now)) return 1;
    for (i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used && h->links[i].ready) return 1;
    return 0;
}

/* Our event reads are stopped while the events are left to the system: a
 * command now would get no reply. */
static int yielding(const host_t *h, long now)
{
    return h->pause_started || (h->yield_at && now - h->yield_at < T_YIELD);
}

void check_link(host_t *h, link_t *l, long now)
{
    unsigned char p[2];
    check_state state = { l->last_check, l->check_failures };
    put16(p, l->handle);
    h->check_out = 1;
    h->check_handle = l->handle;
    h->check_at = now;
    h->check_out = send_cmd(h, 0x1405, p, 2);
    state = check_admission(state, now, h->check_out);
    l->last_check = state.last_check;
    l->check_failures = state.failures;
    if (state.failures >= RADIO_LINK_CHECK_TRIES) retire_local(h, l);
}

static int has_pad(const host_t *h)
{
    for (int i = 0; i < HOST_MAX_PADS; i++)
        if (host_connected(h, i)) return 1;
    return 0;
}

int host_pausing(const host_t *h)
{
    return h && (h->inquiring == SEARCH_DRAIN || h->inquiring == SEARCH_PAUSED);
}

pause_status host_pause_status(const host_t *h, long now)
{
    if (!h || h->opening || h->closing || h->dead || !has_pad(h)) return PAUSE_NO_PAD;
    if ((h->ev.pair_request && *h->ev.pair_request) || h->pair_pending_s ||
        pairing_busy(h, now) || h->fresh.due ||
        (!host_pausing(h) && search_decide(h->inquiring, SEARCH_PAUSE).action == SEARCH_DENY) ||
        h->cancel_pending || h->le_scanning || h->scan_state != SCAN_OFF || h->scan_pending)
        return PAUSE_SEARCH;
    if (h->reply_waits || (h->hci.rx && !usb_rx_can_pause(h->hci.rx))) return PAUSE_RECEIVING;
    for (int i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used && (h->links[i].rx_need || h->links[i].rx_len))
            return PAUSE_RECEIVING;
    return PAUSE_AVAILABLE;
}

int host_request_pause(host_t *h)
{
    /* The web server also runs inside synchronous waits. Only latch here. */
    if (host_pausing(h) || host_pause_status(h, now_ms()) != PAUSE_AVAILABLE) return 0;
    return advance_search(h, SEARCH_PAUSE) == SEARCH_CHANGE;
}

/* Move absolute host clocks together. Zero means unset, -1 means exhausted. */
static void shift_timers(long delta, long **timers, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (*timers[i] > 0) *timers[i] += delta;
}

void pause_transition(host_t *h, pause_action action, long now)
{
    if (action == PAUSE_BEGIN) {
        if (advance_search(h, SEARCH_QUIET) != SEARCH_CHANGE) return;
        h->pause_started = now;
        h->pause_until = now + 60000;
        for (int i = 0; i < HOST_MAX_PADS; i++) {
            link_t *l = &h->links[i];
            if (!l->used) continue;
            /* A resumed ACL continuation must not complete an old L2CAP frame. */
            l->rx_len = l->rx_need = 0;
            pad_state_reset(&l->st);
            if (l->announced && h->ev.on_state) h->ev.on_state(h->ev.ud, i, &l->st);
        }
        return;
    }
    if (action != PAUSE_END || advance_search(h, SEARCH_RESUME) != SEARCH_CHANGE) return;
    long delta = now - h->pause_started;
    long *host[] = { &h->pair_until, &h->search_started, &h->inq_started, &h->defer_at,
        &h->repage_at, &h->fresh.due, &h->fresh.expires, &h->check_at, &h->t_scan,
        &h->le_rest_until, &h->ps_check_at, &h->ps_restore_at, &h->local_key_until,
        &h->purge_at, &h->pair_wait_until };
    shift_timers(delta, host, sizeof host / sizeof *host);
    for (int i = 0; i < h->ndb; i++)
        if (h->db[i].reconnect_until) h->db[i].reconnect_until += delta;
    for (int i = 0; i < HOST_MAX_PADS; i++) {
        link_t *l = &h->links[i];
        if (!l->used) continue;
        long *link[] = { &l->t_create, &l->t_conn, &l->last_acl, &l->last_check,
            &l->security_until, &l->result_until, &l->disconnect_until, &l->auth_retry_at,
            &l->t_ssp, &l->t_auth_ok, &l->t_secure, &l->t_sdp, &l->t_out, &l->t_init,
            &l->le_s.retry_at, &l->le_s.t_smp, &l->le_s.t_enc, &l->le_s.t_req,
            &l->sdp.t_state, &l->sdp.t_cfg, &l->sdp.retry_at, &l->ctrl.t_state,
            &l->ctrl.t_cfg, &l->ctrl.retry_at, &l->intr.t_state, &l->intr.t_cfg, &l->intr.retry_at };
        shift_timers(delta, link, sizeof link / sizeof *link);
    }
    h->pause_started = h->pause_until = 0;
    log_line("DualSense pause: ended");
}

void host_poll(host_t *h, int timeout_ms)
{
    long now;
    int i, linking = 0;

    if (!h) return;                     /* no Bluetooth: nothing to do */
    if (host_pausing(h)) {
        if (!host_running(h)) return;
        now = now_ms();
        pause_action action = radio_pause_decide(1, host_pause_status(h, now) == PAUSE_AVAILABLE,
                                                 h->pause_started, h->pause_until, now);
        if (action == PAUSE_BEGIN) {
            /* STOP may reap another fragment. Never start the pause or
             * neutralize the pad until both endpoints are safely idle. */
            if (!h->pause_drain) h->pause_drain = now;
            int ready = apply_read_plan(h);
            if (!host_running(h)) return;
            now = now_ms();
            if (host_pause_status(h, now) != PAUSE_AVAILABLE) action = PAUSE_IDLE;
            else if (!ready && now - h->pause_drain >= 2000) {
                log_line("DualSense pause: USB cancellation not confirmed");
                h->dead = 1;
                action = PAUSE_IDLE;
            } else if (!ready) {
                action = PAUSE_WAIT;
            } else {
                log_line("DualSense pause: started (60 s)");
            }
        }
        if (action != PAUSE_WAIT) h->pause_drain = 0;
        if (action == PAUSE_IDLE) advance_search(h, SEARCH_VETO);
        pause_transition(h, action, now);
        if (host_pausing(h)) {
            if (timeout_ms > 0) usleep(1000 * timeout_ms);
            return;
        }
    }

    if (!pump(h, timeout_ms)) {
        h->fresh.due = 0;
        return;
    }
    now = now_ms();
    /* First of all, so that what follows sees any event its replies brought. */
    if (!h->dead && !yielding(h, now)) {
        if (radio_wanted(h, now)) {
            if (now >= h->ps_check_at) {
                h->ps_check_at = now + (pairing_busy(h, now) ? T_PS_CHECK : T_PS_CHECK_IDLE);
                page_scan_for_pairing(h);
            }
        } else {
            h->ps_check_at = 0;
            if (h->ps_saved) page_scan_restore(h);
        }
        if (!host_running(h)) return;
        now = now_ms();
        if (h->check_out && now - h->check_at >= 2000) {
            link_t *l = link_by_handle(h, h->check_handle);
            if (l) l->check_unanswered++;
            h->check_out = 0;
        }
        for (i = 0; !h->check_out && i < HOST_MAX_PADS; i++) {
            link_t *l = &h->links[i];
            radio_link_action action;

            if (!l->used || !l->connected || l->disconnecting) continue;
            action = radio_link_check(now, l->last_acl, l->last_check, l->check_unanswered);
            if (action == RADIO_LINK_NOTHING) continue;
            if (action == RADIO_LINK_GIVE_UP) {
                log_line("pad %s: the chip gave no answer about this link, letting it go", addr_str(l->addr));
                link_disconnect(h, l, "link checks unanswered");
                link_free(h, l);
            } else {
                check_link(h, l, now);
            }
            break;
        }
    }
    for (i = 0; i < HOST_MAX_PADS; i++) {
        link_t *l = &h->links[i];
        if (!l->used) continue;
        long current = now_ms();
        /* Preserve normal poll timing but never step past a deadline. */
        link_step(h, l, l->disconnecting || setup_expired(l, current) ? current : now);
        if (l->used && l->pairing && !l->ready && !l->le) linking = 1;
    }
    le_poll(h, now);

    /* Keep searching through the pairing window, one pad at a time. */
    /* The end-of-inquiry event can be lost on the way (another reader of the
     * chip's events takes a piece of it): an inquiry lasts about 10 s, so one
     * that has gone on for 14 s is over, and the search must carry on. */
    if (now - h->inq_started > (long)g_tune.inq_len * 1280 + 4000)
        end_inquiry(h);
    if (h->defer_at && now >= h->pair_until) {
        log_line("inquiry: pending candidate expired with the search window");
        h->defer_at = 0;
    } else if (h->defer_at && !linking &&
               (now >= h->pair_until - 1000 || now - h->defer_at >= T_EIR_WAIT)) {
        unsigned char rec[14];
        memcpy(rec, h->defer_rec, sizeof rec);
        h->defer_at = 0;
        log_line("found gamepad %s; no complete answer came in time, calling it anyway (%ld ms of search)",
                 addr_str(rec), now - h->search_started);
        pair_with(h, prepare_pair(h, rec));
        /* pair_with may allocate a link: do not start another inquiry in
         * this same poll with the stale value of linking. */
        for (i = 0; i < HOST_MAX_PADS; i++)
            if (h->links[i].used && h->links[i].pairing && !h->links[i].ready &&
                !h->links[i].le) linking = 1;
    }
    if ((h->fresh.due && (now >= h->fresh.due || now >= h->fresh.expires)) ||
        (h->repage_at && now >= h->repage_at)) {
        pair_with(h, take_repage(h, now_ms()));
        for (i = 0; i < HOST_MAX_PADS; i++)
            if (h->links[i].used && h->links[i].pairing && !h->links[i].ready &&
                !h->links[i].le) linking = 1;
    }
    if (h->pair_pending_s && now >= h->pair_wait_until) {
        int s = h->pair_pending_s;
        h->pair_pending_s = 0;
        log_line("pairing: the pause for the system is over");
        host_pair(h, s);
    }
    if (now >= h->pair_until) {
        end_inquiry(h);
    } else if (!linking && !h->repage_at && !h->fresh.due) {
        if (search_decide(inquiry_origin(h, now), SEARCH_TICK).action == SEARCH_SEND)
            start_inquiry(h);
    }
    apply_read_plan(h);
}

int host_pair(host_t *h, int seconds)
{
    long now = now_ms();

    if (!host_running(h) || advance_search(h, SEARCH_PAIR) != SEARCH_ARM) return 0;
    /* A fresh request or cancellation must not inherit an old candidate. */
    h->search++;
    h->fresh = (fresh_retry){0};
    h->defer_at = 0;
    h->collision_blocked = 0;
    h->turned_down = 0;
    h->fresh_left = FRESH_LINK_TRIES;
    h->reject_pending = 0;
    if (seconds <= 0) {
        h->repage_at = 0;
        h->repage_left = 0;
        h->pair_pending_s = 0;
        h->pair_until = now;
        apply_read_plan(h);
        return 1;
    }

    /* During a pause for the system (see yield) our event reads are stopped:
     * a search now would hear nothing until it ends and lose that part of
     * its window. It waits, and then gets its whole window. */
    if (yielding(h, now)) {
        h->pair_pending_s = seconds;
        h->pair_wait_until = h->yield_at + T_YIELD;
        log_line("pairing: waits %ld s for the pause for the system to end, then searches for %d s",
                 (h->pair_wait_until - now + 999) / 1000, seconds);
        return 1;
    }
    h->pair_pending_s = 0;
    h->pair_until = now + (long)seconds * 1000;
    h->search_started = now;
    log_line("pairing: searching for %d s", seconds);
    apply_read_plan(h);
    return 1;
}

int host_pair_wait_left(const host_t *h)
{
    long left;

    if (!h->pair_pending_s) return 0;
    left = h->pair_wait_until - now_ms();
    return left > 0 ? (int)((left + 999) / 1000) : 1;
}

int host_set_output(host_t *h, int slot, const pad_output *out)
{
    link_t *l;

    if (slot < 0 || slot >= HOST_MAX_PADS) return 0;
    l = &h->links[slot];
    if (!l->used || !l->ready || l->disconnecting) return 0;
    l->out = *out;
    return send_output(h, l);
}

int host_connected(const host_t *h, int slot)
{
    return slot >= 0 && slot < HOST_MAX_PADS && h->links[slot].used &&
           h->links[slot].ready && !h->links[slot].disconnecting;
}

int host_paired_count(const host_t *h) { return h->ndb; }

int host_transport_lost(const host_t *h) { return h->dead; }

/* Seconds left of the pause for the system (a call that was not ours,
 * usually the DualSense coming back), 0 if none. */
int host_pause_left(const host_t *h)
{
    long left;

    if (h->pause_until) {
        left = h->pause_until - now_ms();
        return left > 0 ? (int)((left + 999) / 1000) : 0;
    }
    if (host_pausing(h)) return 0;
    if (!yielding(h, now_ms())) return 0;
    left = T_YIELD - (now_ms() - h->yield_at);
    return left > 0 ? (int)((left + 999) / 1000) : 0;
}

int host_pairing_left(const host_t *h)
{
    long left = h->pair_until - (h->pause_started ? h->pause_started : now_ms());
    return left > 0 ? (int)((left + 999) / 1000) : 0;
}

/* The address a link's pad is stored under: its identity, for LE pads
 * behind private addresses. */
static const unsigned char *link_identity(const link_t *l)
{
    static const unsigned char zero[6];
    if (l->le && memcmp(l->le_s.id_addr, zero, 6) != 0) return l->le_s.id_addr;
    return l->addr;
}

int host_paired_get(const host_t *h, int i, host_paired_info *out)
{
    const db_rec *d;
    int k;

    if (i < 0 || i >= h->ndb) return 0;
    d = &h->db[i];
    memset(out, 0, sizeof *out);
    memcpy(out->addr, d->addr, 6);
    out->vid = d->vid;
    out->pid = d->pid;
    out->le = d->le;
    for (k = 0; k < HOST_MAX_PADS; k++) {
        const link_t *l = &h->links[k];
        if (host_connected(h, k) && memcmp(link_identity(l), d->addr, 6) == 0) out->connected = 1;
    }
    return 1;
}

int host_pad_get(const host_t *h, int slot, pad_info *info, pad_state *st)
{
    const link_t *l;

    if (slot < 0 || slot >= HOST_MAX_PADS) return 0;
    l = &h->links[slot];
    if (!host_connected(h, slot)) return 0;
    memset(info, 0, sizeof *info);
    info->vid = l->vid;
    info->pid = l->pid;
    info->profile = l->prof ? l->prof->name : "";
    memcpy(info->addr, link_identity(l), 6);
    *st = l->st;
    return 1;
}

int host_forget(host_t *h, const unsigned char addr[6])
{
    int k;

    if (!db_find(h, addr)) return 0;
    for (k = 0; k < HOST_MAX_PADS; k++) {
        link_t *l = &h->links[k];
        if (l->used && memcmp(link_identity(l), addr, 6) == 0) {
            send_unplug(h, l);
            link_disconnect(h, l, "forgotten from the web page");
        }
    }
    db_forget(h, addr);
    log_line("pad %s: forgotten", addr_str(addr));
    return 1;
}

/* Forgets every paired pad: each session starts clean. Connected pads are
 * left alone (none are expected right after opening). */
int host_forget_all(host_t *h)
{
    int n = h->ndb;

    if (!n) return 0;
    h->fresh.due = 0;
    h->ndb = 0;
    memset(h->db, 0, sizeof h->db);
    db_save(h);
    log_line("store: %d paired pad(s) forgotten, the session starts clean", n);
    return n;
}

/* ---- controller setup ----------------------------------------------------- */

/* Sends a command and waits for its Command Complete. The reply can go to
 * the system's driver, so the command is sent again; those used here are
 * safe to repeat. */
int hci_sync(host_t *h, unsigned op, const void *p, int plen)
{
    int attempt, ok = 0;
    long enclosing = h->reply_until;

    if (!host_running(h) || h->dead || h->closing || yielding(h, now_ms())) return 0;
    h->reply_waits++;
    for (attempt = 1; attempt <= 3; attempt++) {
        long deadline = radio_event_deadline(RADIO_WINDOW_SYNC, now_ms(), attempt);

        h->reply_until = deadline > enclosing ? deadline : enclosing;
        h->cc_op = 0;
        if (!send_cmd(h, op, p, plen)) goto done;
        while (h->cc_op != op && now_ms() < deadline)
            if (!pump(h, 20)) goto done;
        if (!host_running(h)) goto done;
        if (h->cc_op == op) {
            ok = h->cc_len > 5 && h->cc[5] == 0;
            if (!ok && h->cc_len > 5) log_line("command %#06x: status=0x%02x", op, h->cc[5]);
            goto done;
        }
    }
    log_line("command %#06x: no reply", op);
    if (!h->diag_done && h->hci.ops->diag) {
        h->diag_done = 1;
        h->hci.ops->diag(h->hci.ctx);
    }
done:
    h->reply_until = enclosing;
    h->reply_waits--;
    apply_read_plan(h);
    return ok;
}

/* Prepares the controller, changing as little of it as it can. The
 * controller is shared with the system's driver, so:
 *   - no reset, no name, no class of device, no inquiry mode;
 *   - the event mask: needed, as Secure Simple Pairing events (IO
 *     capability, user confirmation) are off in the default mask. There is
 *     no command to read it back, so it is left as set;
 *   - Simple Pairing mode: only written if off. It cannot be turned off
 *     again once on, by specification;
 *   - page scan: needed for paired pads to reconnect by themselves. The
 *     value found is kept and put back on close, unless someone else has
 *     changed it meanwhile. */
static int setup(host_t *h)
{
    /* Connection Request (bit 3) is left out. WhateverPad never waits for calls:
     * every pad of a session is called by WhateverPad. And a call that reached
     * WhateverPad never reached the system: a DualSense switched off and on again
     * calls the console, WhateverPad took the call and nobody answered it, and the
     * DualSense stayed blinking blue (the pause for the system did not help:
     * the logs show the call waiting for WhateverPad's reads at the end of every
     * pause, 15 times in a row). */
    unsigned char mask[8] = { 0xF7, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x3F };
    static const unsigned char one[1] = { 1 };
    unsigned char scan[1];

    h->scan_orig = h->scan_set = -1;
    if (!hci_sync(h, OP_READ_BUFFER_SIZE, NULL, 0) || h->cc_len < 13) return 0;
    h->acl_mtu = le16(h->cc + 6);
    h->br.credits = h->br.max = (int)le16(h->cc + 9);
    log_line("controller: ACL buffer size read");

    if (!g_tune.mask_conn) mask[0] = 0xFF;
    if (!hci_sync(h, OP_SET_EVENT_MASK, mask, 8)) return 0;
    h->mask_set = 1;
    if (g_tune.mask_conn)
        log_line("controller: calls to the console left to the system (event mask without Connection Request)");
    if (!hci_sync(h, OP_READ_SSP_MODE, NULL, 0) || h->cc_len < 7 || h->cc[6] != 1) {
        if (!host_running(h)) return 0;
        if (!hci_sync(h, OP_WRITE_SSP_MODE, one, 1)) return 0;
        log_line("controller: Simple Pairing turned on");
    }
    if (!hci_sync(h, OP_READ_SCAN_ENABLE, NULL, 0) || h->cc_len < 7) return 0;
    h->scan_orig = h->cc[6];
    if (!(h->scan_orig & 0x02)) {
        scan[0] = (unsigned char)(h->scan_orig | 0x02);
        if (!hci_sync(h, OP_WRITE_SCAN_ENABLE, scan, 1)) return 0;
        h->scan_set = scan[0];
        log_line("controller: page scan turned on");
    }

    if (hci_sync(h, OP_READ_BD_ADDR, NULL, 0) && h->cc_len >= 12) memcpy(h->bdaddr, h->cc + 6, 6);
    if (!host_running(h)) return 0;
    le_setup(h);
    return host_running(h);
}

host_t *host_open(hci_t hci, const char *db_path, const host_events *ev)
{
    host_t *h = calloc(1, sizeof *h);

    if (!h) {
        hci.ops->close(hci.ctx);
        return NULL;
    }
    h->hci = hci;
    if (ev) h->ev = *ev;
    snprintf(h->db_path, sizeof h->db_path, "%s", db_path);
    {
        const char *slash = strrchr(db_path, '/');
        int dir = slash ? (int)(slash - db_path) : 1;
        snprintf(h->map_dir, sizeof h->map_dir, "%.*s/maps", dir, slash ? db_path : ".");
    }
    {
        const char *slash = strrchr(db_path, '/');
        int dir = slash ? (int)(slash - db_path) : 1;
        snprintf(h->ban_path, sizeof h->ban_path, "%.*s/ban.txt", dir, slash ? db_path : ".");
    }
    db_load(h);
    ban_load(h);
    h->opening = 1;
    if (!host_running(h) || !setup(h)) {
        if (!host_running(h)) host_close(h);
        else {
            hci.ops->close(hci.ctx);
            free(h);
        }
        return NULL;
    }
    /* An earlier run that was cut off may have left a search going on the
     * chip, which then refuses ours ("command disallowed") for a while. Ending
     * a search that is not running is harmless. */
    send_cmd(h, OP_INQUIRY_CANCEL, NULL, 0);
    h->opening = 0;
    apply_read_plan(h);
    if (!host_running(h)) {
        host_close(h);
        return NULL;
    }
    return h;
}

int host_goodbye(const host_t *h, radio_cmd *cmds)
{
    radio_goodbye_in in = { 0 };
    int i;

    in.dead = h->dead || h->pause_started;
    for (i = 0; i < HOST_MAX_PADS; i++) {
        if (h->links[i].used && h->links[i].connected && !h->links[i].disconnecting)
            in.handles[in.nhandles++] = h->links[i].handle;
    }
    in.inquiring = owns_inquiry(h);
    in.le_scanning = h->le_scanning;
    in.le_create_pending = le_create_pending(h);
    in.ps_saved = h->ps_saved;
    in.ps_orig_iv = h->ps_orig_iv;
    in.ps_orig_win = h->ps_orig_win;
    in.mask_conn = h->mask_set && g_tune.mask_conn;
    return radio_goodbye(&in, cmds, RADIO_CMD_MAX);
}

void host_close(host_t *h)
{
    radio_cmd cmds[RADIO_CMD_MAX];
    int i, n;
    long deadline;

    if (!h) return;
    deadline = now_ms() + 1000;
    h->closing = 1;
    if (h->pause_until) log_line("DualSense pause: ended (Stop)");
    if (h->hci.ops->stop_reads) h->hci.ops->stop_reads(h->hci.ctx);
    n = host_goodbye(h, cmds);
    advance_search(h, SEARCH_STOP);
    for (i = 0; i < n && now_ms() < deadline; i++) {
        int ok;

        if (i) usleep(30000);
        if (now_ms() >= deadline) break;
        ok = h->hci.ops->cmd(h->hci.ctx, cmds[i].op, cmds[i].p, cmds[i].len);
        log_line("goodbye %04x -> %d", cmds[i].op, ok);
        if (!ok) break;
    }
    if (h->scan_set >= 0) log_line("controller: page scan left on");
    for (i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used) link_free(h, &h->links[i]);
    if (h->hci.ops->close) h->hci.ops->close(h->hci.ctx);
    free(h);
}

/* ---- dialog mode ------------------------------------------------------------ */

int host_tune_set(host_t *h, const char *name, long v)
{
    if (strcmp(name, "ps_light") == 0 && (v == 0 || v == 1)) {
        g_tune.ps_light = (int)v;
        if (h && !v && !yielding(h, now_ms())) page_scan_restore(h);
        if (h) h->ps_check_at = 0;
    } else if (strcmp(name, "ps_iv") == 0 && v >= 0x12 && v <= 0x1000 && !(v & 1) && (unsigned)v >= g_tune.ps_win) {
        g_tune.ps_iv = (unsigned)v;
        if (h) h->ps_check_at = 0;
    } else if (strcmp(name, "ps_win") == 0 && v >= 0x11 && v <= 0x1000 && (unsigned)v <= g_tune.ps_iv) {
        g_tune.ps_win = (unsigned)v;
        if (h) h->ps_check_at = 0;
    } else if (strcmp(name, "mask_conn") == 0 && (v == 0 || v == 1)) {
        unsigned char mask[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x3F };
        if (v) mask[0] = 0xF7;
        if (h && (h->dead || !hci_sync(h, OP_SET_EVENT_MASK, mask, 8))) {
            log_line("dialog: mask_conn %ld not confirmed by the controller", v);
            return 0;
        }
        g_tune.mask_conn = (int)v;
        if (h) h->mask_set = 1;
    } else if (strcmp(name, "inq_len") == 0 && v >= 1 && v <= 0x30) {
        g_tune.inq_len = (int)v;
    } else if (strcmp(name, "idle_reads") == 0 && v == RADIO_EVENT_READS) {
        g_tune.idle_reads = (int)v;
    } else if (strcmp(name, "ev_len") == 0 && v >= 8 && v <= 1024) {
        g_tune.ev_len = (int)v;
        if (h && h->hci.ops->event_len) h->hci.ops->event_len(h->hci.ctx, (int)v);
    } else if (strcmp(name, "trace") == 0 && (v == 0 || v == 1)) {
        g_tune.trace = (int)v;
    } else {
        return 0;
    }
    log_line("dialog: %s set to %ld", name, v);
    return 1;
}

int host_tune_json(char *out, int n)
{
    return snprintf(out, (size_t)n,
                    "{\"ps_light\":%d,\"ps_iv\":%u,\"ps_win\":%u,\"mask_conn\":%d,\"inq_len\":%d,\"trace\":%d,\"idle_reads\":%d,"
                    "\"ev_len\":%d}",
                    g_tune.ps_light, g_tune.ps_iv, g_tune.ps_win, g_tune.mask_conn, g_tune.inq_len, g_tune.trace,
                    g_tune.idle_reads, g_tune.ev_len);
}

int dialog_reply(const host_t *h, unsigned op, unsigned char *reply)
{
    if (!h->hci.framed_events) {
        log_line("dialog: reply received (unverified framing, bytes omitted)");
        return 0;
    }
    int len = h->cc_len - 5;
    memcpy(reply, h->cc + 5, (size_t)len);
    log_hex("dialog: reply", op, reply, len, len);
    return len;
}

int host_raw_cmd(host_t *h, unsigned op, const unsigned char *p, int plen, unsigned char *reply, int *rlen)
{
    long deadline = radio_event_deadline(RADIO_WINDOW_RAW, now_ms(), 0);
    long enclosing;

    *rlen = 0;
    if (!h || !host_running(h) || h->dead || h->closing || yielding(h, now_ms()) ||
        op == 0x0C03 || plen < 0 || plen > 255) return 0;     /* never a Reset */
    enclosing = h->reply_until;
    h->reply_until = deadline > enclosing ? deadline : enclosing;
    h->reply_waits++;
    log_hex("dialog: command", op, p, plen, hci_diag_params(op, plen));
    h->cc_op = 0;
    if (!send_cmd(h, op, p, plen)) goto failed;
    while (h->cc_op != op && now_ms() < deadline)
        if (!pump(h, 20)) goto failed;
    if (!host_running(h)) goto failed;
    if (h->cc_op != op || h->cc_len < 6) {
        log_line("dialog: command %04x: no Command Complete (see the log for a Command Status)", op);
        goto failed;
    }
    *rlen = dialog_reply(h, op, reply);
    h->reply_waits--;
    h->reply_until = enclosing;
    apply_read_plan(h);
    return 1;
failed:
    h->reply_waits--;
    h->reply_until = enclosing;
    apply_read_plan(h);
    return 0;
}
