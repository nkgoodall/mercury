# The lost-peer watchdog against the floor recovery — findings

**Status:** investigation complete; upstream has fixed the race, and this
page is the record of it (see *Upstream's fix* below). **Question:** the
lost-peer watchdog ends a session 240 s after the last thing heard from the
peer, while the carousel's own silence rules start a *floor recovery* in the
same window — control falls to the floor, the peer binds the floor, an
exchange follows. Can the watchdog fire before that exchange and kill a
session the recovery would have saved?

The answer is yes, in both directions, and the window is **exactly zero at the
default setting**. This is upstream issue
[#623](https://github.com/Rhizomatica/mercury/issues/623) (filed by
andreahaku, 2026-11-19), whose own measurements and a first reproduction
(seed 68, the master giving up 1.92 s before the peer listened at the floor)
are the starting point; the numbers below are from the two-FSM simulator, on
the branch's own harness.

## Upstream's fix

Upstream fixed #623 on `mercuryv2` — `car_recover_by_ms` (PRs
[#682](https://github.com/Rhizomatica/mercury/pull/682),
[#697](https://github.com/Rhizomatica/mercury/pull/697) and
[#698](https://github.com/Rhizomatica/mercury/pull/698)), which records the
moment the silence rule moved the control to the floor and waits out the
exchange from there. Those commits are **after the v1.9.26 tag**, so the
1.9.26 release still carries the race; `mercuryv2` itself does not.

This branch was written against v1.9.26 with its own, independent
implementation of the same fix (*The fix*, below). When the branch was
rebased onto upstream, the two were measured against each other with this
branch's harness, over 600 seeds on nvis W2 and 300 seeds on cliff:-9 W1 and
fade:-5 W1:

| build | race failures |
|---|---|
| v1.9.26, no fix | 9 of 600 (nvis W2) |
| upstream's `car_recover_by_ms` | **0** |
| this branch's `car_floor_recovery_ms` | **0** |

The two implementations agree on the outcome, so upstream's was kept and
this branch's dropped: the upstream one is the merged, reviewed one, and it
carries the model work (`specs/rungs/FloorSilence.tla`) and the regression
tests that go with it. The one behavioural difference is deliberate on
upstream's side and was accepted there: upstream's term is not gated on
something being in flight, so a vanished *idle* peer now ends at ~319 s
rather than under 300 s.

What is kept here is the evidence: this page, and the harness
(`tests/sim/watchdog_sweep.c`), which reproduces the race when the fix is
reverted and is green with it in place.

## The race, exactly

Three timers meet, and at the default `silence_fallback_s` = 150 s they meet
*at* the watchdog's mark:

| Timer | Value at the default | Where |
|---|---|---|
| `SILENT_MS` — control falls to the floor | 150 s after the last thing decoded | `car_on_tx_done` (`carousel.c`) |
| `S_FALLBACK_MS` — the peer binds the floor | 90 s (60 % of `SILENT_MS`) after decoding my last pre-switch frame | `s_heard_m` → `CAR_T_F` |
| `ARQ_CAR_PEER_LOST_MS` — the watchdog | **240 s** after the last thing heard | `car_lost_at` (`arq_fsm.c`) |

150 + 90 = **240 s exactly**. So the nominal watchdog expires at the very
moment the peer binds the floor: nothing is left for the exchange that
follows the bind. And the bind is not free — the exchange after it needs its
ask answered, which takes a floor round (40–50 s at the floor).

The chain is a chain, and the ordering is what makes it fragile:

1. I send a keydown. The peer decodes it (or not) — this is the last thing it
   hears from me, and it re-arms the peer's floor listen (`s_heard_m`).
2. `SILENT_MS` after that, my control falls to the floor (`car_on_tx_done`).
3. The peer binds the floor within `S_FALLBACK_MS` of decoding my step-1
   frame, `D_MFSK_MS` at the latest.
4. The exchange: a floor poll, answered, with the payload that was in flight.

The watchdog, meanwhile, counts 240 s from the last frame heard — a frame
that arrived *before* step 1. The watchdog's clock starts earlier than the
recovery's, and the recovery has four steps to it.

### The master's side (the #623 seed-68 shape)

Reproduced exactly in the simulator (seed 196, nvis, W2):

```
[  996980 ms] [A0AAA ] [carousel] nothing of the peer's decoded in 154 s: control at the floor
[ 1082630 ms] [A0AAA ] [arq-fsm] carousel: nothing from the peer in 240 s with data in flight — link lost
[ 1087130 ms] [B0BBB ] [carousel] rx: nothing from the peer in 90 s -- listening at the floor
```

A gives up at 1082.6 s. B binds the floor at 1087.1 s — **4.5 s too late**.
The FF never arrives and the session dies with it. The issue's own seed 68 is
the same shape, 1.92 s of margin.

### The callee's side (the same race, mirrored)

The other half is the same race seen from the other end, and the issue does
not name it: the **callee** binds the floor at `S_FALLBACK_MS` (90 s) while
the master is still above it, coming down only at `SILENT_MS` (150 s). The
gap between them is silent on both sides. On cliff:-9 (seed 19):

```
[  233820 ms] [B0BBB ] [carousel] rx: nothing from the peer in 90 s -- listening at the floor
[  376000 ms] [A0AAA ] [carousel] nothing of the peer's decoded in 106 s: control at the floor
[  383820 ms] [B0BBB ] [arq-fsm] carousel: nothing from the peer in 240 s with data in flight — link lost
```

B's watchdog expires at 383.8 s, **7.8 s after** the master finally came down
to the floor. B was waiting at the floor for a master that was still 142 s
away from joining it, and gave up 7.8 s after it arrived.

## The fix

This section describes **this branch's** implementation, written against
v1.9.26. It is kept for the record; the fix that ships is upstream's
`car_recover_by_ms` (see *Upstream's fix* above), which measures the same
race out. The four decisions below are the ones the measurements forced, and
upstream's implementation answers each of them too — by a different route.

The watchdog's deadline is extended to the end of the floor-recovery chain,
computed from the same clock the recovery runs on (`heard_ms`, the last thing
heard):

```c
uint64_t car_floor_recovery_ms(const car_t *c)
{
    if (!c || !c->io.pattern || !car_in_flight(c)) return 0;
    return c->heard_ms + SILENT_MS + D_MFSK_MS + S_FALLBACK_MS + car_drain_budget_ms(c);
}
```

and `car_lost_at` takes the later of the two deadlines:

```c
uint64_t at = sess->car_last_rx_ms + ARQ_CAR_PEER_LOST_MS;
uint64_t due = car_answer_due_ms(sess->car, at);
if (due > at) at = due;
uint64_t rec = car_floor_recovery_ms(sess->car);
return rec > at ? rec : at;
```

Four decisions inside that, each of which is a measurement or a constraint:

**Both ends wait the same chain.** The extension is not the master's alone.
The master's half of the race (giving up while the peer was one floor listen
from saving the session) and the callee's half (giving up while the master
was still above the floor) are the same race; fixing one and not the other
leaves the cliff:-9 failures untouched.

**The chain, not a constant.** `SILENT_MS + D_MFSK_MS + S_FALLBACK_MS +
car_drain_budget_ms(c)`: my control falls to the floor at `SILENT_MS`, the
peer's bind is at most `S_FALLBACK_MS` after it decodes my last pre-switch
frame plus `D_MFSK_MS` of airtime, and the exchange after the bind needs the
drain budget's exchanges (three at the rung in use) — the first of them
carries the poll whose answer is the payload in flight, the other two cover a
poll lost alone. `car_drain_budget_ms` is the same function the disconnect
path already uses for the same reason (a fixed 30 s dropped the last UUCP
reply at the floor, where one exchange takes 40–50 s).

**The answer-due cut stays at the nominal mark.** `car_answer_due_ms` (#547,
NW8L's IONOS MPD) extends the watchdog for an answer already on the air, and
that behaviour is untouched: a keydown keyed *after* the nominal mark still
cannot hold the session open by asking again and again. The floor-recovery
term is a fixed wall measured from the last thing heard, not a per-ask
extension, so it cannot be extended by asking.

**Zero without something to save.** The term is zero when the pattern io is
absent (the switch to the floor and the floor listen exist only with it) and
when nothing is in flight either way (`has_data(c) || c->peer_has_data`). The
idle case is #384's: a peer that vanished from an idle session must still end
the session on time. This matters, and it was found by measurement — the
first version of the gate used `car_is_idle()`, which is the master's own
idle flag on the master but a different notion on the callee, and it broke
`test_car_idle_peer_loss_disconnects` (the callee waited 393 s instead of
241 s for a peer that had gone). The uniform "something in flight either way"
is the same notion on both ends and leaves the idle case exactly as it was.

### What it costs

The price is patience with a peer that is genuinely gone, and only when
something is in flight:

| case | base | fix |
|---|---|---|
| peer vanishes, **100 B in flight** | gives up at **240.0 s** | gives up at **393.3 s** |
| peer vanishes, **idle** | gives up at **241.3 s** | gives up at **241.3 s** (unchanged) |

The idle case is unchanged, which is the point of the gate. The in-flight
case is 153 s longer — the recovery chain's length, and bounded: it does not
grow with the number of asks.

## Method

The instrument is new: `tests/sim/watchdog_sweep.c`, on the two-FSM
simulator (`tests/sim`), driving the **full FSM** (connect, the carousel,
the script, the teardown) rather than the carousel alone. `make -C tests
watchdog_sweep` builds it, `watchdog_sweep_trace` is its twin with the FSM
log.

```
./watchdog_sweep <seed> <channel> <w1|w2>
```

- **W1** is the callee's SID, the proposal, FS, a 300-byte message, FF and
  FQ; **W2** adds a message the other way. These are the scripts of #623.
- **Channels**: `nvis` (the mode-per table of `carousel_sim_channel` at
  rx SNR 10), `fade:<mean>:<doppler>`, `cliff:<snr>`.
- Half duplex with a 400 ms energy carrier sense, as #623's harness.
- The loss goes on **after** the connect, as `test_sim_fuzz` does it: the
  race under study is mid-session, and a CALL that cannot get through under
  the table would drown it out.
- The script's pacing: `CAR_TRIGGER=time` (the default) releases each side
  on a fixed clock, the way #623's own scripts pace
  (`B90/A85/B5/A300/B3/A3`); `CAR_TRIGGER=delivery` holds each side until
  the previous message has landed at its sender. **The two differ only where
  a message does not land**: `delivery` then stalls the whole exchange,
  `time` lets it run and the bytes arrive late or not at all. The tables
  below are the `time` pacing, the one comparable with the issue's.
- Environment: `CAR_SILENCE_S` (`arq:silence_fallback_s`), `CAR_HOST_DELAY_MS`
  (the application's reply delay), `CAR_LIMIT_S` (the session cap).

Exit codes: 0 = every scripted byte landed both ways; 1 = the session ended
without them; 3 = both ends were still up at the cap (a slow run, not a lost
one — the sweep's own deadline, as #623's).

The simulator is single-threaded by design (sans-io, deterministic), so the
sweeps were run with `xargs -P28` over seeds and give identical results
serially.

### A baseline that is not the baseline

The first sweep measured 43 failures in 400 seeds, and **they were not the
race**: seed 10 was a *connect* failure (`connect=FAIL`, a floor-listen at
757 s, no watchdog anywhere). Putting the loss after the connect, as above,
removed that whole class. After that, the true baseline on nvis W2 at 150 s
was **2 failures in 400 seeds** (0.5 %) — the same order as the issue's own
19/3000.

## Results

3,000 seeds per cell, base = upstream `mercuryv2` @ `855f3614` built with the
same harness, fix = the branch. **Failures** = the session ended without the
scripted bytes (the race); *slow* = both ends still up at the cap.

| cell | setting | base fails | **fix fails** | base slow | fix slow | base median | fix median | base mean | fix mean |
|---|---|---|---|---|---|---|---|---|---|
| nvis W1 | 110 | 0 | **0** | 5 | 5 | 744.4 s | 744.4 s | 828.0 s | 828.0 s |
| nvis W1 | 130 | 1 | **0** | 5 | 5 | 748.2 s | 748.4 s | 830.9 s | 831.0 s |
| nvis W1 | 150 | 2 | **0** | 5 | 5 | 745.8 s | 745.8 s | 830.5 s | 830.5 s |
| nvis W1 | 200 | 3 | **0** | 5 | 5 | 746.0 s | 746.6 s | 830.1 s | 830.3 s |
| **nvis W2** | 110 | 3 | **0** | 5 | 5 | 1051.4 s | 1051.4 s | 1126.1 s | 1126.4 s |
| **nvis W2** | 130 | 19 | **0** | 5 | 5 | 1052.6 s | 1052.8 s | 1130.4 s | 1131.2 s |
| **nvis W2** | 150 | **30** | **0** | 5 | 5 | 1054.2 s | 1054.6 s | 1129.6 s | 1130.2 s |
| **nvis W2** | 200 | 10 | **0** | 5 | 5 | 1055.0 s | 1055.0 s | 1128.9 s | 1128.8 s |
| **nvis W2, 500 ms host** | 110 | 1 | **0** | 5 | 5 | 1043.6 s | 1043.8 s | 1118.8 s | 1118.8 s |
| **nvis W2, 500 ms host** | 130 | 21 | **0** | 5 | 5 | 1043.8 s | 1044.8 s | 1117.4 s | 1118.3 s |
| **nvis W2, 500 ms host** | 150 | 22 | **0** | 5 | 5 | 1041.8 s | 1042.2 s | 1116.3 s | 1116.8 s |
| **nvis W2, 500 ms host** | 200 | 5 | **0** | 5 | 5 | 1041.2 s | 1041.2 s | 1115.4 s | 1115.5 s |
| fade:-5 W1 | 110 | 0 | **0** | 5 | 5 | 324.2 s | 324.2 s | 338.3 s | 338.3 s |
| fade:-5 W1 | 130 | 0 | **0** | 5 | 5 | 324.0 s | 324.0 s | 337.2 s | 337.2 s |
| fade:-5 W1 | 150 | 0 | **0** | 5 | 5 | 321.0 s | 321.0 s | 333.9 s | 333.9 s |
| fade:-5 W1 | 200 | 7 | **0** | 5 | 5 | 321.0 s | 321.4 s | 334.1 s | 334.6 s |
| fade:-5 W2 | 110 | 1 | **0** | 5 | 5 | 581.8 s | 581.8 s | 591.3 s | 591.3 s |
| fade:-5 W2 | 130 | 1 | **0** | 5 | 5 | 573.8 s | 573.8 s | 584.3 s | 584.4 s |
| fade:-5 W2 | 150 | 2 | **0** | 5 | 5 | 560.4 s | 560.6 s | 574.8 s | 575.0 s |
| fade:-5 W2 | 200 | 14 | **0** | 5 | 5 | 555.6 s | 556.8 s | 570.7 s | 572.3 s |
| fade:+3 W2 | 110 | 0 | **0** | 5 | 5 | 357.8 s | 357.8 s | 365.2 s | 365.2 s |
| fade:+3 W2 | 130 | 0 | **0** | 5 | 5 | 357.6 s | 357.6 s | 365.1 s | 365.1 s |
| fade:+3 W2 | 150 | 1 | **0** | 5 | 5 | 357.6 s | 357.6 s | 365.0 s | 365.1 s |
| fade:+3 W2 | 200 | 0 | **0** | 5 | 5 | 357.6 s | 357.6 s | 365.0 s | 365.0 s |
| cliff:-9 W1 | 110 | 9 | **2** | 3 | 3 | 421.8 s | 422.8 s | 442.2 s | 442.6 s |
| cliff:-9 W1 | 130 | 23 | **4** | 3 | 3 | 453.4 s | 453.8 s | 466.0 s | 467.1 s |
| cliff:-9 W1 | 150 | **133** | **3** | 3 | 3 | 478.6 s | 488.8 s | 490.0 s | 496.0 s |
| cliff:-9 W1 | 200 | **1410** | **1210** | 3 | 3 | 541.2 s | 551.8 s | 536.5 s | 552.7 s |

Reading it:

- **Every cell the race touches goes to zero.** The nvis W2 column is the
  issue's own shape (30 failures at 150 s on base, 0 with the fix) and the
  fade:-5 W1 cell matches the issue's 12@200. The 500 ms host delay (the
  application answering late) is the same: 22 → 0 at 150 s.
- **The median and the mean move by ≤ 0.5 s** everywhere except the cliff:-9
  cells, where the fix lets more runs finish (the median rises because the
  runs that used to die early now complete, taking their full time). No cell
  got slower.
- **cliff:-9 W1 improves but does not go to zero** (133 → 3 at 150 s). The
  residual is a *different* failure, and it is worth being precise about
  it — see below.

### The cliff:-9 residual is not the race

At cliff:-9 with `silence_fallback_s` = 200 s, 1210 of 3000 runs still fail
with the fix (1410 without it). Two measurements separate this from the
race:

1. **The watchdog is not the cause.** With the watchdog effectively disabled
   (the same tree, `ARQ_CAR_PEER_LOST_MS` raised to an hour), the same cell
   gives **0 failures in 1000 seeds** at both 150 s and 200 s. So at
   cliff:-9 the sessions *can* complete — the watchdog is what ends them.

2. **The master does not know the peer has data.** The trace (seed 1,
   `silence_fallback_s` = 200 s) shows the master's own bookkeeping at the
   moment of the give-up: `inflight=0 has_data=0 peer_has_data=0`. The
   master has queued nothing of its own and the peer's poll that would have
   said "I have data" never decoded, so the master believes the session is
   idle — and with nothing in flight the fix's term is zero, by design. The
   **callee** in the same trace has `inflight=1 has_data=1`: it is holding
   the payload, waiting for a master that has already gone.

So at cliff:-9 the session dies of a *lost poll*, not of the recovery racing
the watchdog: the master's last word was a poll that did not get through, so
it never learned there was anything to receive. The fix cannot help it —
there is no floor recovery to complete, because the master does not know a
recovery is needed. Closing that gap is a different change (the master would
have to learn of the peer's data without the peer's poll — the issue's
direction (2), threading the mlog's keydown start) and is deliberately not
in this fix.

Note that the cliff:-9 cell is also where the *silence setting* stops
scaling: at 200 s the silence rules themselves are longer than the watchdog,
so the "recovery" the watchdog is racing is a 200 s + 120 s chain. The fix
extends the watchdog by that chain, and it is still not enough, because the
master is idle by its own lights.

## Regression battery

With upstream's fix in place (this branch rebased onto `mercuryv2`):

| check | result |
|---|---|
| `make test` | **873 tests, 0 failures** (58 suites) |
| `tests/watchdog_sweep` (nvis W2, 600 seeds) | 0 race failures (seed 320 fails at the *connect*, on the unfixed base as well) |
| `tests/watchdog_sweep` (cliff:-9 W1, fade:-5 W1, 300 seeds each) | 0 failures |
| `test_car_idle_peer_loss_disconnects` (#384) | pass |
| `test_car_step_drop_watchdog_waits_for_the_floor_answer` | pass |
| `test_car_idle_lossy_link_stays_connected` | pass |

## What this does not fix

- **The cliff:-9 residual**, as measured above: the master that never learned
  the peer had data. Issue direction (2) (threading the mlog's keydown start
  so the master knows a transfer is coming without the poll) is the way in,
  and it is invasive.
- **A configuration where the two ends disagree on the silence setting.**
  `SILENT_MS` and `S_FALLBACK_MS` are read from the *local* setting
  (`arq:silence_fallback_s`, a global, so today they cannot disagree within
  one process — but two stations configured differently can). The chain
  assumes the peer's floor listen is armed within `S_FALLBACK_MS` of my last
  pre-switch frame; if the peer's setting is longer, its bind comes later
  than my term allows. **The scope of `S_FALLBACK_MS` is the master's
  setting here, not the peer's**, and the fix inherits that assumption. If
  the silence setting is raised much above the default on one side, the
  extension should scale with the *peer's* view too.
- **S-side watchdog scaling at `silence_fallback_s` ≳ 400 s.** Beyond that,
  the chain's own length exceeds the practical patience of a session; the
  fix's term is a wall, not a promise.

## Where the code is

The fix that ships is upstream's, in `mercuryv2`:

| file | what |
|---|---|
| `datalink_arq/carousel.c` | `car_recover_by_ms()` — the recovery bound, master and callee |
| `datalink_arq/arq_fsm.c` | `car_lost_at()` takes the later of the nominal mark and the recovery term |
| `specs/rungs/FloorSilence.tla` | the model of the race, and the mutant that breaks it |

What this branch adds is the evidence:

| file | what |
|---|---|
| `tests/sim/watchdog_sweep.c` | the harness: the full FSM over the #623 scripts (new) |
| `tests/Makefile` | the `watchdog_sweep` and `watchdog_sweep_trace` rules (new) |
| `docs/WATCHDOG-FLOOR-RECOVERY.md` | this page (new) |

Related: [CAROUSEL-SPEC.md](CAROUSEL-SPEC.md) §E2 (the watchdog) and §K8
(the silence rule), [CAROUSEL-TURNS.md](CAROUSEL-TURNS.md) (the floors),
[CAROUSEL-ARQ.md](CAROUSEL-ARQ.md) (the data link), and the simulator's own
[README](../tests/sim/README.md).
