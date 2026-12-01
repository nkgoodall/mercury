/* tests/sim/watchdog_sweep.c -- the lost-peer watchdog against the floor
 * recovery, on the full FSM (#623)
 *
 * The seed-68 shape: a B2F-like exchange, the callee's SID first, with a
 * stretch where both directions go quiet long enough that the master's
 * control falls back to the floor.  Whether the master's watchdog outlives
 * the callee's own floor listen -- and the floor exchange after it -- is
 * what this measures, per seed:
 *
 *   ./watchdog_sweep <seed> <channel> <w1|w2>
 *
 * W1 is the callee's SID, the proposal, FS, a 300-byte message, FF and FQ;
 * W2 adds a message the other way (the scripts of #623).  Channels: nvis,
 * fade:mean:doppler, cliff:snr.  Environment:
 *
 *   CAR_SILENCE_S        arq:silence_fallback_s (default 150)
 *   CAR_HOST_DELAY_MS    the application's reply delay (default 0)
 *   CAR_LIMIT_S          the session cap (default 1800)
 *   CAR_TRIGGER          the script's pacing: "time" (default) releases each
 *                        side on a fixed clock, the way #623's own scripts
 *                        pace; "delivery" holds each side until the previous
 *                        message has landed at its sender.  The two differ
 *                        only where a message does not land: "delivery" then
 *                        stalls the whole exchange, "time" lets it run and
 *                        the bytes arrive late or not at all.
 *
 * One line per run: the connect, both ends' final state, both directions'
 * delivery, and the time the last byte landed.  A run is good when every
 * scripted byte lands both ways; the watchdog races show up as short
 * counts.  Build the _trace twin for the full FSM log (virtual time and
 * callsign per line, as the #623 traces).
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "sim_core.h"
#include "arq_protocol.h"
#include "freedv_api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* #623's scripts: side (0 A the caller, 1 B the callee), bytes.  Each item
 * is the reply to the one before it: an item goes out once the previous
 * has landed at its sender (plus the host delay). */
typedef struct { int side; size_t len; } item_t;
static const item_t W1[] = {
    {1, 90}, {0, 85}, {1, 5}, {0, 300}, {1, 3}, {0, 3},
};
static const item_t W2[] = {
    {1, 90}, {0, 120}, {1, 6}, {0, 600}, {1, 45}, {0, 5}, {1, 400}, {0, 3}, {1, 3},
};

/* The nvis of carousel_sim_channel: a mode-per table at a healthy SNR --
 * fast modes drown, the floor and the control band survive sometimes. */
static const sim_mode_per_t NVIS[] = {
    { FREEDV_MODE_DATAC15, 0.20 }, { FREEDV_MODE_DATAC16, 0.20 },
    { FREEDV_MODE_DATAC13, 0.30 }, { FREEDV_MODE_DATAC14, 0.30 },
    { FREEDV_MODE_DATAC4,  0.45 }, { FREEDV_MODE_DATAC3,  0.67 },
    { FREEDV_MODE_DATAC1,  0.89 }, { FREEDV_MODE_DATAC17, 0.93 },
    { FREEDV_MODE_QAM16C2, 0.95 },
};

static const char *state_name(int st)
{
    switch (st) {
    case ARQ_CONN_DISCONNECTED: return "disc";
    case ARQ_CONN_CONNECTED:    return "conn";
    default:                    return "other";
    }
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s <seed> <channel> <w1|w2>\n", argv[0]);
        return 2;
    }
    uint64_t seed = strtoull(argv[1], NULL, 10);
    const char *chan = argv[2];
    const item_t *items = !strcmp(argv[3], "w2") ? W2 : W1;
    int n = (!strcmp(argv[3], "w2") ? (int)(sizeof(W2) / sizeof(W1[0]))
                                    : (int)(sizeof(W1) / sizeof(W1[0])));
    if (getenv("CAR_SILENCE_S"))
        arq_protocol_set_silence_fallback_s(atoi(getenv("CAR_SILENCE_S")));
    uint64_t host_ms = getenv("CAR_HOST_DELAY_MS") ? strtoull(getenv("CAR_HOST_DELAY_MS"), NULL, 10) : 0;
    uint64_t limit_ms = getenv("CAR_LIMIT_S") ? strtoull(getenv("CAR_LIMIT_S"), NULL, 10) * 1000 : 3600000;

    sim_channel_cfg_t cfg = { .seed = seed, .per = 0.02, .guard_ms = 150 };
    sim_t *s = sim_create(&cfg, "A0AAA", "B0BBB");
    if (!s) { printf("seed=%llu chan=%s %s: sim_create failed\n",
                     (unsigned long long)seed, chan, argv[3]); return 1; }
    /* Half duplex, 400 ms energy carrier sense, as the #623 harness. */
    sim_set_half_duplex(s, true);
    sim_set_carrier_sense(s, true, 400);
    /* The loss goes on after the connect (as test_sim_fuzz): the race under
     * study is mid-session, and a CALL that cannot get through under the
     * table would drown it out. */
    arq_event_t ev;
    ev.id = ARQ_EV_APP_LISTEN;
    memset(&ev.remote_call, 0, sizeof(ev.remote_call));
    sim_inject(s, sim_b(s), &ev);
    ev.id = ARQ_EV_APP_CONNECT;
    snprintf(ev.remote_call, CALLSIGN_MAX_SIZE, "%s", "B0BBB");
    sim_inject(s, sim_a(s), &ev);
    sim_run_until_idle(s, 60000);
    int connect_ok = sim_endpoint_session(sim_a(s))->conn_state == ARQ_CONN_CONNECTED;
    if (!strcmp(chan, "nvis"))
        sim_set_mode_per(s, NVIS, (int)(sizeof(NVIS) / sizeof(NVIS[0])), 10.0f);
    else if (!strncmp(chan, "fade:", 5)) {
        double m = 0, d = 0.5;
        sscanf(chan + 5, "%lf:%lf", &m, &d);
        sim_set_fading(s, m, d);
    }
    else if (!strncmp(chan, "cliff:", 6))
        sim_set_snr(s, atof(chan + 6));
    else { fprintf(stderr, "unknown channel %s\n", chan); return 2; }

    /* The script as delivery targets: bytes each side must have landed
     * before it may speak next, and in the end. */
    size_t want[2] = { 0, 0 }, got[2] = { 0, 0 }, need[16];
    uint64_t ready_at[16];
    uint64_t sent_at[16];
    /* The script's pacing: "time" (default) releases each side on a fixed
     * clock, the way #623's own scripts pace (B90/A85/B5/A300/B3/A3);
     * "delivery" holds each side until the previous message has landed at
     * its sender -- what an application exchange looks like.  The two differ
     * only on a channel where a message does not land: "delivery" then
     * stalls the whole exchange, "time" lets it run and the bytes arrive
     * late or not at all. */
    int time_trigger = !getenv("CAR_TRIGGER") || !strcmp(getenv("CAR_TRIGGER"), "time");
    for (int i = 0; i < n; i++) want[items[i].side ^ 1] += items[i].len;
    for (int i = 1; i < n; i++) {
        need[i] = 0;
        for (int j = 0; j < i; j++) if (items[j].side != items[i].side) need[i] += items[j].len;
        ready_at[i] = 0;
    }
    ready_at[0] = 1;                          /* B speaks once connected */
    static uint8_t blob[1024], scratch[2048];
    for (size_t i = 0; i < sizeof(blob); i++) blob[i] = (uint8_t)(i & 0xFF);

    uint64_t t = 0, t_done = 0;
    int idx = 0, idle_hits = 0, disc = 0;
    while (t < limit_ms) {
        if (connect_ok && idx < n && !ready_at[idx] &&
            (time_trigger ? (idx == 0 || sent_at[idx - 1])
                          : got[items[idx].side] >= need[idx]))
            ready_at[idx] = t + 1;            /* the reply may go out now */
        if (connect_ok && idx < n && ready_at[idx] && t >= ready_at[idx] - 1 + host_ms) {
            sim_endpoint_t *ep = items[idx].side ? sim_b(s) : sim_a(s);
            sim_endpoint_queue_tx(ep, blob, items[idx].len);
            ev.id = ARQ_EV_APP_DATA_READY;
            memset(ev.remote_call, 0, sizeof(ev.remote_call));
            sim_inject(s, ep, &ev);
            sent_at[idx] = t + 1;
            idx++;
        }
        if (!disc && idx == n && got[0] == want[0] && got[1] == want[1]) {
            t_done = t;
            ev.id = ARQ_EV_APP_DISCONNECT;
            memset(ev.remote_call, 0, sizeof(ev.remote_call));
            sim_inject(s, sim_a(s), &ev);
            disc = 1;
        }
        if (disc && sim_endpoint_session(sim_a(s))->conn_state == ARQ_CONN_DISCONNECTED &&
            sim_endpoint_session(sim_b(s))->conn_state == ARQ_CONN_DISCONNECTED)
            break;
        uint64_t e = sim_run_until_idle(s, 200);
        if (!e && ++idle_hits > 3) break;     /* both FSMs idle: over */
        if (e) idle_hits = 0;
        t += e;
        got[0] = sim_endpoint_delivered(sim_a(s), scratch, sizeof(scratch));
        got[1] = sim_endpoint_delivered(sim_b(s), scratch, sizeof(scratch));
    }
    int a_conn = sim_endpoint_session(sim_a(s))->conn_state == ARQ_CONN_CONNECTED;
    int b_conn = sim_endpoint_session(sim_b(s))->conn_state == ARQ_CONN_CONNECTED;
    printf("seed=%llu chan=%s %s silence=%d host=%llums: connect=%s A=%s B=%s "
           "delA=%zu/%zu delB=%zu/%zu done=%.1fs\n",
           (unsigned long long)seed, chan, argv[3],
           atoi(getenv("CAR_SILENCE_S") ? getenv("CAR_SILENCE_S") : "150"),
           (unsigned long long)host_ms, connect_ok ? "ok" : "FAIL",
           state_name(sim_endpoint_session(sim_a(s))->conn_state),
           state_name(sim_endpoint_session(sim_b(s))->conn_state),
           got[0], want[0], got[1], want[1], t_done / 1000.0);
    int ok = connect_ok && got[0] == want[0] && got[1] == want[1];
    sim_destroy(s);
    if (ok) return 0;
    /* Incomplete, but both ends still trying at the limit: a slow run, not
     * a lost one (the sweep's deadline, as #623's own two). */
    if (a_conn && b_conn) return 3;
    return 1;
}
