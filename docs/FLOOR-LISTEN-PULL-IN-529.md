# S's floor-listen pull-in — a #529 study that fires nowhere

**Status:** investigation complete; **no code change merged, and none
proposed.** This is the record of a negative result: the rule was built,
measured, gated, and then found to have nothing left to do. The branch
`fix/floor-fallback-s-derived` @ `0c813222` (one commit on `mercuryv2` @
`653d4669`, knob `CAR_S_FB` **off** by default) is kept as the artifact for
this write-up.

Upstream issue: [#529](https://github.com/Rhizomatica/mercury/issues/529) --
**closed 2026-12-01 as fixed by
[#578](https://github.com/Rhizomatica/mercury/pull/578)** ("one blind floor
round after an unconfirmed fall-back, then ask"), which shipped in 1.9.25.
The issue's own thread is where the discussion lives (the summary of the
measurements is in
[the issue comment](https://github.com/Rhizomatica/mercury/issues/529#issuecomment-7053603913));
this page is the durable form of the same findings. The closure records
that the *upstream* half is fixed; this page is the receipt for the half
that was left alone.

## Question

#529 is the callee's blind spot: S answers M, and M does not hear it. S then
waits out its whole `S_FALLBACK_MS` (90 s at the default setting) with its
listening bound above the floor, while M — whose keydown was the last thing
on the air — takes the silence for an unanswered ask, falls back to its last
good rung, and only reaches the floor much later. The session is then two
timers out of step, and on air the exchange took ~118 s longer than it
should have (VE4KLM↔K7EK, 2026-11-08).

The proposal on the table: when S's answer went out and nothing of M's came
back, S should **pull its floor listen in** — bind the floor early instead
of waiting out the silence.

## What was built

`CAR_S_FB` (default off) pulls S's floor listen (`CAR_T_F`) in at the
anchor's close, when the anchor had S speak to M and nothing of M's has come
back since M's own keydown ended. The window is **derived per exchange**, not
a constant: M decodes S's keydown end at the latest `D_MFSK_MS` after it
ends, keeps clear of S's anchor's slots (they have passed — the rule runs at
the close), waits its guard, and keys its answer on the rung S confirmed, at
most its keydown cap of frames, lead and tail in:

```c
D_MFSK_MS + TURN_G_MS + s_round_ms(c, c->s_prev_lv, peer_keydown_cap(c, c->s_prev_lv)) + TURN_G_MS
```

33 s in the measured case.

## Measurements

### A fixed 45 s window regresses, and the derived window does not converge

On nvis two-way, 8 KB, `CAR_LIMIT_S=7200`, the four check seeds (base =
current trunk, no rule):

| seed | trunk | `CAR_S_FB` 45 s | derived window |
|---|---|---|---|
| 1 | 3628 s | 4312 s (+684) | 3988 s (+360) |
| 8 | 3234 s | 3621 s (+387) | 2752 s (−482) |
| 9 | 3199 s | 3067 s (−132) | 4421 s (+1222) |
| 12 | 3115 s | 3243 s (+128) | 3492 s (+377) |

The fixed window makes three of the four seeds **slower**. The derived window
is better on two and much worse on one — seed 9, in the opposite direction
from the fixed one. It does not converge: no window length is right.

The same shape was measured on the 1.9.22-era trunk that opened the issue
(+1348/+808/+629/+2189 with the fixed window); the numbers are smaller now
because #578 changed the dynamics, not because the rule got better.

### Why no window can be right

The trace (seed 9, derived window, `CAR_TRACE=1`): 122 pulls, 14 landings. A
landing at 1340 s is followed by M's `no answer on lv=4 -- back to lv=3` at
1363 s — **the rung mismatch this rule was meant to fix, created by it.**

At the anchor's close, three situations look identical to S:

- M fell to the floor and is keying blind rounds;
- M is stepping rungs and its answer was merely lost;
- M's answer is still to come.

Every latency window conflates them, so none can be right in all three. That
is the answer to the open question on the issue, and it is a negative one.

### The one signal that does separate them

S's own reading of M. Below the control-deaf band (`CTL_DEAF_ON_DB`), M's
DATAC16 REQ cannot re-anchor S either (#578's REQ decodes here whatever S's
payload bind, but only while the control mode is above the floor), and the
floor is genuinely the only thing left that hears either of them.

Gating the pull-in on that:

- nvis two-way, the four check seeds: **exactly trunk**, 0 s delta each;
- and the rule never fires anywhere: **0 pulls** across step:5:-14,
  step:10:-12, step:0:-9, fade:-5:0.5, fade:-9:0.5, cliff:-7, cliff:-9,
  cliff:-11, asym:-6:14 (two seeds each, bidir, plus the nvis four).

With #578 merged, M's post-fall-back REQ re-anchors S through the control
decoder whatever S's payload bind is — that is #578's point — so an early
floor bind buys no re-synchronisation at all. It only puts S's own answers on
13.5 s floor frames and drags M down with it while M legitimately steps
rungs.

## Verdict

**The rule is parked, and no PR is proposed.** On the evidence, #578 plus the
combined model covers everything the simulator can reach of #529, and the
S-side rule has nothing left to do in it. The issue was closed on 2026-12-01
as fixed by #578, which is this verdict upstream.

The corner it could ever cover — M's DATAC16 REQ also lost at about −6 dB —
is the on-air question the issue thread already carries. If that ever shows
in a field log, the branch has the knob, the derived window and the gate
ready to revisit the same day.

The corner is also **not reachable in the simulator**: by the time S's
reading is that low, the rung state has been unwound by the rules already in
the tree (the 90 s silence, the control-deaf flow, M's REQ).

## Note on the replay

The #529 replay itself is down to 37.9 s, against the 417.9 s of the
1.9.22-era code that opened the issue — that is the tree's work since, not
this rule's.

## Where the code is

| file | what |
|---|---|
| `datalink_arq/carousel.c` | `car_set_s_fallback()`, `car_set_s_fallback_ms()`, `s_fb_window_ms()`, the pull-in in `s_slot()` |
| `datalink_arq/carousel.h` | the two setters |
| `tests/sim/carousel_sim.c`, `tests/sim/test_carousel.c` | the knob and the pin |

Branch: `fix/floor-fallback-s-derived` @ `0c813222`. **No PR.** The knob is
off by default; nothing on trunk depends on it.

Related: [CAROUSEL-SPEC.md](CAROUSEL-SPEC.md) §K8 (the silence rule) and the
floors, [CAROUSEL-TURNS.md](CAROUSEL-TURNS.md), and the simulator's own
[README](../tests/sim/README.md).
