/* WhateverPad PS5 -- Bluetooth game controllers on the PlayStation 5.
 *
 * Pads from other consoles and brands connect to the console's own
 * Bluetooth chip, beside the DualSense, and appear to games as DualSense
 * controllers of the main user.
 *
 *   hci_usb.c   the Bluetooth chip, shared with the system's driver
 *   host.c      pairing, reconnection, L2CAP, SDP and HID (Classic)
 *   le.c        the same over Bluetooth LE
 *   profiles.c  each controller's reports
 *   ps5_vpad.c  the virtual DualSense each pad drives
 *   web.c       the menu: a page on port 8095
 *   (no console hotkey: a plain payload cannot read the DualSense; the menu opens from the media row)
 *
 * ALPHA: see PRUEBAS.md for what has been tried on a console.
 *
 * Bluetooth stays closed until Pair is pressed, including for a saved pad.
 * It closes again after 30 s with no pad and no search, keeping this session's
 * saved pads on disk for the next Pair request. Releasing Bluetooth is not
 * proof that the DualSense can reconnect on every console.
 *
 * The menu is started first, before anything that can fail, so that it is
 * there to explain a failure. It is a web page: from a phone or a PC at the
 * address the start-up notification gives, or on the console itself from
 * the WhateverPad entry in the media row.
 *
 * Stopping: the menu's button, or create /data/whateverpad/stop. It disconnects
 * its pads and removes its virtual pads without waiting for replies, releases
 * Bluetooth before closing the menu, and exits. Page scan stays on for the
 * DualSense. It does the same by itself when the console starts
 * going to rest mode (read from SceSystemStateMgrInfo).
 * Pairing: the menu's button, or create /data/whateverpad/pair.
 */
#include "config.h"
#include "hci_usb.h"
#include "host.h"
#include "lock.h"
#include "log.h"
#include "netinfo.h"
#include "ps5_power.h"
#include "ps5_ui.h"
#include "ps5_apps.h"
#include "ps5_sysinfo.h"
#include "ps5_vpad.h"
#include "radio.h"
#include "util.h"
#include "version.h"
#include "web.h"

#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef STATE_DIR
#define STATE_DIR    "/data/whateverpad"
#endif
#define LOG_PATH     STATE_DIR "/whateverpad.log"
#define DB_PATH      STATE_DIR "/pads.db"
#define LOCK_PATH    STATE_DIR "/whateverpad.lock"
#define CONFIG_PATH  STATE_DIR "/config.ini"
#define PSCOMBO_PATH STATE_DIR "/ps_combos.txt"   /* «Configure PS»: kept, per model */
#define PAIR_FLAG    STATE_DIR "/pair"
#define STOP_FLAG    STATE_DIR "/stop"
#define NO_ICON_FLAG STATE_DIR "/no_icon"          /* do not put WhateverPad in the media row */
#define RM_ICON_FLAG STATE_DIR "/remove_icon"      /* take it out, once */
#define PAIR_SECONDS 60

#define OPEN_TRIES      5       /* opening Bluetooth: 5 tries, 3 s apart */
#define RAISED_TRIES    2       /* ... the first two with raised credentials */

/* Findable in the binary: strings WhateverPad-PS5-*.elf | grep whateverpad-version */
/* The commit the ELF was built from, written by tools/build-elf-docker.sh. */
#if defined(__has_include)
#if __has_include("build_id.h")
#include "build_id.h"
#endif
#endif
#ifndef WHATEVERPAD_BUILD_ID
#define WHATEVERPAD_BUILD_ID "unknown"
#endif

static const char g_version_tag[] __attribute__((used)) = "whateverpad-version " WHATEVERPAD_VERSION;

static volatile sig_atomic_t g_stop;
static volatile int g_web_stop;         /* the menu's stop button */
static volatile int g_pair_request;
static volatile int g_saved_pads;
static volatile int g_bt_state = WEB_BT_OFF;
static char g_bt_reason[200];

static host_t *g_host;                  /* NULL until Bluetooth is up */
static web_t *g_web;
static int g_vpad_ok;                   /* virtual pads are possible */
static int g_bt_attempt;                /* Bluetooth tries made in this round */
static long g_bt_next;                  /* when the next one is due */
static long g_last_busy;
static int g_bt_plain_creds;            /* the chip answered only without raised credentials */

/* Stopping must never hang: while this process lives it holds reads on the
 * Bluetooth chip, and the console's DualSense cannot reconnect. If the
 * goodbye takes too long, leave at once; the kernel frees the transfers. */
#define T_STOP_MAX_S 10
static void on_stop_timeout(int sig)
{
    (void)sig;
    unlink(DB_PATH);                    /* nothing of this session is kept */
    _exit(0);
}

static void arm_stop_watchdog(void)
{
    static int armed;

    if (armed) return;
    armed = 1;
    signal(SIGALRM, on_stop_timeout);
    alarm(T_STOP_MAX_S);
}

/* The console's language decides the texts: Spanish, or English for any other. */
static int g_spanish = 1;
static int g_lang_code = 3;         /* the console's language: the menu page follows it */
#define TR(es, en) (g_spanish ? (es) : (en))

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* ---- virtual pads follow the controllers ---------------------------------- */

/* «Configure PS»: each slot's model, to find its combination. While the
 * user picks a new one on the menu, the old one is not applied. */
static struct { uint16_t vid, pid; long capture_until; } g_pad_id[HOST_MAX_PADS];

static void on_connect(void *ud, int slot, const pad_info *info)
{
    (void)ud;
    if (slot >= 0 && slot < HOST_MAX_PADS) {
        g_pad_id[slot].vid = info->vid;
        g_pad_id[slot].pid = info->pid;
        g_pad_id[slot].capture_until = 0;
    }
    if (vpad_add(slot)) notify(TR("WhateverPad PS5: %s conectado", "WhateverPad PS5: %s connected"), info->profile);
    else notify(TR("WhateverPad PS5: %s conectado, pero sin mando virtual (ver el log)", "WhateverPad PS5: %s connected, but no virtual controller (see the log)"), info->profile);
}

static void on_state(void *ud, int slot, const pad_state *st)
{
    uint32_t combo = 0;

    (void)ud;
    if (g_host && host_pause_left(g_host)) {
        vpad_neutral(slot);
        return;
    }
    if (slot >= 0 && slot < HOST_MAX_PADS && now_ms() >= g_pad_id[slot].capture_until)
        combo = pscombo_get(g_pad_id[slot].vid, g_pad_id[slot].pid);
    if (combo && (st->buttons & combo) == combo) {
        pad_state c = *st;
        c.buttons = pscombo_apply(combo, c.buttons);
        vpad_update(slot, &c);
        return;
    }
    vpad_update(slot, st);
}

static void web_ps_combo_get(int slot, char *out, size_t max)
{
    out[0] = 0;
    if (slot < 0 || slot >= HOST_MAX_PADS) return;
    config_combo_keys(pscombo_get(g_pad_id[slot].vid, g_pad_id[slot].pid), out, max);
}

static int web_ps_combo_set(int slot, const char *text)
{
    uint32_t mask = 0;
    char shown[100];

    if (slot < 0 || slot >= HOST_MAX_PADS || !g_pad_id[slot].vid) return 0;
    if (strcmp(text, "capture") == 0) {
        g_pad_id[slot].capture_until = now_ms() + 60000;
        return 1;
    }
    if (strcmp(text, "none") != 0 && !config_parse_keys(text, &mask)) return 0;
    if (!pscombo_set(PSCOMBO_PATH, g_pad_id[slot].vid, g_pad_id[slot].pid, mask)) return 0;
    g_pad_id[slot].capture_until = 0;
    config_combo_text(mask, shown, sizeof shown);
    log_line("slot %d: PS combination for %04x:%04x %s%s", slot, g_pad_id[slot].vid, g_pad_id[slot].pid,
             mask ? "set to " : "removed", mask ? shown : "");
    return 1;
}

/* The menu's PS button: the same as holding PS on that pad. */
#define PS_HOLD_MS 700
static int web_press_ps(int slot)
{
    return g_vpad_ok && vpad_press_ps(slot, PS_HOLD_MS);
}

static void on_disconnect(void *ud, int slot)
{
    (void)ud;
    vpad_remove(slot);
    notify(TR("WhateverPad PS5: mando %d desconectado", "WhateverPad PS5: controller %d disconnected"), slot + 1);
}

/* ---- Bluetooth, one try at a time ------------------------------------------ */

static void check_flags(long now);
static int g_rest;

static int running(void *ud)
{
    static long last_power;
    long now = now_ms();
    int power = POWER_UNKNOWN;

    (void)ud;
    check_flags(now);
    if (!g_stop && !g_web_stop && now - last_power >= 200) {
        last_power = now;
        power = power_state();
    }
    if (may_continue(g_stop, g_web_stop, power)) return 1;
    if (power == POWER_GOING_TO_REST || power == POWER_IN_REST) g_rest = 1;
    g_stop = 1;
    arm_stop_watchdog();
    return 0;
}

/* The host calls this whenever it waits for the chip, so the menu answers
 * even while a Bluetooth try is in progress (it used to freeze for ~5 s each
 * time, and the browser's pile-up of connections got "busy"). */
static void on_idle(void *ud)
{
    (void)ud;
    web_poll(g_web);
    check_flags(now_ms());
    if (g_web_stop || g_stop) arm_stop_watchdog();
}

static void bt_begin(void)
{
    g_bt_attempt = 0;
    g_bt_plain_creds = 0;
    g_bt_next = 0;
    g_bt_reason[0] = '\0';
    g_bt_state = WEB_BT_TRYING;
    if (g_vpad_ok) vpad_creds_raise();
}

/* One try. The controller may answer only to a process that does not carry
 * raised credentials (not known), so the first
 * tries are made as they are and the rest with the original ones. Which
 * worked is logged. Virtual pads raise them again when they need to. */
static void bt_try(long now)
{
    host_events ev = { on_connect, on_state, on_disconnect, NULL, on_idle, running, &g_pair_request };
    hci_t hci;
    int attempt = ++g_bt_attempt;

    if (attempt == RAISED_TRIES + 1 && g_vpad_ok) {
        log_line("Bluetooth silent with raised credentials; trying with the original ones");
        if (vpad_creds_restore()) g_bt_plain_creds = 1;
    }
    if (running(NULL) && hci_usb_open(&hci)) {
        host_t *opened = host_open(hci, DB_PATH, &ev);
        switch (opening_result(running(NULL), opened != NULL)) {
        case OPEN_RELEASE:
            host_close(opened);
            return;
        case OPEN_ABORT: return;
        case OPEN_RETRY: break;
        case OPEN_PUBLISH:
            g_host = opened;
            g_bt_state = WEB_BT_OK;
            g_last_busy = now_ms();
            log_line("Bluetooth ready after %d tr%s%s", attempt, attempt == 1 ? "y" : "ies",
                     g_bt_plain_creds ? ", answering only with the original credentials" : "");
            if (hci.ops->missing_reads && hci.ops->missing_reads(hci.ctx) > 0)
                notify(TR("WhateverPad PS5: otro programa usa el Bluetooth (otro payload sigue en marcha?). Paralo desde su menu: WhateverPad se recupera solo",
                          "WhateverPad PS5: another program is using Bluetooth (is another payload still running?). Stop it from its menu: WhateverPad recovers by itself"));
            if (host_paired_count(g_host))      /* opened again in this session */
                notify(TR("WhateverPad PS5: Bluetooth listo (%d mandos de esta sesion)", "WhateverPad PS5: Bluetooth ready (%d controllers of this session)"), host_paired_count(g_host));
            else if (!g_pair_request)
                notify(TR("WhateverPad PS5: Bluetooth listo. Empareja los mandos desde el menu", "WhateverPad PS5: Bluetooth ready. Pair the controllers from the menu"));
            return;
        }
    }
    if (!running(NULL)) return;
    log_line("Bluetooth not ready (try %d of %d)", attempt, OPEN_TRIES);
    if (attempt >= OPEN_TRIES) {
        g_bt_state = WEB_BT_FAILED;
        g_pair_request = 0;
        snprintf(g_bt_reason, sizeof g_bt_reason,
                 "El chip Bluetooth no responde (%d intentos, con y sin credenciales elevadas). "
                 "Detalle en el log, lineas 'diag'.%s", attempt,
                 hci_usb_chip_vendor() == 0x1286
                     ? " Este chip (Marvell/NXP) puede quedarse colgado tras un reinicio: apaga la consola del todo y vuelve a encenderla."
                     : "");
        log_line("Bluetooth unavailable: %s", g_bt_reason);
        notify(TR("WhateverPad PS5: el Bluetooth no responde.\nSigo activo: abre el menu para ver el motivo", "WhateverPad PS5: Bluetooth does not answer.\nStill running: open the menu to see why"));
        return;
    }
    g_bt_next = now + 3000;
}

static void bt_lost(const char *why)
{
    log_line("Bluetooth lost: %s", why);
    host_close(g_host);                 /* drops every pad and its virtual pad */
    g_host = NULL;
    g_bt_state = WEB_BT_FAILED;
    snprintf(g_bt_reason, sizeof g_bt_reason, "Se perdio el Bluetooth (%s). Pulsa Reintentar.", why);
    notify(TR("WhateverPad PS5: se perdio el Bluetooth.\nPulsa Reintentar en el menu", "WhateverPad PS5: Bluetooth was lost.\nPress Retry in the menu"));
}

/* ---- flags ---------------------------------------------------------------- */

static void check_flags(long now)
{
    static long last_second;

    if (now / 1000 == last_second) return;
    last_second = now / 1000;
    if (access(STOP_FLAG, F_OK) == 0) {
        unlink(STOP_FLAG);
        g_stop = 1;
    }
    if (access(PAIR_FLAG, F_OK) == 0) {
        unlink(PAIR_FLAG);
        g_pair_request = 1;
    }
}

int main(void)
{
    web_cfg wc;
    char ip[16], url[64];
    const char *why = "stop requested";
    long last_net = 0, t0;

    mkdir(STATE_DIR, 0755);
    log_open(LOG_PATH);
    log_line("WhateverPad PS5 %s (build %s)", WHATEVERPAD_VERSION, WHATEVERPAD_BUILD_ID);
    (void)g_version_tag;
    g_lang_code = ui_console_language();
    g_spanish = ui_language_is_spanish(g_lang_code);    /* notifications: Spanish, or English */

    if (!lock_take(LOCK_PATH)) {
        log_line("another instance is running");
        notify(TR("WhateverPad PS5: ya esta en marcha", "WhateverPad PS5: already running"));
        log_close();
        return 1;
    }
    unlink(STOP_FLAG);                  /* an old request is not for us */
    unlink(PAIR_FLAG);
    /* One session per run: pads are paired anew each time WhateverPad starts, and
     * nothing is kept once it stops or the console restarts. The store lives
     * only while this run does, including while Bluetooth is closed. */
    if (unlink(DB_PATH) == 0) log_line("session: pads of an earlier run discarded");
    log_line("session: pads are paired for this run only");
    syscall(SYS_thr_set_name, -1, "whateverpad");    /* how others find us */
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);           /* a browser closing early */


    /* The menu first: it is what explains everything that follows. */
    memset(&wc, 0, sizeof wc);
    wc.host = &g_host;
    wc.stop = &g_web_stop;
    wc.pair_request = &g_pair_request;
    wc.saved_pads = &g_saved_pads;
    wc.bt_state = &g_bt_state;
    wc.bt_reason = g_bt_reason;
    wc.log_path = LOG_PATH;
    wc.version = WHATEVERPAD_VERSION;
    wc.chip = hci_usb_chip_name();
    wc.lang = ui_language_tag(g_lang_code);
    wc.press_ps = web_press_ps;
    wc.ps_combo_get = web_ps_combo_get;
    wc.ps_combo_set = web_ps_combo_set;
    log_line("ps combos: %d model(s) with a PS combination", pscombo_load(PSCOMBO_PATH));
    g_web = web_start(&wc, WEB_PORT);

    local_ip(ip);
    snprintf(url, sizeof url, "http://%s:%d/", ip, WEB_PORT);
    if (g_web)
        notify(TR("WhateverPad PS5 %s\nMenu: %s (o Contenido multimedia > WhateverPad)\nAl emparejar un mando, elige Juego rapido / Invitado cuando la consola lo pregunte", "WhateverPad PS5 %s\nMenu: %s (or Media > WhateverPad)\nWhen you pair a controller, choose Quick play / Guest when the console asks"), WHATEVERPAD_VERSION, url);
    else
        notify(TR("WhateverPad PS5 %s\nNo se pudo abrir la pagina del menu: puerto %d ocupado. Si otro payload de mandos sigue en marcha, paralo desde su menu", "WhateverPad PS5 %s\nCould not open the menu page: port %d in use. If another controller payload is still running, stop it from its menu"),
               WHATEVERPAD_VERSION, WEB_PORT);

    sysinfo_log();

    /* The entry in the media row that opens the menu in the browser. Done
     * before the credentials are raised for the pads, as Payload Manager does
     * it with its own; /data/whateverpad/no_icon skips it, remove_icon undoes it. */
    if (access(RM_ICON_FLAG, F_OK) == 0) {
        apps_remove_launcher();
        unlink(RM_ICON_FLAG);
    } else if (access(NO_ICON_FLAG, F_OK) != 0) {
        apps_install_launcher();
    }

    /* Without virtual pads there is nothing to connect controllers to:
     * Bluetooth is not touched at all, and the menu says why. */
    g_vpad_ok = vpad_init();
    if (!g_vpad_ok) {
        g_bt_state = WEB_BT_FAILED;
        snprintf(g_bt_reason, sizeof g_bt_reason,
                 "No se pueden crear mandos virtuales en este sistema (ver el log). No se ha tocado el Bluetooth.");
        notify(TR("WhateverPad PS5: no se pueden crear mandos virtuales.\nVer el menu o el log. El Bluetooth no se ha tocado", "WhateverPad PS5: cannot create virtual controllers.\nSee the menu or the log. Bluetooth was not touched"));
    } else {
        g_bt_state = WEB_BT_OFF;
        log_line("radio: off until Pair is pressed");
    }

    while (!g_stop && !g_web_stop) {
        long now;

        if (g_host) host_poll(g_host, 4);
        else usleep(4000);
        if (!running(NULL)) break;
        now = now_ms();
        web_poll(g_web);
        if (!running(NULL)) break;
        if (g_vpad_ok) {
            vpad_poll(now);
            if (g_host && host_pause_left(g_host))
                for (int i = 0; i < HOST_MAX_PADS; i++)
                    if (host_connected(g_host, i)) vpad_neutral(i);
        }

        /* The page follows the network, as Payload Manager's does: every 5 s the
         * console's address is looked at and the page is served again if the
         * address changed, the network was lost, or the listener died (pulling
         * the cable or changing the DNS leaves it dead with the process alive). */
        if (now - last_net >= 5000) {
            char nip[16];
            int changed, dead;

            last_net = now;
            local_ip(nip);
            changed = strcmp(nip, ip) != 0;
            dead = !web_alive(g_web, WEB_PORT);
            if (changed || dead) {
                log_line("web: %s (%s -> %s), serving the page again", dead ? "listener dead" : "network changed", ip, nip);
                web_stop(g_web);
                usleep(300000);
                g_web = web_start(&wc, WEB_PORT);
                snprintf(ip, sizeof ip, "%s", nip);
                if (g_web && strcmp(nip, "127.0.0.1") != 0)
                    notify(TR("WhateverPad PS5: pagina de nuevo en http://%s:%d/", "WhateverPad PS5: page back at http://%s:%d/"), nip, WEB_PORT);
                else if (!g_web)
                    log_line("web: could not serve the page again; will try in 5 s");
            }
        }

        if (!running(NULL)) break;

        /* Bluetooth opens only for a Pair request and closes when unused. */
        if (g_bt_state == WEB_BT_TRYING && now >= g_bt_next) bt_try(now);
        if (!running(NULL)) break;
        if (g_host && host_transport_lost(g_host)) bt_lost("sin respuesta del chip");
        {
            radio_input in = {
                .vpad_ok = g_vpad_ok,
                .open = g_host != NULL,
                .trying = g_bt_state == WEB_BT_TRYING,
                .pair_requested = g_pair_request,
                .busy = g_host && host_radio_busy(g_host),
                .now = now_ms(),
            };
            radio_action action;

            if (in.busy) g_last_busy = in.now;
            in.last_busy = g_last_busy;
            action = radio_decide(in);
            if (action == RADIO_OPEN) {
                log_line("radio: opening (Pair pressed)");
                bt_begin();
            } else if (action == RADIO_CLOSE) {
                t0 = now_ms();
                signal(SIGALRM, on_stop_timeout);
                alarm(T_STOP_MAX_S);
                host_close(g_host);
                alarm(0);
                g_host = NULL;
                g_bt_state = WEB_BT_OFF;
                log_line("radio: closed after %d s with no pad, released in %ld ms",
                         (int)(RADIO_LINGER_MS / 1000), now_ms() - t0);
                notify(TR("WhateverPad PS5: Bluetooth liberado. Pulsa Emparejar para volver a conectar un mando",
                          "WhateverPad PS5: Bluetooth released. Press Pair to reconnect a controller"));
            }
        }
        if (g_pair_request && g_host && !host_pausing(g_host)) {
            if (!running(NULL) || !host_pair(g_host, PAIR_SECONDS)) break;
            g_pair_request = 0;
            log_line("web: pairing started");
            notify(TR("WhateverPad PS5: emparejando %d s. Pon el mando en modo emparejamiento", "WhateverPad PS5: pairing for %d s. Put the controller in pairing mode"), PAIR_SECONDS);
        }
        if (g_host) g_saved_pads = host_paired_count(g_host);
    }
    arm_stop_watchdog();
    if (g_rest) {
        why = "rest mode";
        notify(TR("WhateverPad PS5: parado por el modo reposo.\nLanzalo de nuevo al despertar", "WhateverPad PS5: stopped by rest mode.\nRun it again after waking up"));
    } else if (g_web_stop) why = "stop from the menu";
    else if (g_stop && strcmp(why, "stop requested") == 0) why = "stop requested (flag or signal)";

    log_line("stopping: %s", why);
    t0 = now_ms();
    host_close(g_host);                 /* our links; removes our virtual pads */
    g_host = NULL;
    web_stop(g_web);
    g_web = NULL;
    unlink(DB_PATH);                    /* the session ends: nothing is kept */
    log_line("stopping: Bluetooth released in %ld ms, pads of this session discarded", now_ms() - t0);
    if (g_vpad_ok) {
        vpad_creds_restore();           /* leave the credentials as found */
    }
    lock_release();
    log_line("stopped");
    log_close();
    notify(TR("WhateverPad PS5: parado", "WhateverPad PS5: stopped"));
    return 0;
}
