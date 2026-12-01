# usage: make-placeholder-rain.py <output.wav>
# Writes a seamless 12 s stereo 48 kHz noise loop that stands in for rain.
import sys, wave
import numpy as np

SR = 48000
N = SR * 12
rng = np.random.default_rng(20261129)
freqs = np.fft.rfftfreq(N, 1 / SR)
log_f = np.log10(np.maximum(freqs, 1))


def band():
    spectrum = rng.standard_normal(len(freqs)) + 1j * rng.standard_normal(len(freqs))
    shape = np.exp(-((log_f - np.log10(3500)) ** 2) / (2 * 0.42 ** 2))
    shape += 0.25 * np.exp(-((log_f - np.log10(350)) ** 2) / (2 * 0.3 ** 2))
    shape[freqs < 60] = 0
    signal = np.fft.irfft(spectrum * shape, N)
    return signal / np.max(np.abs(signal))


phase = 2 * np.pi * np.arange(N) / N
gain = 1 + 0.12 * np.sin(3 * phase) + 0.06 * np.sin(7 * phase + 1.3)
stereo = np.stack([band() * gain, band() * gain], 1) * 0.35
pcm = (np.clip(stereo, -1, 1) * 32767).astype("<i2")
with wave.open(sys.argv[1], "wb") as w:
    w.setnchannels(2); w.setsampwidth(2); w.setframerate(SR)
    w.writeframes(pcm.tobytes())
