#include "radio.h"
#include "ps5_power.h"
#include "host_int.h"

auth_action auth_due(auth_state s, long now)
{
    if (!s.ready && now >= s.connected + T_SETUP_TIMEOUT) return AUTH_EXPIRED;
    if (s.sent || s.retry_at < 0) return AUTH_WAIT;
    long due = s.retry_at ? s.retry_at : s.connected + (s.pairing ? 0 : T_SELF_AUTH);
    return now >= due ? AUTH_SEND : AUTH_WAIT;
}

int inquiry_status_owned(int own_pending, unsigned opcode)
{
    return own_pending && opcode == OP_INQUIRY;
}

int may_continue(int stop, int web_stop, int power)
{
    return !stop && !web_stop && power != POWER_GOING_TO_REST && power != POWER_IN_REST;
}

open_action opening_result(int running, int opened)
{
    if (!running) return opened ? OPEN_RELEASE : OPEN_ABORT;
    return opened ? OPEN_PUBLISH : OPEN_RETRY;
}

drop_action disconnect_outcome(long now, long deadline, int status)
{
    if (!deadline || now >= deadline || status > 0) return DROP_LOCAL;
    return status == 0 ? DROP_CONFIRMED : DROP_WAIT;
}

fresh_action fresh_retry_action(fresh_retry r, fresh_context c, long now)
{
    if (!c.running || c.blocked || now >= r.expires || r.search != c.search ||
        !r.revision || r.revision != c.revision) return FRESH_CANCEL;
    if (c.prepared) {
        /* The timer was consumed when we allocated the retry slot. */
        if (c.confirming || r.due || c.prepared != c.last_link) return FRESH_CANCEL;
    } else {
        if (!r.due || r.link != c.last_link) return FRESH_CANCEL;
        /* The pump can dispatch a terminal before the first overdue poll.
         * Only a terminal observed strictly inside the wait can arm a page. */
        if (now < r.due) return c.confirming ? FRESH_CONFIRM : FRESH_WAIT;
        if (c.confirming) return FRESH_CANCEL;
    }
    return r.confirmed && !c.occupied ? FRESH_PAGE : FRESH_CANCEL;
}

long radio_event_deadline(radio_window_kind kind, long started, int attempt)
{
    switch (kind) {
    case RADIO_WINDOW_COMMAND: return started + 100;
    case RADIO_WINDOW_SYNC: return started + (attempt == 3 ? 3000 : 1000);
    case RADIO_WINDOW_RAW:
    case RADIO_WINDOW_RSSI:
    case RADIO_WINDOW_DISCONNECT: return started + 2000;
    case RADIO_WINDOW_OUTPUT: return started + 60;
    case RADIO_WINDOW_RECONNECT: return started + 30000;
    case RADIO_WINDOW_LOCAL_KEY: return started + 4000;
    }
    return started;
}

int radio_scan_needed(radio_scan_in in)
{
    return !in.own_connecting && (in.now < in.pair_until ||
           (in.unlinked_saved_le && in.now < in.reconnect_until));
}

radio_reads_out radio_reads_decide(radio_reads_in in)
{
    radio_reads_out out = { 0 };
    if (!in.open || in.closing || in.paused) return out;
    out.events = RADIO_EVENT_READS;
    out.acl = RADIO_ACL_READS;
    return out;
}

pause_action radio_pause_decide(int requested, int connected, long started, long until, long now)
{
    if (!requested) return PAUSE_IDLE;
    if (!started) return connected ? PAUSE_BEGIN : PAUSE_IDLE;
    return until && now >= until ? PAUSE_END : PAUSE_WAIT;
}

radio_read_action radio_read_next(int wanted, int busy, int cancelling)
{
    if (cancelling) return RADIO_READ_WAIT;
    if (wanted && !busy) return RADIO_READ_START;
    if (!wanted && busy) return RADIO_READ_STOP;
    return RADIO_READ_NONE;
}

radio_action radio_decide(radio_input in)
{
    if (in.trying) return RADIO_NOTHING;
    if (!in.open) return in.pair_requested && in.vpad_ok ? RADIO_OPEN : RADIO_NOTHING;
    if (in.busy || in.pair_requested) return RADIO_NOTHING;
    return in.now - in.last_busy >= RADIO_LINGER_MS ? RADIO_CLOSE : RADIO_NOTHING;
}

check_state check_admission(check_state previous, long now, int sent)
{
    previous.last_check = now;
    previous.failures = sent ? 0 : previous.failures + 1;
    return previous;
}

radio_link_action radio_link_check(long now, long last_acl, long last_check, int unanswered)
{
    if (now - last_acl < RADIO_LINK_SILENT_MS || now - last_check < RADIO_LINK_SILENT_MS)
        return RADIO_LINK_NOTHING;
    return unanswered >= RADIO_LINK_CHECK_TRIES ? RADIO_LINK_GIVE_UP : RADIO_LINK_CHECK;
}

int radio_rssi_reply_gone(const unsigned char *ev, int len, int outstanding, unsigned handle)
{
    return outstanding && len >= 8 && ev[0] == 0x0E && ev[1] + 2 == len &&
           ev[3] == 0x05 && ev[4] == 0x14 && ev[5] == 0x02 &&
           ((unsigned)ev[6] | (unsigned)ev[7] << 8) == handle;
}

int radio_link_unanswered_after(int unanswered, int status)
{
    return status == 0 ? 0 : unanswered + 1;
}

int radio_goodbye(const radio_goodbye_in *in, radio_cmd *out, int max)
{
    int i, n = 0;

    if (in->dead) return 0;
    for (i = 0; i < in->nhandles && n < max; i++)
        out[n++] = (radio_cmd){ 0x0406,
            { (unsigned char)in->handles[i], (unsigned char)(in->handles[i] >> 8), 0x13 }, 3 };
    if (in->inquiring && n < max)
        out[n++] = (radio_cmd){ 0x0402, { 0 }, 0 };
    if (in->le_scanning && n < max)
        out[n++] = (radio_cmd){ 0x200C, { 0, 0 }, 2 };
    if (in->le_create_pending && n < max)
        out[n++] = (radio_cmd){ 0x200E, { 0 }, 0 };
    if (in->ps_saved && n < max)
        out[n++] = (radio_cmd){ 0x0C1C,
            { (unsigned char)in->ps_orig_iv, (unsigned char)(in->ps_orig_iv >> 8),
              (unsigned char)in->ps_orig_win, (unsigned char)(in->ps_orig_win >> 8) }, 4 };
    if (in->mask_conn && n < max)
        out[n++] = (radio_cmd){ 0x0C01, { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x3F }, 8 };
    return n;
}
