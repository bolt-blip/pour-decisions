#!/usr/bin/env python3
"""Makes the 10 Pour Decisions sound effects for the DFPlayer's SD card.

Output: <out>/mp3/0001.mp3 ... 0010.mp3  (copy the whole "mp3" folder onto the card)

  0001 boot jingle      0006 ding (Standard)
  0002 coin / slam      0007 laugh (The Bait)
  0003 slot spin        0008 game over (The Punisher)
  0004 pouring          0009 drumroll (Blind Mixology)
  0005 jackpot          0010 error buzz

Usage: pip install numpy;  needs ffmpeg.   python3 sounds/make_sounds.py <out folder>
"""
import subprocess
import sys
import tempfile
import wave
from pathlib import Path

import numpy as np

SR = 44100
rng = np.random.default_rng(7)


def t(sec):
    return np.arange(int(SR * sec)) / SR


def env(n, a=0.005, r=0.1):
    e = np.ones(n)
    na, nr = int(SR * a), int(SR * r)
    if na: e[:na] = np.linspace(0, 1, na)
    if nr: e[-nr:] *= np.linspace(1, 0, nr)
    return e


def hz(note):                      # MIDI note number -> frequency
    return 440 * 2 ** ((note - 69) / 12)


def bell(f, sec, decay=3.0):
    x = t(sec)
    s = (np.sin(2 * np.pi * f * x) + 0.5 * np.sin(2 * np.pi * 2.76 * f * x)
         + 0.25 * np.sin(2 * np.pi * 5.4 * f * x))
    return s * np.exp(-decay * x) * env(len(x), 0.002, 0.05)


def square(f, sec):
    x = t(sec)
    return np.sign(np.sin(2 * np.pi * f * x)) * 0.5


def place(out, s, at):
    i = int(at * SR)
    end = min(len(out), i + len(s))
    out[i:end] += s[:end - i]
    return out


def boot():
    out = np.zeros(int(SR * 1.8))
    for k, n in enumerate([60, 64, 67, 72, 76]):
        place(out, bell(hz(n), 1.2, 3.5) * 0.6, k * 0.12)
    return out


def coin():
    a = square(hz(83), 0.07) * env(int(SR * 0.07), 0.001, 0.01)
    b = square(hz(88), 0.3) * np.exp(-8 * t(0.3))
    return np.concatenate([a, b]) * 0.6


def spin():
    out = np.zeros(int(SR * 2.6))
    at, gap = 0.0, 0.035
    while at < 2.45:
        click = square(hz(84 + rng.integers(-3, 3)), 0.02) * np.exp(-200 * t(0.02))
        place(out, click * 0.7, at)
        at += gap
        gap *= 1.045                 # slows down like a reel
    return out


def pouring():
    n = int(SR * 2.2)
    noise = rng.standard_normal(n)
    k = np.ones(40) / 40
    gurgle = np.convolve(noise, k, mode="same") * 2.5
    out = gurgle * (0.6 + 0.4 * np.sin(2 * np.pi * 7 * t(2.2)))
    at = 0.05
    while at < 2.0:              # bubbles
        f = rng.uniform(500, 1100)
        x = t(0.06)
        place(out, np.sin(2 * np.pi * (f + 4000 * x) * x) * np.exp(-50 * x) * 0.5, at)
        at += rng.uniform(0.05, 0.16)
    return out * env(n, 0.05, 0.3) * 0.7


def jackpot():
    out = np.zeros(int(SR * 2.8))
    notes = [72, 76, 79, 84, 79, 84, 88]
    for k, n in enumerate(notes):
        tone = (square(hz(n), 0.22) * 0.5 + np.sin(2 * np.pi * hz(n) * t(0.22))) * env(int(SR * 0.22), 0.005, 0.05)
        place(out, tone * 0.45, k * 0.13)
    place(out, bell(hz(96), 1.6, 2.5) * 0.4, 0.95)
    for k in range(14):          # sparkle
        place(out, bell(hz(rng.integers(96, 108)), 0.3, 12) * 0.2, 1.0 + k * 0.1)
    return out


def ding():
    return bell(hz(81), 1.3, 2.8) * 0.8


def laugh():
    out = np.zeros(int(SR * 1.6))
    for k in range(5):
        f0 = 260 - k * 18
        x = t(0.17)
        voice = sum(np.sin(2 * np.pi * f0 * h * x) / h for h in range(1, 8))
        vowel = np.sin(2 * np.pi * 900 * x) * 0.3 + 1
        place(out, voice * vowel * env(len(x), 0.01, 0.06) * 0.35, k * 0.26)
    return out


def game_over():
    out = np.zeros(int(SR * 2.4))
    for k, n in enumerate([67, 66, 65]):
        x = t(0.42)
        place(out, np.sign(np.sin(2 * np.pi * hz(n - 12) * x)) * env(len(x), 0.01, 0.08) * 0.35, k * 0.45)
    x = t(1.0)
    f = hz(52) * (1 + 0.03 * np.sin(2 * np.pi * 6 * x))     # wobbling last note
    ph = 2 * np.pi * np.cumsum(f) / SR
    place(out, np.sign(np.sin(ph)) * env(len(x), 0.01, 0.4) * 0.35, 1.35)
    return out


def drumroll():
    n = int(SR * 2.6)
    out = np.zeros(n)
    at = 0.0
    while at < 2.1:
        hit = rng.standard_normal(int(SR * 0.05)) * np.exp(-60 * t(0.05))
        place(out, hit * (0.15 + 0.35 * at / 2.1), at)
        at += 0.045
    crash = rng.standard_normal(int(SR * 0.6)) * np.exp(-6 * t(0.6))
    place(out, crash * 0.5, 2.0)
    return out


def error():
    a = square(110, 0.22) * env(int(SR * 0.22), 0.002, 0.03)
    gap = np.zeros(int(SR * 0.08))
    return np.concatenate([a, gap, a]) * 0.6


SOUNDS = [boot, coin, spin, pouring, jackpot, ding, laugh, game_over, drumroll, error]


def main():
    out = Path(sys.argv[1] if len(sys.argv) > 1 else "sd-card") / "mp3"
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        for i, fn in enumerate(SOUNDS, 1):
            s = fn()
            s = s / max(1e-9, np.max(np.abs(s))) * 0.89          # same loudness for all
            pcm = (s * 32767).astype("<i2")
            w = Path(tmp) / f"{i:04d}.wav"
            with wave.open(str(w), "wb") as f:
                f.setnchannels(1); f.setsampwidth(2); f.setframerate(SR)
                f.writeframes(pcm.tobytes())
            subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-i", str(w), "-codec:a", "libmp3lame",
                            "-b:a", "128k", "-ar", "44100", "-map_metadata", "-1", "-id3v2_version", "0",
                            str(out / f"{i:04d}.mp3")], check=True)
            print(f"{i:04d}.mp3  {fn.__name__}")


if __name__ == "__main__":
    main()
