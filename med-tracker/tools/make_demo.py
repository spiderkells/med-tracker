#!/usr/bin/env python3
"""Writes data/samples/{kick,snare,hat}.wav (synthesised, public domain) and data/songs/demo.medtxt."""
import math, os, random, struct, wave
here = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "data")
def wav(name, frames, rate=22050):
    with wave.open(os.path.join(here, "samples", name), "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(rate)
        w.writeframes(b"".join(struct.pack("<h", int(max(-1, min(1, x)) * 30000)) for x in frames))
r = 22050; random.seed(1)
kick, ph = [], 0.0
for i in range(int(r * .35)):
    t = i / r; f = 45 + 110 * math.exp(-t * 30); ph += 2 * math.pi * f / r
    kick.append(math.sin(ph) * math.exp(-t * 9))
snare = [(random.uniform(-1, 1) * .7 * math.exp(-i / r * 18) + math.sin(2 * math.pi * 190 * i / r) * .5 * math.exp(-i / r * 30)) for i in range(int(r * .25))]
hat, prev = [], 0.0
for i in range(int(r * .06)):
    n = random.uniform(-1, 1); hat.append((n - prev) * .6 * math.exp(-i / r * 70)); prev = n
wav("kick.wav", kick); wav("snare.wav", snare); wav("hat.wav", hat)

NAMES = ["C-", "C#", "D-", "D#", "E-", "F-", "F#", "G-", "G#", "A-", "A#", "B-"]
def n(name):  # "A-2" style passthrough helper
    return name
def block(num, tracks, lines, title, fill):
    rows = [[["---", "00", "0000"] for _ in range(tracks)] for _ in range(lines)]
    fill(rows)
    out = ['block %02X tracks %d lines %d "%s"' % (num, tracks, lines, title)]
    for i, row in enumerate(rows):
        out.append("%03d " % i + " | ".join(" ".join(c) for c in row))
    out.append("end")
    return out

bass = ["A-1", "A-1", "A-2", "A-1", "C-2", "A-1", "G-1", "G-2"]
chords = [("A-3", "0037"), ("F-3", "0047"), ("C-3", "0047"), ("G-3", "0047")]
def common(rows, lead):
    for l in range(64):
        if l % 16 in (0, 10): rows[l][0] = ["C-3", "07", "0000"]          # kick
        if l % 16 in (4, 12): rows[l][1] = ["C-3", "08", "0000"]          # snare
        if l % 2 == 0: rows[l][2] = ["C-3", "09", "0C%02X" % (0x30 if l % 4 == 0 else 0x18)]  # hats, accented
        if l % 4 == 0: rows[l][3] = [bass[(l // 4) % 8], "02", "0000"]    # saw bass
        if l % 4 == 2: rows[l][3] = ["^^^", "00", "0000"]
        if l % 16 == 0: c = chords[l // 16]; rows[l][4] = [c[0], "01", c[1]]   # arpeggio chord
        elif l % 16 < 12: rows[l][4] = ["---", "00", c[1]]                 # keep the arpeggio going (00xy each line)
        if lead and l % 8 == 0:
            rows[l][5] = [lead[(l // 8) % len(lead)], "03", "0000"]
            rows[l + 2][5] = ["---", "00", "0402" if l % 16 else "0122"] if l + 2 < 64 else rows[l + 2][5]
def b0(rows): common(rows, None)
def b1(rows): common(rows, ["E-4", "C-4", "D-4", "B-3", "C-4", "A-3", "G-3", "B-3"])
lines = ['# demo song for MED Tracker. Edit freely: see README for the format.',
         'song "demo"', "bpm 120", "tpl 6", "lpb 4",
         "instr 01 synth waves square,pulse volseq 50 46 42 38 34 30 26 -1 waveseq 0 1 -1 speed 3 4 name \"arp\"",
         "instr 02 synth waves saw volseq 60 54 48 42 -1 speed 2 1 decay 8 name \"bass\"",
         "instr 03 synth waves tri,sine volseq 56 56 52 48 44 40 36 32 -1 waveseq 0 1 -1 speed 4 8 name \"lead\"",
         'instr 07 sample "../samples/kick.wav" vol 64',
         'instr 08 sample "../samples/snare.wav" vol 56',
         'instr 09 sample "../samples/hat.wav" vol 64']
lines += block(0, 6, 64, "groove", b0) + block(1, 6, 64, "lead", b1)
lines.append("sequence 00 00 01 01")
open(os.path.join(here, "songs", "demo.medtxt"), "w").write("\n".join(lines) + "\n")
print("wrote demo")
