# State to December 2026: finished work

Moved out of `docs/STATE.md` once it was done and confirmed on Windows.
Kept as written then; addresses are Mad Dash's.

## Frame interpolation, widescreen, menus, cheats, Skip logos

Frame interpolation: blends 3D in races only (menus and all 2D shown
as drawn). Fixed: a frame taken from ready was not held while the main
loop waited for pairing, and the game thread recorded over it (crashes
in pair_constants/match_frames, flicker at Tiki Village's huts;
held_taken, pool 10). Per-vertex guard (blendable: finite, same side,
w within 4x, under half a screen). Pictures with draws left out while
pipelines are made (fs_wait) keep the last complete one, up to 100 ms
(frame_alt, no MSAA). pair_constants (water, shadow volumes by
constants) off behind MDR_PAIR_CONSTS=1: it found nothing and cost most
of the pairing at the huts; pair_twins instead gives an unpartnered
program draw a partnered one's exact constants (terrain coming into
view: the King's seams). Alike groups pair up to 1024 (terrain ~485
pieces), shortlisted by a raw-corner index; 144 fps by the King's lava
at 6x (pairing up to 13 ms, the shortlist's particle scans 5 ms of it).
Pacing behind readiness on (MDR_PACE=0). Cheats page (src/guest/
unlocks.c): characters and levels, natives answered yes, save only read.
Widescreen: cameras widened at construction, 2D squeezed back
(menus wide, as the owner prefers; 4:3 menus were tried, a904f4a).
Menu text placed through the camera (queued immediate-mode quads, End ->
0x1ED0F5 from 0x121F7C) is narrowed about its anchor: rows_anchor for
multi-line draws, line_anchor (shared left/right edges across the
frame) for single lines; text on a fixed 2D box (on_box, the save popup)
is squeezed as any 2D. Text the scripts place by a fixed position
(0x85570, not 0x85590's projection) is squeezed too: the level
select's description, best time, RANDOM (MDR_TEXT_LOG=1 lists all). Interpolation: menus not blended at all (race flag
per frame), race 2D never paired. Skip logos (src/guest/logos.c): A
pressed while the boot movie list (0xA49F0) plays Eidos/CD_Logo. HUD Edges moves the
top-left group only, in races (progress line, a 512 x 8 texture).
Water and shadow volumes (rebuilt each frame) blend by constants: the
pre-pass runs them twice (vout_alt). Scissors: the NV2A window clip.

## Reverb

The game's reverb is the mixer's I3DL2 reverb (Orta Recomp's), fed by
SetI3DL2Listener from the game's preset table and each sound's I3DL2 room
level; the DSP image is accepted, not run. Facts in
`docs/maddash-facts.md`. Heard fine at Tiki Village (Cave environment).

## HUD Edges: the item globe at the countdown and "You win"

The item globe went back to the middle at each countdown figure and at
"You win": the figure, drawn large off to the left, lay over it and
over_wide kept it with it; now its middle must be on a piece that
reaches across the view's middle (confirmed on Windows; "d3d: HUD
edges, frame N" lines say why a top-left piece stays in the middle).
