#include "med_engine.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace med {

static constexpr int kC3 = 37;       // note number of C-3 (C-0 == 1)
static constexpr double kSynthC3 = 261.6256;

// ---------------------------------------------------------------- transport
void Engine::reset() {
    playing_ = false;
    seqPos_ = line_ = tickInLine_ = 0;
    samplesToTick_ = 0;
    breakTo_ = jumpTo_ = -1;
    for (auto& v : voices_) v = Voice{};
    for (auto& v : audition_) v = Voice{};
    for (auto& i : lastInstr_) i = 0;
    if (song_) { ticksPerLine_ = song_->ticksPerLine; bpm_ = song_->tempoBpm; }
    for (int t = 0; t < kMaxTracks; ++t)
        voices_[t].pan = (t % 4 == 0 || t % 4 == 3) ? 0.3f : 0.7f; // Amiga LRRL
}

void Engine::play(int seqPos, int line) {
    if (!song_ || song_->sequence.empty()) return;
    seqPos_ = clampv(seqPos, 0, int(song_->sequence.size()) - 1);
    line_ = line; tickInLine_ = 0; samplesToTick_ = 0;
    startAbs_ = 0; linesPlayed_ = 0;
    playing_ = true;
    startLine();
}

void Engine::locate(double absLine) {
    if (!song_ || song_->sequence.empty()) return;
    long total = 0;
    for (int b : song_->sequence) total += song_->blocks[b].lines;
    if (total <= 0) return;
    long whole = long(std::floor(absLine));
    long inSong = ((whole % total) + total) % total;
    int pos = 0;
    while (inSong >= song_->blocks[song_->sequence[pos]].lines) {
        inSong -= song_->blocks[song_->sequence[pos]].lines; ++pos;
    }
    for (auto& v : voices_) v.active = false;
    play(pos, int(inSong));
    startAbs_ = double(whole);
    linesPlayed_ = 0;
    tickInLine_ = int((absLine - whole) * ticksPerLine_);
    samplesToTick_ = 0;
}

void Engine::stop() {
    playing_ = false;
    for (auto& v : voices_) v.released = true, v.active = false;
}

// ---------------------------------------------------------------- pitch
void Engine::updatePitch(Voice& v, int extra) {
    if (!v.ins) return;
    // period is in 1/16 semitones, relative to C-0
    double semis = (v.period + extra) / 16.0 - (kC3 - 1) + v.ins->transpose;
    double ratio = std::pow(2.0, semis / 12.0);
    if (v.ins->type == Instrument::Sample)
        v.step = v.ins->rate / sr_ * ratio;
    else {
        int w = v.ins->synth.waveSeq.empty() ? 0 : v.ins->synth.waveSeq[0];
        size_t len = v.ins->synth.waves.empty() ? 32 : v.ins->synth.waves[std::max(0, w)].size();
        v.step = len * kSynthC3 * ratio / sr_;
    }
}

void Engine::triggerNote(Voice& v, int note, int instr) {
    if (!song_ || instr < 1 || instr > int(song_->instruments.size())) return;
    v.ins = &song_->instruments[instr - 1];
    v.active = true; v.released = false;
    v.pos = 0;
    v.baseNote = note;
    v.period = (note - 1) * 16 + v.ins->finetune * 2;
    v.vol = v.ins->volume;
    v.ticksSinceNote = 0;
    v.holdLeft = v.ins->hold;
    v.synthVolIdx = v.synthWaveIdx = 0;
    v.synthVol = 64;
    updatePitch(v, 0);
}

// ---------------------------------------------------------------- sequencing
void Engine::startLine() {
    const Block& b = song_->blocks[song_->sequence[seqPos_]];
    if (line_ >= b.lines) line_ = 0;
    int nt = std::min(b.tracks, kMaxTracks);
    for (int t = 0; t < nt; ++t) {
        const Cell& c = b.at(line_, t);
        Voice& v = voices_[t];
        v.arp = v.slide = v.volSlide = 0; v.vibDepth = 0;
        if (c.instr) lastInstr_[t] = c.instr;

        bool porta = (c.cmd == 0x03 || c.cmd == 0x05);
        if (c.cmd == 0x1F && (c.data >> 4)) { v.delayTicks = c.data >> 4; v.pending = c; continue; }
        if (c.note == kNoteOff) { v.released = true; v.holdLeft = 0; }
        else if (c.note) {
            if (porta && v.active) v.targetPeriod = (c.note - 1) * 16 + (v.ins ? v.ins->finetune * 2 : 0);
            else triggerNote(v, c.note, lastInstr_[t]);
        } else if (c.instr && v.ins) {
            v.vol = song_->instruments[c.instr - 1].volume; // instrument alone resets volume, as MED
        }

        uint8_t d = c.data, hi = d >> 4, lo = d & 15;
        switch (c.cmd) {
        case 0x00: v.arp = d; break;
        case 0x01: v.slide = -d; break;
        case 0x02: v.slide = d; break;
        case 0x03: if (d) v.portaSpeed = d; break;
        case 0x04: if (hi) v.vibSpeed = hi; if (lo) v.vibDepth = lo; else v.vibDepth = 1; break;
        case 0x05: v.volSlide = hi ? hi : -lo; break;
        case 0x06: v.vibDepth = std::max(1, v.vibDepth); v.volSlide = hi ? hi : -lo; break;
        case 0x08: if (v.ins) { v.holdLeft = hi; } break;
        case 0x09: if (d) ticksPerLine_ = clampv<int>(d, 1, 32); break;
        case 0x0A: case 0x0D: v.volSlide = hi ? hi : -lo; break;
        case 0x0B: jumpTo_ = d; break;
        case 0x0C: v.vol = std::min<int>(d, 64); break;
        case 0x0F:
            if (d == 0x00) breakTo_ = 0;
            else if (d <= 0xF0) bpm_ = d;
            else if (d == 0xFE) playing_ = false;
            else if (d == 0xFF) v.released = true, v.active = false;
            break;
        case 0x11: v.period -= d; updatePitch(v, 0); break;
        case 0x12: v.period += d; updatePitch(v, 0); break;
        case 0x19: if (v.ins) v.pos = std::min<double>(d * 256.0, std::max<size_t>(1, v.ins->data.size()) - 1); break;
        case 0x1A: v.vol = std::min(64, v.vol + d); break;
        case 0x1B: v.vol = std::max(0, v.vol - d); break;
        case 0x1D: breakTo_ = d; break;
        default: break;
        }
    }
}

void Engine::tick() {
    if (!playing_) { tickAuditionOnly(); return; }
    // per-tick effects
    for (int t = 0; t < kMaxTracks; ++t) {
        Voice& v = voices_[t];
        if (v.delayTicks >= 0) {
            if (tickInLine_ == v.delayTicks) {
                if (v.pending.note) triggerNote(v, v.pending.note, lastInstr_[t]);
                v.delayTicks = -1;
            }
        }
        if (!v.active || !v.ins) continue;
        int extra = 0;
        if (tickInLine_ > 0) {
            if (v.slide) { v.period += v.slide; }
            if (v.portaSpeed && v.targetPeriod) {
                if (v.period < v.targetPeriod) v.period = std::min(v.period + v.portaSpeed, v.targetPeriod);
                else v.period = std::max(v.period - v.portaSpeed, v.targetPeriod);
            }
            if (v.volSlide) v.vol = clampv(v.vol + v.volSlide, 0, 64);
        }
        if (v.arp) {
            int k = tickInLine_ % 3;
            extra = (k == 1 ? (v.arp >> 4) : k == 2 ? (v.arp & 15) : 0) * 16;
        }
        if (v.vibDepth) {
            extra += int(std::sin(v.vibPhase * 2 * M_PI / 64.0) * v.vibDepth * 4);
            v.vibPhase = (v.vibPhase + v.vibSpeed * 2) & 63;
        }
        updatePitch(v, extra);

        // hold / decay (MED 8xy and instrument settings)
        ++v.ticksSinceNote;
        if (v.holdLeft > 0 && --v.holdLeft == 0) v.released = true;
        if (v.released) {
            if (!v.ins->decay) { v.active = false; continue; }
            v.vol = std::max(0, v.vol - v.ins->decay);
            if (v.vol == 0) { v.active = false; continue; }
        }

        // synthsound sequences
        if (v.ins->type == Instrument::Synth) {
            const SynthSound& s = v.ins->synth;
            if (!s.volSeq.empty() && v.ticksSinceNote % std::max(1, s.volSpeed) == 0) {
                if (v.synthVolIdx < int(s.volSeq.size()) && s.volSeq[v.synthVolIdx] >= 0)
                    v.synthVol = s.volSeq[v.synthVolIdx++];
            }
            if (!s.waveSeq.empty() && v.ticksSinceNote % std::max(1, s.waveSpeed) == 0) {
                if (v.synthWaveIdx + 1 < int(s.waveSeq.size()) && s.waveSeq[v.synthWaveIdx + 1] >= 0)
                    ++v.synthWaveIdx;
            }
        }
    }
    tickAuditionOnly();

    // advance
    if (++tickInLine_ >= ticksPerLine_) {
        tickInLine_ = 0;
        linesPlayed_ += 1;
        const Block& b = song_->blocks[song_->sequence[seqPos_]];
        if (jumpTo_ >= 0 || breakTo_ >= 0) {
            seqPos_ = jumpTo_ >= 0 ? jumpTo_ : seqPos_ + 1;
            line_ = breakTo_ >= 0 ? breakTo_ : 0;
            jumpTo_ = breakTo_ = -1;
        } else if (++line_ >= b.lines) { line_ = 0; ++seqPos_; }
        if (seqPos_ >= int(song_->sequence.size())) seqPos_ = 0; // loop song
        if (playing_) startLine();
    }
}

void Engine::tickAuditionOnly() {
    for (auto& v : audition_) {
        if (!v.active || !v.ins) continue;
        ++v.ticksSinceNote;
        if (v.released) {
            if (!v.ins->decay) { v.active = false; continue; }
            v.vol = std::max(0, v.vol - v.ins->decay);
            if (v.vol == 0) { v.active = false; continue; }
        }
        if (v.ins->type == Instrument::Synth) {
            const SynthSound& s = v.ins->synth;
            if (!s.volSeq.empty() && v.ticksSinceNote % std::max(1, s.volSpeed) == 0 &&
                v.synthVolIdx < int(s.volSeq.size()) && s.volSeq[v.synthVolIdx] >= 0)
                v.synthVol = s.volSeq[v.synthVolIdx++];
            if (!s.waveSeq.empty() && v.ticksSinceNote % std::max(1, s.waveSpeed) == 0 &&
                v.synthWaveIdx + 1 < int(s.waveSeq.size()) && s.waveSeq[v.synthWaveIdx + 1] >= 0)
                ++v.synthWaveIdx;
        }
    }
}

// ---------------------------------------------------------------- audio
float Engine::renderVoice(Voice& v) {
    if (!v.active || !v.ins) return 0.f;
    const Instrument& in = *v.ins;
    float s = 0.f;
    if (in.type == Instrument::Sample) {
        size_t n = in.data.size();
        if (!n) { v.active = false; return 0.f; }
        if (in.loopLen > 0 && v.pos >= in.loopStart + in.loopLen)
            v.pos -= in.loopLen;
        if (v.pos >= n - 1) { v.active = false; return 0.f; }
        size_t i = size_t(v.pos); double f = v.pos - i;
        s = float(in.data[i] * (1 - f) + in.data[i + 1] * f);
    } else {
        const SynthSound& ss = in.synth;
        if (ss.waves.empty()) return 0.f;
        int w = ss.waveSeq.empty() ? 0 : ss.waveSeq[std::min(v.synthWaveIdx, int(ss.waveSeq.size()) - 1)];
        const auto& wave = ss.waves[clampv(w, 0, int(ss.waves.size()) - 1)];
        size_t n = wave.size();
        size_t i = size_t(v.pos) % n;
        s = wave[i];
        s *= v.synthVol / 64.f;
        if (v.pos >= n) v.pos -= n * std::floor(v.pos / n);
    }
    v.pos += v.step;
    return s * (v.vol / 64.f);
}

void Engine::process(float* outL, float* outR, int frames) {
    std::fill(outL, outL + frames, 0.f);
    std::fill(outR, outR + frames, 0.f);
    if (!song_) return;
    int bpm = (syncToHost && hostBpm_ > 0) ? int(hostBpm_ + 0.5) : bpm_;
    int lpb = std::max(1, song_->linesPerBeat);
    // one tick = 60 / (bpm * lpb * ticksPerLine) seconds
    double tickLen = sr_ * 60.0 / (double(bpm) * lpb * ticksPerLine_);
    float master = song_->masterVol / 64.f * 0.5f;

    for (int i = 0; i < frames; ++i) {
        if (samplesToTick_ <= 0) {
            tick();
            tickLen = sr_ * 60.0 / (double((syncToHost && hostBpm_ > 0) ? hostBpm_ : bpm_) * lpb * ticksPerLine_);
            samplesToTick_ += tickLen;
        }
        samplesToTick_ -= 1.0;
        float l = 0, r = 0;
        for (int t = 0; t < kMaxTracks; ++t) {
            if (song_->trackMute[t]) { voices_[t].pos += voices_[t].step; continue; }
            float s = renderVoice(voices_[t]) * song_->trackVol[t] / 64.f;
            l += s * (1 - voices_[t].pan); r += s * voices_[t].pan;
        }
        for (auto& v : audition_) { float s = renderVoice(v); l += s * .5f; r += s * .5f; }
        outL[i] = std::tanh(l * master);
        outR[i] = std::tanh(r * master);
    }
}

// ---------------------------------------------------------------- audition
void Engine::noteOn(int midiNote, int velocity, int instrument) {
    Voice* v = &audition_[0];
    for (auto& a : audition_) if (!a.active) { v = &a; break; }
    int note = clampv(midiNote - 23, 1, 96); // MIDI 60 (C4) -> C-3, as OctaMED
    triggerNote(*v, note, instrument);
    v->vol = v->vol * velocity / 127;
    v->midiNote = midiNote;
    v->pan = 0.5f;
}

void Engine::noteOff(int midiNote) {
    for (auto& a : audition_) if (a.active && a.midiNote == midiNote) a.released = true;
}

// ---------------------------------------------------------------- text format
static const char* kNames[12] = {"C-","C#","D-","D#","E-","F-","F#","G-","G#","A-","A#","B-"};

static int parseNote(const std::string& s) {
    if (s == "---" || s == "...") return 0;
    if (s == "^^^" || s == "OFF") return kNoteOff;
    if (s.size() != 3) return -1;
    for (int k = 0; k < 12; ++k)
        if (s.compare(0, 2, kNames[k]) == 0 && isdigit(s[2])) return (s[2] - '0') * 12 + k + 1;
    return -1;
}
static std::string noteName(int n) {
    if (!n) return "---";
    if (n == kNoteOff) return "^^^";
    char b[16]; snprintf(b, sizeof b, "%s%d", kNames[(n - 1) % 12], (n - 1) / 12); return b;
}

std::vector<float> makeWave(const std::string& name, int len) {
    std::vector<float> w(len);
    uint32_t seed = 12345;
    for (int i = 0; i < len; ++i) {
        double p = double(i) / len;
        if (name == "sine") w[i] = float(std::sin(p * 2 * M_PI));
        else if (name == "square") w[i] = p < .5 ? .8f : -.8f;
        else if (name == "pulse") w[i] = p < .25 ? .8f : -.8f;
        else if (name == "saw") w[i] = float(2 * p - 1) * .8f;
        else if (name == "tri") w[i] = float(p < .5 ? 4 * p - 1 : 3 - 4 * p) * .9f;
        else { seed = seed * 1664525 + 1013904223; w[i] = ((seed >> 9) / float(1 << 23)) * 1.6f - .8f; }
    }
    return w;
}

static std::string unquote(std::istringstream& ss) {
    std::string tok; ss >> std::ws;
    if (ss.peek() == '"') { ss.get(); std::getline(ss, tok, '"'); }
    else ss >> tok;
    return tok;
}

static bool loadSongTextImpl(const std::string& text, Song& s, std::string& err, const std::string& baseDir) {
    s = Song{};
    std::istringstream in(text);
    std::string line; int lineNo = 0;
    Block* cur = nullptr; int row = 0;
    while (std::getline(in, line)) {
        ++lineNo;
        auto hash = line.find('#'); if (hash != std::string::npos && !cur) line.resize(hash);
        std::istringstream ss(line);
        std::string kw; if (!(ss >> kw)) continue;
        auto fail = [&](const std::string& m) { err = "line " + std::to_string(lineNo) + ": " + m; return false; };

        if (cur) {
            if (kw == "end") { cur = nullptr; continue; }
            if (row >= cur->lines) return fail("too many rows in block");
            // row: [LLL] cell | cell | ...   cell = NOTE II CCDD
            std::string body = line;
            size_t first = body.find_first_not_of(" \t");
            size_t sp = body.find_first_of(" \t", first);
            std::string lead = body.substr(first, sp - first);
            if (lead.size() == 3 && parseNote(lead) < 0 && lead.find_first_not_of("0123456789ABCDEFabcdef") == std::string::npos)
                body = body.substr(sp);
            std::istringstream cells(body); std::string cellStr; int t = 0;
            while (std::getline(cells, cellStr, '|')) {
                std::istringstream cs(cellStr); std::string n, i, c;
                if (!(cs >> n)) continue;
                cs >> i >> c;
                if (t >= cur->tracks) return fail("too many tracks in row");
                Cell& cell = cur->at(row, t++);
                int note = parseNote(n); if (note < 0) return fail("bad note '" + n + "'");
                cell.note = uint8_t(note);
                cell.instr = uint8_t((i.empty() || i == "--" || i == "..") ? 0 : std::stoi(i, nullptr, 16));
                if (!c.empty() && c != "...." && c != "----") {
                    unsigned v = std::stoul(c, nullptr, 16);
                    cell.cmd = uint8_t(v >> 8); cell.data = uint8_t(v & 0xFF);
                }
            }
            ++row; continue;
        }
        if (kw == "song") s.name = unquote(ss);
        else if (kw == "bpm") ss >> s.tempoBpm;
        else if (kw == "tpl") ss >> s.ticksPerLine;
        else if (kw == "lpb") ss >> s.linesPerBeat;
        else if (kw == "instr") {
            std::string num, type; ss >> num >> type;
            int idx = std::stoi(num, nullptr, 16);
            if (idx < 1 || idx > kMaxInstruments) return fail("instrument number out of range");
            if (int(s.instruments.size()) < idx) s.instruments.resize(idx);
            Instrument& ins = s.instruments[idx - 1];
            if (type == "sample") {
                ins.type = Instrument::Sample;
                ins.name = unquote(ss);
                std::string path = (ins.name.empty() || ins.name[0] == '/' || baseDir.empty()) ? ins.name : baseDir + "/" + ins.name;
                std::string e; if (!loadWav(path, ins, e)) { ins.data.clear(); ins.name += " (missing)"; }
            } else if (type == "synth") ins.type = Instrument::Synth;
            else return fail("instrument type must be sample or synth");
            std::string key;
            while (ss >> key) {
                if (key == "vol") ss >> ins.volume;
                else if (key == "transpose") ss >> ins.transpose;
                else if (key == "finetune") ss >> ins.finetune;
                else if (key == "hold") ss >> ins.hold;
                else if (key == "decay") ss >> ins.decay;
                else if (key == "loop") ss >> ins.loopStart >> ins.loopLen;
                else if (key == "name") ins.name = unquote(ss);
                else if (key == "waves") { std::string list; ss >> list; std::istringstream ls(list); std::string w;
                    while (std::getline(ls, w, ',')) { ins.synth.waves.push_back(makeWave(w)); ins.synth.waveNames.push_back(w); } }
                else if (key == "volseq" || key == "waveseq") {
                    auto& seq = key == "volseq" ? ins.synth.volSeq : ins.synth.waveSeq; int v;
                    while (ss >> v) { seq.push_back(v); if (v < 0) break; } }
                else if (key == "speed") ss >> ins.synth.volSpeed >> ins.synth.waveSpeed;
                else return fail("unknown instrument option '" + key + "'");
            }
            if (ins.type == Instrument::Synth && ins.synth.waves.empty()) { ins.synth.waves.push_back(makeWave("square")); ins.synth.waveNames.push_back("square"); }
        } else if (kw == "block") {
            std::string num, key; ss >> num; int tracks = 8, lines = 64; std::string name;
            while (ss >> std::ws && ss.peek() != EOF) {
                if (ss.peek() == '"') { name = unquote(ss); continue; }
                ss >> key;
                if (key == "tracks") ss >> tracks; else if (key == "lines") ss >> lines;
            }
            int idx = std::stoi(num, nullptr, 16);
            if (tracks < 1 || tracks > kMaxTracks) return fail("tracks must be 1-16");
            if (lines < 1 || lines > 256) return fail("lines must be 1-256");
            if (int(s.blocks.size()) <= idx) s.blocks.resize(idx + 1);
            s.blocks[idx] = Block(tracks, lines); s.blocks[idx].name = name;
            cur = &s.blocks[idx]; row = 0;
        } else if (kw == "sequence") {
            std::string b; while (ss >> b) s.sequence.push_back(std::stoi(b, nullptr, 16));
        } else return fail("unknown keyword '" + kw + "'");
    }
    if (cur) { err = "block not closed with 'end'"; return false; }
    if (s.blocks.empty()) { err = "song has no blocks"; return false; }
    if (s.sequence.empty()) s.sequence.push_back(0);
    for (int b : s.sequence) if (b >= int(s.blocks.size())) { err = "sequence uses missing block"; return false; }
    return true;
}

bool loadSongText(const std::string& text, Song& s, std::string& err, const std::string& baseDir) {
    try { return loadSongTextImpl(text, s, err, baseDir); }
    catch (const std::exception& e) { err = std::string("bad number in song file (") + e.what() + ")"; return false; }
}

std::string saveSongText(const Song& s) {
    std::ostringstream o; char buf[64];
    o << "song \"" << s.name << "\"\nbpm " << s.tempoBpm << "\ntpl " << s.ticksPerLine << "\nlpb " << s.linesPerBeat << "\n";
    for (size_t i = 0; i < s.instruments.size(); ++i) {
        const Instrument& in = s.instruments[i];
        if (in.type == Instrument::Sample && in.data.empty() && in.name.empty()) continue; // unused slot
        snprintf(buf, sizeof buf, "instr %02X ", unsigned(i + 1)); o << buf;
        if (in.type == Instrument::Sample) {
            std::string nm = in.name; auto m = nm.find(" (missing)"); if (m != std::string::npos) nm.resize(m);
            o << "sample \"" << nm << "\" loop " << in.loopStart << " " << in.loopLen;
        } else {
            o << "synth waves ";
            for (size_t w = 0; w < in.synth.waveNames.size(); ++w) o << (w ? "," : "") << in.synth.waveNames[w];
            if (!in.synth.volSeq.empty()) { o << " volseq"; for (int v : in.synth.volSeq) o << " " << v; if (in.synth.volSeq.back() >= 0) o << " -1"; }
            if (!in.synth.waveSeq.empty()) { o << " waveseq"; for (int v : in.synth.waveSeq) o << " " << v; if (in.synth.waveSeq.back() >= 0) o << " -1"; }
            o << " speed " << in.synth.volSpeed << " " << in.synth.waveSpeed;
        }
        o << " vol " << in.volume << " transpose " << in.transpose << " finetune " << in.finetune << " hold " << in.hold << " decay " << in.decay << "\n";
    }
    for (size_t b = 0; b < s.blocks.size(); ++b) {
        const Block& bl = s.blocks[b];
        snprintf(buf, sizeof buf, "block %02X tracks %d lines %d", unsigned(b), bl.tracks, bl.lines);
        o << buf << " \"" << bl.name << "\"\n";
        for (int l = 0; l < bl.lines; ++l) {
            snprintf(buf, sizeof buf, "%03d", l); o << buf;
            for (int t = 0; t < bl.tracks; ++t) {
                const Cell& c = bl.at(l, t);
                snprintf(buf, sizeof buf, " %s %02X %02X%02X", noteName(c.note).c_str(), c.instr, c.cmd, c.data);
                o << (t ? " |" : "") << buf;
            }
            o << "\n";
        }
        o << "end\n";
    }
    o << "sequence"; for (int b : s.sequence) { snprintf(buf, sizeof buf, " %02X", b); o << buf; } o << "\n";
    return o.str();
}

// ---------------------------------------------------------------- WAV
bool loadWav(const std::string& path, Instrument& ins, std::string& err) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { err = "can't open " + path; return false; }
    std::vector<char> d((std::istreambuf_iterator<char>(f)), {});
    auto u16 = [&](size_t o) { return uint16_t(uint8_t(d[o]) | uint8_t(d[o + 1]) << 8); };
    auto u32 = [&](size_t o) { return uint32_t(u16(o) | uint32_t(u16(o + 2)) << 16); };
    if (d.size() < 12 || memcmp(d.data(), "RIFF", 4) || memcmp(d.data() + 8, "WAVE", 4)) { err = path + " is not a WAV"; return false; }
    int fmt = 0, ch = 0, bits = 0; uint32_t rate = 0; size_t p = 12;
    while (p + 8 <= d.size()) {
        uint32_t len = u32(p + 4); const char* id = d.data() + p;
        if (!memcmp(id, "fmt ", 4)) { fmt = u16(p + 8); ch = u16(p + 10); rate = u32(p + 12); bits = u16(p + 22);
            if (fmt == 0xFFFE) fmt = u16(p + 32); }
        else if (!memcmp(id, "data", 4)) {
            if (!ch || !bits) { err = "fmt chunk missing"; return false; }
            size_t bps = bits / 8, frames = std::min<size_t>(len, d.size() - p - 8) / (bps * ch);
            ins.data.assign(frames, 0.f);
            for (size_t i = 0; i < frames; ++i) {
                float acc = 0;
                for (int c = 0; c < ch; ++c) {
                    size_t o = p + 8 + (i * ch + c) * bps; float v = 0;
                    if (fmt == 3 && bits == 32) { float x; memcpy(&x, &d[o], 4); v = x; }
                    else if (bits == 8) v = (uint8_t(d[o]) - 128) / 128.f;
                    else if (bits == 16) v = int16_t(u16(o)) / 32768.f;
                    else if (bits == 24) v = (int32_t(uint32_t(uint8_t(d[o])) << 8 | uint32_t(uint8_t(d[o+1])) << 16 | uint32_t(uint8_t(d[o+2])) << 24) >> 8) / 8388608.f;
                    else if (bits == 32) v = int32_t(u32(o)) / 2147483648.f;
                    acc += v;
                }
                ins.data[i] = acc / ch;
            }
            ins.rate = rate;
            return true;
        }
        p += 8 + len + (len & 1);
    }
    err = path + " has no audio data"; return false;
}

} // namespace med
