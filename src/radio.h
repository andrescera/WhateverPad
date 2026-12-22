#ifndef WHATEVERPAD_RADIO_H
#define WHATEVERPAD_RADIO_H

int may_continue(int stop, int web_stop, int power);
int inquiry_status_owned(int own_pending, unsigned opcode);

/* Timed Pair window and independent USB/LE gates are inputs. An
 * unconfirmed end permits discovery, never a pause on its own. */
typedef enum {
    INQUIRY_IDLE, INQUIRY_PENDING, INQUIRY_ACTIVE, INQUIRY_BUSY,
    CANCEL_PENDING, CANCEL_ACTIVE, CANCEL_FINISHED,
    UNCONFIRMED_PENDING, UNCONFIRMED_ACTIVE, RECHECK_PENDING, CANCEL_RECHECK,
    RECHECK_BUSY, SEARCH_DRAIN, SEARCH_PAUSED, SEARCH_STOPPED, SEARCH_STATES
} search_state;
typedef enum {
    SEARCH_PAIR, SEARCH_TICK, SEARCH_SENT, SEARCH_ACCEPT, SEARCH_REFUSE,
    SEARCH_BUSY, SEARCH_COMPLETE, SEARCH_EXPIRE, SEARCH_CANCEL_SENT,
    SEARCH_CANCEL_OK, SEARCH_CANCEL_FAIL, SEARCH_PAUSE, SEARCH_QUIET,
    SEARCH_VETO, SEARCH_RESUME, SEARCH_STOP, SEARCH_STALE, SEARCH_CANCEL_LATE,
    SEARCH_EVENTS
} search_event;
typedef enum {
    SEARCH_IGNORE, SEARCH_ARM, SEARCH_SEND, SEARCH_CANCEL, SEARCH_DENY,
    SEARCH_CHANGE
} search_action;
typedef struct { search_state next; search_action action; } search_step;
search_step search_decide(search_state state, search_event event);
typedef enum { OPEN_ABORT, OPEN_RETRY, OPEN_PUBLISH, OPEN_RELEASE } open_action;
open_action opening_result(int running, int opened);

typedef enum { DROP_WAIT, DROP_LOCAL, DROP_CONFIRMED } drop_action;
/* status -1: no terminal event; deadline zero: submission failed. */
drop_action disconnect_outcome(long now, long deadline, int status);

typedef struct {
    unsigned char call[14];
    unsigned long search, link, revision;
    unsigned handle;
    long due, expires;
    int confirmed;
} fresh_retry;

typedef struct {
    unsigned long search, last_link, revision;
    unsigned long prepared; /* retry slot generation, zero before allocation */
    int running, blocked, occupied, confirming;
} fresh_context;

typedef enum { FRESH_CANCEL, FRESH_WAIT, FRESH_CONFIRM, FRESH_PAGE } fresh_action;
fresh_action fresh_retry_action(fresh_retry retry, fresh_context current, long now);

typedef enum { AUTH_WAIT, AUTH_SEND, AUTH_EXPIRED } auth_action;
typedef struct {
    long connected, retry_at;
    int ready, pairing, sent;
} auth_state;
auth_action auth_due(auth_state state, long now);

typedef enum { RADIO_NOTHING, RADIO_OPEN, RADIO_CLOSE } radio_action;
#define RADIO_LINGER_MS 30000L

typedef struct {
    int vpad_ok;
    int open;
    int trying;
    int pair_requested;
    int busy;
    long now, last_busy;
} radio_input;

radio_action radio_decide(radio_input in);

typedef struct {
    int open, closing;
    unsigned used_links;
    long now, yield_until;
    long own_until, reply_until, output_until, reconnect_until;
    int paused;
} radio_reads_in;

typedef enum {
    RADIO_WINDOW_COMMAND, RADIO_WINDOW_SYNC, RADIO_WINDOW_RAW,
    RADIO_WINDOW_RSSI, RADIO_WINDOW_DISCONNECT, RADIO_WINDOW_OUTPUT,
    RADIO_WINDOW_RECONNECT, RADIO_WINDOW_LOCAL_KEY
} radio_window_kind;

long radio_event_deadline(radio_window_kind kind, long started, int attempt);

typedef struct {
    long now, pair_until, reconnect_until;
    int unlinked_saved_le, own_connecting;
} radio_scan_in;

int radio_scan_needed(radio_scan_in in);

enum { RADIO_EVENT_READS = 1, RADIO_ACL_READS = 1 };

typedef struct {
    unsigned events, acl;
    int may_yield;
} radio_reads_out;

radio_reads_out radio_reads_decide(radio_reads_in in);

typedef enum { PAUSE_IDLE, PAUSE_BEGIN, PAUSE_WAIT, PAUSE_END } pause_action;
pause_action radio_pause_decide(int requested, int connected, long started, long until, long now);

typedef enum {
    RADIO_READ_NONE, RADIO_READ_START, RADIO_READ_STOP, RADIO_READ_WAIT
} radio_read_action;

radio_read_action radio_read_next(int wanted, int busy, int cancelling);

#define RADIO_LINK_SILENT_MS 20000L
#define RADIO_LINK_CHECK_TRIES 3
typedef struct {
    long last_check;
    int failures;
} check_state;
check_state check_admission(check_state previous, long now, int sent);
typedef enum { RADIO_LINK_NOTHING, RADIO_LINK_CHECK, RADIO_LINK_GIVE_UP } radio_link_action;

radio_link_action radio_link_check(long now, long last_acl, long last_check, int unanswered);
int radio_rssi_reply_gone(const unsigned char *ev, int len, int outstanding, unsigned handle);
int radio_link_unanswered_after(int unanswered, int status);

typedef struct {
    unsigned op;
    unsigned char p[8];
    int len;
} radio_cmd;

typedef struct {
    int dead;
    int nhandles;
    unsigned handles[4];
    int inquiring;
    int le_scanning;
    int le_create_pending;
    int ps_saved;
    unsigned ps_orig_iv, ps_orig_win;
    int mask_conn;
} radio_goodbye_in;

#define RADIO_CMD_MAX 9

int radio_goodbye(const radio_goodbye_in *in, radio_cmd *out, int max);

#endif
