# usage: make-test-tones.py <output-dir>
# Writes the stereo 48 kHz test tones used by the schedule sample.
import sys, wave
import numpy as np

SR = 48000
TONES = (("SegA", 440, 1.5), ("SegB", 660, 1.5), ("SegC", 880, 1.5),
         ("LongX", 330, 4.0), ("LongY", 550, 4.0))
LOOPS = (("StateCalm", 330, 5.0), ("StateTense", 550, 5.0))
for name, hz, seconds in TONES + LOOPS:
    n = int(SR * seconds)
    x = 0.4 * np.sin(2 * np.pi * hz * np.arange(n) / SR)
    env = np.ones(n)
    if (name, hz, seconds) in TONES:
        ramp = int(0.01 * SR)
        env[:ramp] = np.linspace(0, 1, ramp)
        env[-ramp:] = np.linspace(1, 0, ramp)
    pcm = (np.stack([x * env, x * env], 1) * 32767).astype("<i2")
    with wave.open(f"{sys.argv[1]}/{name}.wav", "wb") as w:
        w.setnchannels(2); w.setsampwidth(2); w.setframerate(SR)
        w.writeframes(pcm.tobytes())
