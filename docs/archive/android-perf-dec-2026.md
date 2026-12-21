# Android performance, December 2026 (RP6, Adreno 740)

Moved out of `docs/STATE.md`. A Tiki race, interpolating at 120 Hz; logs
5-21 from the owner's Retroid Pocket 6. Kept as written then.

Interpolating (120 Hz, 1x): 120 fps most of a Tiki race; the busy
stretches (1100 draws) 82-111, and under 1.5x it holds blending off
5 s. GPU profile: not pixels (one-pixel draws saved ~2 ms of 10); per
draw work. The vertex pre-pass now runs one dispatch a program, not a
draw: busy stretches' pre-pass 3.1-3.9 ms -> 1.2-1.3, 90-114 fps there
and blending never held off in a Tiki race (3 times before). The
frame's uploads now go through one kept, cycled staging buffer (a new
one a frame cost ~5 ms of each game frame): busiest recording 615 ->
~350 ms a second, 18 of 22 windows at 120 fps, the lowest 92 (GPU
10.8 ms then: the dips left are the GPU's). Log lines every 5 s split
the recording (per draw, uploads, pre-pass). GPU profile modes 5 (one
triangle a draw) and 6 (no blending reads): each draw's own cost was
over half the main pass (2.7-3.3 of ~5 ms), so the pre-pass draws read
their records from a buffer by instance (vout_recs_up, after the
pre-pass) instead of a uniform push a draw: game-frame pass 5.4 -> 4.6
ms at ~1080 draws, owner: looks right. Left: two in three draws change
textures, and SDL then binds every descriptor set again (not ours to
change without reordering draws or patching SDL). Profile off (log
16): 26 of 34 windows at 120 fps, 111-119 in most busy ones; blending
held off twice, once at the race's start (pipelines made, the driver's
cache saved just before) and once at its busiest (1300 draws, pairing
8 ms a game frame). The dip's seconds (log 17, logged since a26d752):
GPU 64-69% busy at 550-615 MHz, the main thread half waiting -- the
clock not raised. In the RP6's highest performance mode (log 18) a
whole race at 120, blending never held off (at 1.5x too, log 19). README says so.
3x (log 20): held off 7 times, even in light scenes, GPU 60-80% busy
at 615-680 MHz -- the pictures' turn-taking (wait, record, draw) is
the limit there; the owner settled on 2x (not yet run). PurpleVK
(a Turnip variant, log 21, its first run, 3x): held off 3 times, not 7;
submitting 25-50 ms a second (stock 200-500), GPU 56-74% at 615 MHz. Not done:
submitting the scene before waiting for the window (overlap; the blend
would be predicted, not measured).

Later in the same session: identical vertex streams in a frame are
drawn from one copy (add_stream, checked byte for byte), and the
pre-pass keeps its transfer buffer, as the uploads do.
