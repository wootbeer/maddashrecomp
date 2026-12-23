# Loons Recomp's two fixes, tried on Mad Dash (December 2026)

Both came from Loons Recomp's commit 31b5450. Neither is needed here, so
neither was taken. Read from the code and from regenerating; not run with
the game's data.

## Lost function starts and gap loops (its xboxrecomp patch 0051)

Applied on our 51 patches and regenerated: unresolved stubs 61 -> 46, the
disassembler's tests pass. The 15 recovered targets cannot be reached:

- 13 are loop bodies in game code (0x00019743, 0x0001AD94, 0x0001C1C0,
  0x0001D1D0, 0x0001D790, 0x0001D9A0, 0x0001FBA0, 0x0004BAE5, 0x0004C016,
  0x0004C175, 0x0004C4A0, 0x000F1555, 0x000F1580). Each function that holds
  one already had the whole loop. The stubs were called only from extra
  pieces cut at addresses found in number tables in .rdata (0x002A3C24 to
  0x002A7044: neighbouring values lie below the image or inside
  instructions), not pointers.
- 2 are the C runtime's "result is 0" ends of exp/pow (0x001FA0BA,
  0x001FC250). Nothing refers to that exp/pow table (0x00305C84).

The 46 left are data read as code: switch tables after a function, vertex
programs (0x001F34D0 to 0x001F4480), D3DX, DSOUND and XPP tables and
strings. No real code among them. Logs of real runs have no `[ICALL]`
lines.

Take the patch if a log ever shows an `[ICALL] Failed` line or a new seed
brings a stub in real code.

## Texture stage enable (CONTROL0 bit 30)

See `docs/maddash-facts.md`, "Drawing": the game never turns a stage off,
and our copy of CONTROL0 misses the write that turns it on.
