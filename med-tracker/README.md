# MED Tracker for MPC

An OctaMED SoundStudio-style tracker that runs as a plugin inside MPC OS standalone (Gen1: MPC Live, Live II, One, X, Key, and
the Force). It plays its own instruments (WAV samples and SoundStudio-style synth sounds) from blocks of tracker lines, follows
the MPC's tempo, play/stop and loops, and lets you write notes from the pads.

Built on the [open-mpc toolchain](https://github.com/open-mpc/mpc-vst-plugins) (its VST2 wrapper, skin builder and release
workflow). Not affiliated with OctaMED, RBF Software or Akai/inMusic.

**Status: tested offline only.** The engine, the plugin glue and the screen pass the toolchain's host test and this repo's own
functional test (`vst/test.sh`), but it has not run on an MPC yet. Save your project before trying it.

## Build

The MPC needs an ARM build, made in Docker. Easiest is GitHub Actions, no setup on your computer:

1. Put this folder in a GitHub repository of your own.
2. **Actions** tab → **Release** → **Run workflow**, enter a version (e.g. `0.1.0`). Leave **dry run** ticked for a first try.
3. Download the zip from the run's artifacts (or, without dry run, from the draft release).

On a computer with Docker instead: `MPC_VST=/path/to/mpc-vst-plugins vst/build.sh` (`git clone --recursive` that repo first).

## Install (MPC OS 3.10.1 or later)

1. Preferences → Enhancements: turn on **Enable Enhancements** and **External Plugin Support**.
2. Unzip, and copy the folder inside `portable/` (`community - VST - MED Tracker`) into a folder named `VST2 Plugins` at the
   root of your SD card or USB drive. Restart the MPC.
3. Add **MED Tracker** to a track (plugin browser → External VST Plugins). It plays the demo song when you press PLAY.

The plugin's own files live in its folder: `data/songs/*.medtxt` (songs) and `data/samples/` (WAVs for the sample browser).
To browse your own sample folders, list them one per line in `data/sample_dirs.txt`, e.g. `/media/MPC-SD/Samples/Drums`.

## Pages

**TRACKER**: the pattern, 9 lines × 8 tracks, centred on the current line (`>`). VIEW flips to tracks 9-16.

| Control | What it does |
|---|---|
| LINE / TRACK | the edit cursor |
| INSTR | the instrument for pad entry and pad playing |
| EDIT | on: pads write notes at the cursor (shown in `[ ]`), then the cursor moves down by STEP. While the MPC plays, notes go on the playing line (live recording) |
| NOTE± OCT± | change the note under the cursor |
| OFF | write a note-off (`^^^`) |
| CLEAR / INS / DEL | clear the cell; insert or delete a line in this track (the rest shifts) |
| CMD / DATA | the cell's command and its data byte (hex), see the table below |

**SONG**: pick a song file and LOAD it; SAVE writes it back (a new song gets `song_NN.medtxt`); NEW starts an empty one.
SYNC **MPC** follows the MPC's tempo, play/stop and loop points; **FREE** runs on its own tempo with PLAY. PADS **NOTES** plays
the current instrument chromatically (MIDI C4 = C-3); **DRUMS** makes pad *n* play instrument *n*, one-shot, like a drum
program. ARRANGE: step through the sequence, add an empty block or a copy of this one after it, or add a track to this block.
SAMPLES: pick a WAV and ASSIGN it to the current instrument.

**MIX**: mute tracks 1-16.

Unsaved edits are kept in the MPC project, so they come back when you reopen it, but press SAVE to keep them in the song file.

## Song format (`.medtxt`)

Plain text, so songs can be written and edited on a computer too.

```
song "demo"
bpm 120          # tempo in MPC FREE mode (SYNC MPC uses the MPC's tempo)
tpl 6            # ticks per line ("secondary tempo")
lpb 4            # lines per beat
instr 07 sample "../samples/kick.wav" vol 64 loop 0 0 transpose 0 finetune 0 hold 0 decay 0
instr 01 synth waves square,pulse volseq 50 46 42 -1 waveseq 0 1 -1 speed 3 4 decay 4 name "arp"
block 00 tracks 6 lines 64 "groove"
000 C-3 07 0000 | --- 00 0000 | A-3 01 0037 | ...
...
end
sequence 00 00 01 01
```

- Each row is one line; cells are `NOTE INSTR CMDDATA` separated by `|`. `---` no note, `^^^` note-off. The line number at the
  start is optional. A block has 1-16 tracks and 1-256 lines.
- Sample paths are relative to the song's folder, or absolute (`/media/...`). A missing WAV loads as a silent instrument.
- Synth sounds: `waves` (sine, square, pulse, saw, tri, noise), a volume sequence (0-64) and a waveform sequence, each ending at
  `-1`, stepped every `speed` ticks (volume, waveform).
- `hold` (ticks) releases a note by itself; `decay` (volume per tick) fades it after release, else a release cuts it.

## Commands

| Cmd | Name | Data |
|---|---|---|
| 00 | arpeggio | `xy`: note, +x, +y semitones each tick |
| 01 / 02 | slide up / down | speed |
| 03 | portamento to note | speed (00 keeps the last) |
| 04 | vibrato | `xy`: speed x, depth y |
| 05 | portamento + volume slide | `x0` up, `0y` down |
| 06 | vibrato + volume slide | `x0` up, `0y` down |
| 08 | hold | `x`: hold ticks |
| 09 | secondary tempo | ticks per line 01-20 |
| 0A / 0D | volume slide | `x0` up, `0y` down |
| 0B | position jump | sequence position |
| 0C | set volume | 00-40 |
| 0F | misc | 00 block break, 01-F0 tempo (BPM, FREE mode), FE stop, FF note off |
| 11 / 12 | fine slide up / down | amount |
| 19 | sample offset | × 256 frames |
| 1A / 1B | fine volume up / down | amount |
| 1D | block break to line | line |
| 1F | note delay | `x0`: delay x ticks |

## Limits (this version)

- 16 tracks per block (SoundStudio allows 64), 63 instruments, mono samples (stereo WAVs are mixed down).
- It plays its own sounds: it does not reach into the MPC's own programs. (The toolchain can drive other MPC tracks through a MIDI
  port; that would be a later version.)
- No text entry on the MPC, so song and block names are set in the `.medtxt` file.
- Readouts refresh about 10 times a second, so the pattern view steps rather than scrolls smoothly at fast tempos.

## Develop

`vst/test.sh` (with `MPC_VST` set) runs the toolchain's VST2 host test under ASan and `test/med_test.cpp`, which loads the
demo, plays it under a simulated MPC transport (loops, jumps, tempo changes), edits from the pads, saves, reloads and restores a
project chunk. `tools/make_demo.py` regenerates the demo song and its drum samples.
