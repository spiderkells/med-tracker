// OctaMED SoundStudio-style tracker engine for MPC OS VST2 plugins.
// Host-agnostic: no VST/JUCE dependency, so it can be dropped into the
// sd88me plugin template's process() callback.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace med {

template <class T> inline T clampv(T v, T lo, T hi) { return v < lo ? lo : (v > hi ? hi : v); }

constexpr int kMaxTracks = 16;     // SoundStudio allows 64; 16 keeps MPC CPU headroom
constexpr int kMaxInstruments = 63; // same as OctaMED (01-3F)
constexpr int kNoteOff = 0x80;

// One cell in a block: note (0 = none, 1..96 = C-0..B-7, kNoteOff),
// instrument (0 = keep), command + data byte, exactly as in a MED block.
struct Cell {
    uint8_t note = 0, instr = 0, cmd = 0, data = 0;
};

// A block (pattern) has its own length and track count, as in OctaMED.
struct Block {
    std::string name;
    int tracks = 8;
    int lines = 64;
    std::vector<Cell> cells; // lines * tracks
    Block(int t = 8, int l = 64) : tracks(t), lines(l), cells(size_t(t) * l) {}
    Cell& at(int line, int track) { return cells[size_t(line) * tracks + track]; }
    const Cell& at(int line, int track) const { return cells[size_t(line) * tracks + track]; }
};

// SoundStudio "synthsound": a short looped waveform driven by
// volume and waveform sequences stepped at a set speed.
struct SynthSound {
    std::vector<std::vector<float>> waves; // each one cycle, any length
    std::vector<std::string> waveNames;  // sine, square, pulse, saw, tri, noise
    std::vector<int> volSeq;   // 0..64, -1 = end (hold last)
    std::vector<int> waveSeq;  // index into waves, -1 = end
    int volSpeed = 1, waveSpeed = 1; // ticks per step
};

struct Instrument {
    std::string name;
    enum Type { Sample, Synth } type = Sample;
    std::vector<float> data;   // mono sample data
    double rate = 22050.0;     // sample rate that plays at C-3 (MED's default)
    int loopStart = 0, loopLen = 0; // loopLen 0 = no loop
    int volume = 64;           // 0..64
    int transpose = 0;         // semitones
    int finetune = 0;          // -8..7
    int hold = 0, decay = 0;   // MED hold/decay (ticks, 0 = off)
    SynthSound synth;
};

struct Song {
    std::string name = "untitled";
    std::vector<Instrument> instruments; // index 0 == instrument 01
    std::vector<Block> blocks;
    std::vector<int> sequence;           // playlist of block numbers
    int tempoBpm = 125;                  // MED BPM mode
    int ticksPerLine = 6;                // "secondary tempo"
    int linesPerBeat = 4;
    int trackVol[kMaxTracks];
    bool trackMute[kMaxTracks];
    int masterVol = 64;
    Song() { for (int i = 0; i < kMaxTracks; ++i) { trackVol[i] = 64; trackMute[i] = false; } }
};

class Engine {
public:
    void setSampleRate(double sr) { sr_ = sr; }
    void setSong(const Song* s) { song_ = s; reset(); }
    void reset();

    // Transport. When syncToHost is on, the MPC's tempo and play/stop drive
    // the tracker, and position follows the host's beat position.
    void play(int seqPos = 0, int line = 0);
    void stop();
    bool playing() const { return playing_; }
    void setHostTempo(double bpm) { hostBpm_ = bpm; }
    void setTempo(int bpm) { bpm_ = bpm; }
    bool syncToHost = true;

    // Pad / keyboard audition (MIDI note -> instrument on a free voice).
    void noteOn(int midiNote, int velocity, int instrument);
    void noteOff(int midiNote);

    // Render stereo audio (adds nothing to input; overwrites outL/outR).
    void process(float* outL, float* outR, int frames);

    int seqPos() const { return seqPos_; }
    int line() const { return line_; }

    // Song-position sync: place the playhead at an absolute line count from the
    // song start (sequence walked in order, jumps ignored), and read it back.
    void locate(double absLine);
    double absPos() const { return startAbs_ + linesPlayed_ + double(tickInLine_) / ticksPerLine_; }
    void retrigger() { if (playing_) startLine(); }

private:
    struct Voice {
        const Instrument* ins = nullptr;
        bool active = false;
        double pos = 0, step = 0;
        int period = 0;          // note in 1/16 semitone units (for slides)
        int targetPeriod = 0, portaSpeed = 0;
        int vol = 64, baseNote = 0;
        int arp = 0, vibSpeed = 0, vibDepth = 0, vibPhase = 0;
        int volSlide = 0, slide = 0;
        int ticksSinceNote = 0, holdLeft = 0;
        bool released = false;
        int synthVolIdx = 0, synthWaveIdx = 0, synthVol = 64;
        int delayTicks = -1; Cell pending{}; // note delay
        int midiNote = -1; float pan = 0.5f;
    };

    void startLine();
    void tick();
    void tickAuditionOnly();
    void triggerNote(Voice& v, int note, int instr);
    void updatePitch(Voice& v, int extra);
    float renderVoice(Voice& v);

    const Song* song_ = nullptr;
    double sr_ = 44100.0, hostBpm_ = 0;
    bool playing_ = false;
    int seqPos_ = 0, line_ = 0, tickInLine_ = 0;
    double samplesToTick_ = 0;
    int ticksPerLine_ = 6, bpm_ = 125;
    int breakTo_ = -1, jumpTo_ = -1;
    double startAbs_ = 0, linesPlayed_ = 0;
    int lastInstr_[kMaxTracks] = {};
    Voice voices_[kMaxTracks];
    Voice audition_[8];
};

// Plain-text song format (.medtxt) so songs can be edited on a computer
// and loaded from the MPC's SD card. See README for the syntax.
// baseDir: where relative sample paths in the song are looked up.
bool loadSongText(const std::string& text, Song& out, std::string& err, const std::string& baseDir = "");
std::vector<float> makeWave(const std::string& name, int len = 32);
std::string saveSongText(const Song& s);
bool loadWav(const std::string& path, Instrument& ins, std::string& err);

} // namespace med
