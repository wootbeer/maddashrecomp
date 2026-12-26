# Sound additions, December 2026

From Concept of Love's toolkit version (our own code; the logic ported, not
the files). All off by default, and the mixer's output is then bit-exact
with before (a host test mixing eight voices for stereo, mono, headphones
and 5.1). None has been heard in the game yet.

- **Deferred 3D settings**: held until CommitDeferredSettings, as Mad
  Dash's own library does (`docs/maddash-facts.md`). Not an option.
- **Night mode**: `mixer.c`. The middle (-27 dB) is a race's median second in the
  MDR_AUDIO_STATS line (Windows, the last 53 s of one race: -34 to -23.4,
  median -27.2, nothing clipped; the front end -20 to -24).
- **Head size**: `resize_ears`, `dsound_hle.c`. The delay reaches 37 of the
  delay line's 64 samples.
- **7.1**: the first six channels are 5.1's exactly. The toolkit mixes its
  sides at 0.707 and into LFE, as its own game's effects image treats the
  corner speakers. Mad Dash's image passes the corners at unity and sends
  nothing to LFE, so the sides do the same here.
- **Not taken: Windows spatial sound** (ISpatialAudioClient). It would feed
  the same 7.1 mix to eight static objects; Windows already spatialises a
  7.1 stream for headphones when Sonic, Atmos or DTS is switched on. It
  would be Windows-only code and could not be run here.
- **Nothing to do**: SetEG, SetLFO, cones, HF/obstruction/occlusion. No log
  has a "not implemented" line for them, and the game leaves every I3DL2
  source field but lRoom at 0.
