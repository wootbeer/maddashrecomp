#!/usr/bin/env python3
"""The 5.1 output's LFE low-pass (src/audio/mixer.c), and how it was chosen.

The Xbox sends 5.1 only through its AC-3 encoder (the EP DSP's program,
docs/gunvalkyrie-facts.md). Its stage 1 runs the LFE channel, before the
transform, through four cascaded direct-form-I biquads (P 0x4BF, 256
samples a block, with first-order error feedback), switched on by the
parameter block's word 10, which DirectSound leaves 1. That is the AC-3
standard's encoder note (A/52, 8.2.1.3): "The lfe channel should be
low-pass filtered at 120 Hz. A typical encoder would filter the lfe channel
with an 8th order elliptic filter with a cutoff frequency of 120 Hz."

The coefficients themselves are in the EP's Y memory at 0x800, which the
image never loads (no RAM there: the chip's ROM), so the ripple and stop
band are not known. This designs the standard's filter with 0.1 dB of pass
band ripple and 80 dB of stop band; its gain never rises above 0 dB.

Prints the second-order sections for mixer.c and the response. Needs scipy.
"""
import numpy as np
import scipy.signal as sg

FS, ORDER, CUTOFF, RP, RS = 48000, 8, 120.0, 0.1, 80.0

sos = sg.ellip(ORDER, RP, RS, CUTOFF, 'low', fs=FS, output='sos')
print('/* b0, b1, b2, a1, a2 (a0 = 1) */')
for s in sos:
    b0, b1, b2, _, a1, a2 = s
    print('    { %.17g, %.17g, %.17g, %.17g, %.17g },' % (b0, b1, b2, a1, a2))

w, h = sg.sosfreqz(sos, worN=1 << 16, fs=FS)
db = 20 * np.log10(np.abs(h) + 1e-30)
imp = sg.sosfilt(sos, np.r_[1.0, np.zeros(FS)])
print('peak gain %.4f dB, DC %.4f dB, -3 dB at %.1f Hz, -%g dB from %.1f Hz'
      % (db.max(), db[0], w[np.argmax(db < -3)], RS, w[np.argmax(db < -RS + 0.01)]))
print('step response peak %.3f; impulse response sum |h| %.3f'
      % (np.cumsum(imp).max(), np.abs(imp).sum()))
