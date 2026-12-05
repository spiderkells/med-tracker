// MPC OS glue for the MED tracker engine: implements mpc_engine() from the
// open-mpc wrapper (wrapper/engine.h). 44.1 kHz, int16 stereo, 128-frame blocks.
//
// Threads: the wrapper calls everything here under one per-instance lock.
// File work (song load/save, WAV loads, folder scans) runs on a worker thread
// and is handed back to render() through a small mailbox (try-lock only).
extern "C" {
#include "engine.h"
}
#include "med_engine.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

namespace {

constexpr int kRows = 9;      // pattern rows on screen (centre row = current line)
constexpr int kCols = 8;      // tracks on screen
constexpr double kSR = 44100.0;

std::string lower(std::string s) { for (auto& c : s) c = char(tolower(c)); return s; }
bool endsWith(const std::string& s, const std::string& e) {
    return s.size() >= e.size() && lower(s.substr(s.size() - e.size())) == e;
}

void scanDir(const std::string& dir, const std::string& ext, int depth, std::vector<std::string>& out) {
    if (depth < 0) return;
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> subs, files;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n.empty() || n[0] == '.') continue;
        std::string p = dir + "/" + n;
        struct stat st;
        if (lstat(p.c_str(), &st) != 0 || S_ISLNK(st.st_mode)) continue; // never follow symlinks
        if (S_ISDIR(st.st_mode)) subs.push_back(p);
        else if (endsWith(n, ext)) files.push_back(p);
    }
    closedir(d);
    std::sort(subs.begin(), subs.end());
    std::sort(files.begin(), files.end());
    for (auto& s : subs) scanDir(s, ext, depth - 1, out); // folder, then name
    out.insert(out.end(), files.begin(), files.end());
}

std::string baseName(const std::string& p) {
    auto s = p.find_last_of('/');
    std::string b = s == std::string::npos ? p : p.substr(s + 1);
    auto dot = b.find_last_of('.');
    return dot == std::string::npos ? b : b.substr(0, dot);
}

// A fresh song so the plugin makes sound before any file is loaded.
med::Song defaultSong() {
    med::Song s;
    s.name = "new song";
    s.instruments.resize(med::kMaxInstruments);
    const char* waves[] = {"square", "saw", "pulse", "tri", "sine", "noise"};
    for (int i = 0; i < 6; ++i) {
        med::Instrument& in = s.instruments[i];
        in.type = med::Instrument::Synth;
        in.name = std::string("synth ") + waves[i];
        in.synth.waves.push_back(med::makeWave(waves[i]));
        in.synth.waveNames.push_back(waves[i]);
        in.synth.volSeq = {64, 56, 48, 40, 34, 28, 24, 20, -1};
        in.synth.volSpeed = 2;
    }
    s.blocks.push_back(med::Block(8, 64));
    s.sequence.push_back(0);
    return s;
}

struct Job {
    enum Kind { LoadFile, LoadText, Save, Scan, LoadSample } kind;
    std::string path, text, base;
    int instr;
    Job() : kind(Scan), instr(0) {}
    Job(Kind k, std::string p, std::string t, std::string b, int i)
        : kind(k), path(std::move(p)), text(std::move(t)), base(std::move(b)), instr(i) {}
};

struct Result {
    std::unique_ptr<med::Song> song;         // a loaded song to swap in
    std::unique_ptr<med::Instrument> sample; // a loaded sample for slot `instr`
    int instr = 0;
    std::string songFile, status;
    bool clean = false;                      // the song now matches its file
};

struct Inst {
    std::string dir;                  // plugin data folder (songs, samples)
    med::Song song;
    med::Engine eng;
    std::string songFile;             // path of the loaded song ("" = unsaved)
    bool dirty = false;

    // settings (VST parameters)
    int songSel = 0, smpSel = 0;
    int sync = 0;                     // 0 = follow MPC, 1 = free running
    int tempo = 125;
    float volume = 0.8f;
    int view = 0;                     // track page: 0 = 1-8, 1 = 9-16
    int edit = 0;
    int curTrack = 0, curLine = 0, seqSel = 0;
    int editStep = 1, instr = 1, padMode = 0; // 0 = notes, 1 = drums (pad n -> instrument n)
    int freePlay = 0;
    bool mute[med::kMaxTracks] = {};
    std::string status = "ready";

    // host transport
    double ppq = -1, bpm = 0; int hostPlaying = 0;

    // worker
    std::thread worker;
    std::mutex jm;                    // guards jobs, results, lists
    std::condition_variable jcv;
    std::deque<Job> jobs;
    std::deque<Result> results;
    std::vector<std::string> songFiles, sampleFiles;
    std::vector<std::unique_ptr<med::Song>> trash; // freed off the audio thread
    std::vector<std::unique_ptr<med::Instrument>> trashIns;
    bool quit = false;

    void post(Job j) {
        { std::lock_guard<std::mutex> g(jm); jobs.push_back(std::move(j)); }
        jcv.notify_one();
    }
    void run();
};

std::string readFile(const std::string& p, bool& ok) {
    std::ifstream f(p, std::ios::binary);
    ok = bool(f);
    std::ostringstream ss; ss << f.rdbuf();
    return ss.str();
}

void Inst::run() {
    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> g(jm);
            jcv.wait(g, [&] { return quit || !jobs.empty() || !trash.empty() || !trashIns.empty(); });
            if (quit) return;
            trash.clear(); trashIns.clear();   // free old songs here, not in render()
            if (jobs.empty()) continue;
            j = std::move(jobs.front()); jobs.pop_front();
        }
        Result r;
        if (j.kind == Job::Scan) {
            std::vector<std::string> songs, samples;
            scanDir(dir + "/songs", ".medtxt", 3, songs);
            std::vector<std::string> sdirs = {dir + "/samples"};
            bool ok; std::string extra = readFile(dir + "/sample_dirs.txt", ok);
            if (ok) { std::istringstream ls(extra); std::string l;
                while (std::getline(ls, l)) { while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
                    if (!l.empty() && l[0] != '#') sdirs.push_back(l); } }
            for (auto& d : sdirs) scanDir(d, ".wav", 3, samples);
            std::lock_guard<std::mutex> g(jm);
            songFiles.swap(songs); sampleFiles.swap(samples);
            continue;
        }
        if (j.kind == Job::LoadFile || j.kind == Job::LoadText) {
            bool ok = true;
            std::string text = j.kind == Job::LoadFile ? readFile(j.path, ok) : j.text;
            std::unique_ptr<med::Song> s(new med::Song);
            std::string err;
            std::string base = j.base;
            if (base.empty()) base = j.path.empty() ? dir + "/songs" : j.path.substr(0, j.path.find_last_of('/'));
            if (!ok) r.status = "can't read " + baseName(j.path);
            else if (!med::loadSongText(text, *s, err, base)) r.status = "error: " + err;
            else {
                if (int(s->instruments.size()) < med::kMaxInstruments) s->instruments.resize(med::kMaxInstruments);
                r.song = std::move(s);
                r.songFile = j.path;
                r.clean = j.kind == Job::LoadFile;
                r.status = "loaded " + (j.path.empty() ? std::string("project song") : baseName(j.path));
            }
        } else if (j.kind == Job::Save) {
            std::string tmp = j.path + ".new";
            FILE* f = fopen(tmp.c_str(), "wb");
            bool ok = f && fwrite(j.text.data(), 1, j.text.size(), f) == j.text.size();
            if (f) ok = (fclose(f) == 0) && ok;
            ok = ok && rename(tmp.c_str(), j.path.c_str()) == 0;
            r.status = ok ? "saved " + baseName(j.path) : "save failed";
            r.songFile = ok ? j.path : "";
            r.clean = ok;
            if (ok) post(Job{Job::Scan, "", "", "", 0});
        } else if (j.kind == Job::LoadSample) {
            std::unique_ptr<med::Instrument> in(new med::Instrument);
            std::string err;
            if (med::loadWav(j.path, *in, err)) {
                std::string songsDir = dir + "/";
                in->name = j.path.compare(0, songsDir.size(), songsDir) == 0 ? "../" + j.path.substr(songsDir.size()) : j.path;
                r.sample = std::move(in); r.instr = j.instr;
                char b[64]; snprintf(b, sizeof b, "sample -> instr %02X", j.instr); r.status = b;
            } else r.status = "error: " + err;
        }
        std::lock_guard<std::mutex> g(jm);
        results.push_back(std::move(r));
    }
}

// --------------------------------------------------------------- helpers
const med::Block* viewBlock(const Inst* m, int* seqOut = nullptr) {
    if (m->song.sequence.empty()) return nullptr;
    int pos = m->eng.playing() ? m->eng.seqPos() : med::clampv(m->seqSel, 0, int(m->song.sequence.size()) - 1);
    if (seqOut) *seqOut = pos;
    return &m->song.blocks[m->song.sequence[pos]];
}
med::Block* editBlock(Inst* m) { return const_cast<med::Block*>(viewBlock(m)); }
int viewLine(const Inst* m) { return m->eng.playing() ? m->eng.line() : m->curLine; }

med::Cell* cursorCell(Inst* m) {
    med::Block* b = editBlock(m);
    if (!b) return nullptr;
    int line = viewLine(m);
    if (m->curTrack >= b->tracks || line >= b->lines) return nullptr;
    return &b->at(line, m->curTrack);
}

std::string noteText(int n) {
    static const char* nm[12] = {"C-","C#","D-","D#","E-","F-","F#","G-","G#","A-","A#","B-"};
    if (!n) return "---";
    if (n == med::kNoteOff) return "^^^";
    char b[8]; snprintf(b, sizeof b, "%s%d", nm[(n - 1) % 12], ((n - 1) / 12) % 10); return b;
}

void applyResults(Inst* m) {
    std::unique_lock<std::mutex> g(m->jm, std::try_to_lock);
    if (!g.owns_lock()) return;
    bool freed = false;
    while (!m->results.empty()) {
        Result r = std::move(m->results.front()); m->results.pop_front();
        if (r.song) {
            std::unique_ptr<med::Song> old(new med::Song);
            std::swap(*old, m->song);
            std::swap(m->song, *r.song);
            m->trash.push_back(std::move(old));
            m->trash.push_back(std::move(r.song));
            bool was = m->eng.playing();
            for (int t = 0; t < med::kMaxTracks; ++t) m->song.trackMute[t] = m->mute[t];
            m->eng.setSong(&m->song);
            m->tempo = m->song.tempoBpm;
            m->seqSel = 0; m->curLine = 0;
            m->dirty = !r.clean;
            m->songFile = r.songFile;
            if (was && m->sync == 0) m->ppq = -2; // force a relocate on the next block
            freed = true;
        }
        if (r.sample && r.instr >= 1 && r.instr <= int(m->song.instruments.size())) {
            med::Instrument& slot = m->song.instruments[r.instr - 1];
            std::unique_ptr<med::Instrument> old(new med::Instrument);
            std::swap(*old, slot);           // voices keep pointing at `slot`; data is swapped
            std::swap(slot, *r.sample);
            m->trashIns.push_back(std::move(old));
            m->trashIns.push_back(std::move(r.sample));
            m->dirty = true; freed = true;
        }
        if (r.clean) { m->dirty = false; if (!r.songFile.empty()) m->songFile = r.songFile; }
        if (!r.status.empty()) m->status = r.status;
    }
    g.unlock();
    if (freed) m->jcv.notify_one();
}

// --------------------------------------------------------------- editing
void writeNote(Inst* m, int note) {
    med::Block* b = editBlock(m);
    if (!b) return;
    int line = viewLine(m);
    if (m->curTrack >= b->tracks) return;
    med::Cell& c = b->at(line, m->curTrack);
    c.note = uint8_t(note);
    if (note != med::kNoteOff) c.instr = uint8_t(m->instr);
    m->dirty = true;
    if (!m->eng.playing()) m->curLine = (m->curLine + m->editStep) % b->lines;
}

// MIDI note -> MED note number (C-0 = 1). MIDI 60 (C4) is OctaMED's C-3.
int midiToMed(int n) { return med::clampv(n - 23, 1, 96); }

// --------------------------------------------------------------- engine API
void* create(const char* data_dir) {
    Inst* m = new Inst;
    m->dir = data_dir ? data_dir : ".";
    m->eng.setSampleRate(kSR);
    m->song = defaultSong();
    m->eng.setSong(&m->song);
    m->worker = std::thread([m] { m->run(); });
    m->post(Job{Job::Scan, "", "", "", 0});
    return m;
}

void destroy(void* p) {
    Inst* m = static_cast<Inst*>(p);
    { std::lock_guard<std::mutex> g(m->jm); m->quit = true; }
    m->jcv.notify_one();
    if (m->worker.joinable()) m->worker.join();
    delete m;
}

void midi(void* p, const uint8_t* msg, int len) {
    Inst* m = static_cast<Inst*>(p);
    if (len < 3) return;
    int st = msg[0] & 0xF0, note = msg[1], vel = msg[2];
    if (st == 0x90 && vel > 0) {
        int ins = m->instr, medNote = midiToMed(note);
        if (m->padMode == 1) { ins = med::clampv(note - 35, 1, 63); medNote = 37; } // pad A01 (note 36/37) -> instr 01/02
        m->eng.noteOn(m->padMode == 1 ? 60 : note, vel, ins);
        if (m->edit) {
            int keep = m->instr; m->instr = ins;
            writeNote(m, medNote);
            m->instr = keep;
        }
    } else if (st == 0x80 || (st == 0x90 && vel == 0)) {
        if (m->padMode == 0) m->eng.noteOff(note); // drum pads play one-shot, like an MPC drum program
    }
}

std::string stateText(Inst* m);
void loadState(Inst* m, const char* val);

void set_param(void* p, const char* key, const char* val) {
    Inst* m = static_cast<Inst*>(p);
    std::string k = key;
    double v = atof(val);
    int iv = int(std::lround(v));
    med::Cell* c = nullptr;

    if (k == "state") { loadState(m, val); return; }
    if (k == "song") { m->songSel = std::max(0, iv); return; }
    if (k == "load" && iv) {
        std::lock_guard<std::mutex> g(m->jm);
        if (m->songSel < int(m->songFiles.size())) {
            m->jobs.push_back(Job{Job::LoadFile, m->songFiles[m->songSel], "", "", 0});
            m->jcv.notify_one();
            m->status = "loading...";
        } else m->status = "no song files in songs/";
        return;
    }
    if (k == "new_song" && iv) {
        m->eng.stop();
        std::unique_ptr<med::Song> s(new med::Song(defaultSong()));
        std::swap(*s, m->song);
        for (int t = 0; t < med::kMaxTracks; ++t) m->song.trackMute[t] = m->mute[t];
        m->eng.setSong(&m->song);
        { std::lock_guard<std::mutex> g(m->jm); m->trash.push_back(std::move(s)); }
        m->jcv.notify_one();
        m->songFile.clear(); m->dirty = false; m->curLine = 0; m->seqSel = 0;
        m->status = "new song";
        return;
    }
    if (k == "save" && iv) {
        if (m->songFile.empty()) {
            // first save: songs/song_NN.medtxt, the first free number
            for (int n = 1; n < 1000; ++n) {
                char b[32]; snprintf(b, sizeof b, "/songs/song_%02d.medtxt", n);
                std::string pth = m->dir + b; struct stat st;
                if (stat(pth.c_str(), &st) != 0) { m->songFile = pth; break; }
            }
            mkdir((m->dir + "/songs").c_str(), 0755);
        }
        m->song.tempoBpm = m->tempo;
        m->post(Job{Job::Save, m->songFile, med::saveSongText(m->song), "", 0});
        m->status = "saving...";
        return;
    }
    if (k == "rescan" && iv) { m->post(Job{Job::Scan, "", "", "", 0}); m->status = "rescanning"; return; }
    if (k == "smp") { m->smpSel = std::max(0, iv); return; }
    if (k == "assign" && iv) {
        std::lock_guard<std::mutex> g(m->jm);
        if (m->smpSel < int(m->sampleFiles.size())) {
            m->jobs.push_back(Job{Job::LoadSample, m->sampleFiles[m->smpSel], "", "", m->instr});
            m->jcv.notify_one();
            m->status = "loading sample...";
        } else m->status = "no WAVs in samples/";
        return;
    }
    if (k == "sync") { m->sync = iv; if (iv == 0) m->freePlay = 0; else m->eng.stop(); return; }
    if (k == "play") {
        m->freePlay = iv;
        if (m->sync == 1) { if (iv) m->eng.play(m->seqSel, 0); else m->eng.stop(); }
        return;
    }
    if (k == "tempo") { m->tempo = med::clampv(iv, 32, 255); m->song.tempoBpm = m->tempo; m->eng.setTempo(m->tempo); return; }
    if (k.size() <= 6 && k.compare(0, 4, "mute") == 0) {
        int t = atoi(k.c_str() + 4) - 1;
        if (t >= 0 && t < med::kMaxTracks) m->mute[t] = m->song.trackMute[t] = iv != 0;
        return;
    }
    if (k == "volume") { m->volume = float(med::clampv(v, 0.0, 1.0)); return; }
    if (k == "view") { m->view = med::clampv(iv, 0, 1); return; }
    if (k == "edit") { m->edit = iv ? 1 : 0; return; }
    if (k == "pad_mode") { m->padMode = med::clampv(iv, 0, 1); return; }
    if (k == "edit_step") { m->editStep = med::clampv(iv, 0, 16); return; }
    if (k == "instr") { m->instr = med::clampv(iv, 1, 63); return; }
    if (k == "cur_track") {
        m->curTrack = med::clampv(iv - 1, 0, med::kMaxTracks - 1);
        m->view = m->curTrack / kCols;        // follow the cursor across track pages
        return;
    }
    if (k == "cur_line") {
        const med::Block* b = viewBlock(m);
        m->curLine = med::clampv(iv, 0, b ? b->lines - 1 : 0);
        return;
    }
    if (k == "seq") {
        m->seqSel = med::clampv(iv, 0, std::max(0, int(m->song.sequence.size()) - 1));
        const med::Block* b = viewBlock(m);
        if (b && m->curLine >= b->lines) m->curLine = b->lines - 1;
        return;
    }
    if (k == "cmd" || k == "data") {
        if (!m->edit || !(c = cursorCell(m))) return;
        if (k == "cmd") c->cmd = uint8_t(med::clampv(iv, 0, 31)); else c->data = uint8_t(med::clampv(iv, 0, 255));
        m->dirty = true;
        return;
    }
    if (!iv) return; // the rest are momentary buttons: act on press only
    if (k == "note_up" || k == "note_down") {
        if (!m->edit || !(c = cursorCell(m)) || !c->note || c->note == med::kNoteOff) return;
        c->note = uint8_t(med::clampv(c->note + (k == "note_up" ? 1 : -1), 1, 96));
        m->dirty = true;
    } else if (k == "oct_up" || k == "oct_down") {
        if (!m->edit || !(c = cursorCell(m)) || !c->note || c->note == med::kNoteOff) return;
        int n = c->note + (k == "oct_up" ? 12 : -12);
        if (n >= 1 && n <= 96) { c->note = uint8_t(n); m->dirty = true; }
    } else if (k == "note_off") {
        if (m->edit) writeNote(m, med::kNoteOff);
    } else if (k == "clear") {
        if (m->edit && (c = cursorCell(m))) { *c = med::Cell{}; m->dirty = true; }
    } else if (k == "ins_line" || k == "del_line") {
        med::Block* b = editBlock(m);
        if (!m->edit || !b || m->curTrack >= b->tracks) return;
        int t = m->curTrack, L = viewLine(m);
        if (k == "ins_line") { for (int l = b->lines - 1; l > L; --l) b->at(l, t) = b->at(l - 1, t); b->at(L, t) = med::Cell{}; }
        else { for (int l = L; l < b->lines - 1; ++l) b->at(l, t) = b->at(l + 1, t); b->at(b->lines - 1, t) = med::Cell{}; }
        m->dirty = true;
    } else if (k == "new_block") {
        // append a copy-sized empty block to the song and the sequence after the current position
        if (m->song.blocks.size() >= 256) return;
        const med::Block* b = viewBlock(m);
        m->song.blocks.push_back(med::Block(b ? b->tracks : 8, b ? b->lines : 64));
        int at = std::min(m->seqSel + 1, int(m->song.sequence.size()));
        m->song.sequence.insert(m->song.sequence.begin() + at, int(m->song.blocks.size()) - 1);
        m->seqSel = at; m->curLine = 0; m->dirty = true;
    } else if (k == "dup_block") {
        if (m->song.blocks.size() >= 256) return;
        const med::Block* b = viewBlock(m);
        if (!b) return;
        med::Block copy = *b;
        m->song.blocks.push_back(copy);
        int at = std::min(m->seqSel + 1, int(m->song.sequence.size()));
        m->song.sequence.insert(m->song.sequence.begin() + at, int(m->song.blocks.size()) - 1);
        m->seqSel = at; m->dirty = true;
    } else if (k == "more_tracks") {
        med::Block* b = editBlock(m);
        if (!b || b->tracks >= med::kMaxTracks) return;
        med::Block nb(b->tracks + 1, b->lines); nb.name = b->name;
        for (int l = 0; l < b->lines; ++l) for (int t = 0; t < b->tracks; ++t) nb.at(l, t) = b->at(l, t);
        *b = nb; m->dirty = true;
    }
}

int put(char* buf, int n, const std::string& s) {
    if (n <= 0) return 0;
    int len = int(std::min<size_t>(s.size(), size_t(n - 1)));
    memcpy(buf, s.data(), len); buf[len] = 0;
    return len > 0 ? len : (n > 1 ? (buf[0] = ' ', buf[1] = 0, 1) : 0);
}

int get_param(void* p, const char* key, char* buf, int n) {
    Inst* m = static_cast<Inst*>(p);
    std::string k = key;
    char b[160];

    // pattern cells: c<row><col>, line numbers ln<row>, track headers th<col>
    if (k.size() == 3 && k[0] == 'c' && isdigit(k[1]) && isdigit(k[2])) {
        int r = k[1] - '0', col = k[2] - '0';
        const med::Block* bl = viewBlock(m);
        int line = viewLine(m) + r - kRows / 2, t = m->view * kCols + col;
        if (!bl || line < 0 || line >= bl->lines || t >= bl->tracks) return put(buf, n, " ");
        const med::Cell& c = bl->at(line, t);
        bool cur = r == kRows / 2 && t == m->curTrack && m->edit;
        snprintf(b, sizeof b, "%s%s %02X %02X%02X%s", cur ? "[" : "", noteText(c.note).c_str(), c.instr, c.cmd, c.data, cur ? "]" : "");
        return put(buf, n, b);
    }
    if (k.size() == 3 && k[0] == 'l' && k[1] == 'n' && isdigit(k[2])) {
        int r = k[2] - '0';
        const med::Block* bl = viewBlock(m);
        int line = viewLine(m) + r - kRows / 2;
        if (!bl || line < 0 || line >= bl->lines) return put(buf, n, " ");
        snprintf(b, sizeof b, r == kRows / 2 ? ">%03d" : "%03d", line);
        return put(buf, n, b);
    }
    if (k.size() == 3 && k[0] == 't' && k[1] == 'h' && isdigit(k[2])) {
        int t = m->view * kCols + (k[2] - '0');
        const med::Block* bl = viewBlock(m);
        if (!bl || t >= bl->tracks) return put(buf, n, " ");
        snprintf(b, sizeof b, "%sTRK %02d%s", t == m->curTrack ? "*" : "", t + 1, m->song.trackMute[t] ? " M" : "");
        return put(buf, n, b);
    }
    if (k == "state") return put(buf, n, stateText(m));
    if (k == "song_name") {
        std::lock_guard<std::mutex> g(m->jm);
        if (m->songFiles.empty()) return put(buf, n, "(no songs in songs/)");
        int i = med::clampv(m->songSel, 0, int(m->songFiles.size()) - 1);
        snprintf(b, sizeof b, "%d/%d %s", i + 1, int(m->songFiles.size()), baseName(m->songFiles[i]).c_str());
        return put(buf, n, b);
    }
    if (k == "smp_name") {
        std::lock_guard<std::mutex> g(m->jm);
        if (m->sampleFiles.empty()) return put(buf, n, "(no WAVs in samples/)");
        int i = med::clampv(m->smpSel, 0, int(m->sampleFiles.size()) - 1);
        snprintf(b, sizeof b, "%d/%d %s", i + 1, int(m->sampleFiles.size()), baseName(m->sampleFiles[i]).c_str());
        return put(buf, n, b);
    }
    if (k == "instr_name") {
        const med::Instrument* in = m->instr <= int(m->song.instruments.size()) ? &m->song.instruments[m->instr - 1] : nullptr;
        std::string nm = !in ? "-" : (!in->name.empty() ? baseName(in->name) : (in->type == med::Instrument::Synth ? "synth" : "(empty)"));
        snprintf(b, sizeof b, "%02X %s", m->instr, nm.c_str());
        return put(buf, n, b);
    }
    if (k == "pos") {
        int seq = 0; const med::Block* bl = viewBlock(m, &seq);
        int blk = m->song.sequence.empty() ? 0 : m->song.sequence[seq];
        snprintf(b, sizeof b, "SEQ %02d/%02d  BLK %02X  LINE %03d/%03d  %s%s", seq, int(m->song.sequence.size()) - 1, blk,
                 viewLine(m), bl ? bl->lines - 1 : 0, m->song.name.c_str(), m->dirty ? " *" : "");
        return put(buf, n, b);
    }
    if (k == "status") return put(buf, n, m->status);

    double v = 0;
    if (k == "song") v = m->songSel;
    else if (k == "smp") v = m->smpSel;
    else if (k == "sync") v = m->sync;
    else if (k == "play") v = m->sync == 1 ? (m->eng.playing() ? 1 : 0) : m->freePlay;
    else if (k == "tempo") v = m->tempo;
    else if (k == "volume") v = m->volume;
    else if (k == "view") v = m->view;
    else if (k == "edit") v = m->edit;
    else if (k == "pad_mode") v = m->padMode;
    else if (k == "edit_step") v = m->editStep;
    else if (k == "instr") v = m->instr;
    else if (k == "cur_track") v = m->curTrack + 1;
    else if (k == "cur_line") v = viewLine(m);
    else if (k == "seq") { int s = 0; viewBlock(m, &s); v = s; }
    else if (k == "cmd" || k == "data") {
        med::Cell* c = cursorCell(m);
        v = c ? (k == "cmd" ? c->cmd : c->data) : 0;
    } else if (k == "cmd_display" || k == "data_display") {
        med::Cell* c = cursorCell(m);
        snprintf(b, sizeof b, "%02X", c ? (k == "cmd_display" ? c->cmd : c->data) : 0);
        return put(buf, n, b);
    } else if (k.compare(0, 4, "mute") == 0 && k.size() <= 6) {
        int t = atoi(k.c_str() + 4) - 1;
        if (t < 0 || t >= med::kMaxTracks) return 0;
        v = m->mute[t] ? 1 : 0;
    } else return 0;
    snprintf(b, sizeof b, "%g", v);
    return put(buf, n, b);
}

void song_pos(void* p, double ppq, double bpm, int playing, int frames) {
    Inst* m = static_cast<Inst*>(p);
    (void)frames;
    applyResults(m);
    if (m->sync != 0) { m->eng.syncToHost = false; m->hostPlaying = playing; return; }
    m->eng.syncToHost = bpm > 0;
    if (bpm > 0) m->eng.setHostTempo(bpm);
    int lpb = std::max(1, m->song.linesPerBeat);
    if (!playing) {
        if (m->eng.playing()) m->eng.stop();
    } else if (ppq >= 0) {
        double want = ppq * lpb;
        bool forced = m->ppq == -2;
        if (!m->eng.playing() || forced) m->eng.locate(want);
        else {
            double drift = want - m->eng.absPos();
            // a loop wrap or a jump moves the playhead; small ppq jitter and tempo nudges don't
            if (drift > 1.0 || drift < -1.0) m->eng.locate(want);
        }
    }
    m->ppq = ppq; m->bpm = bpm; m->hostPlaying = playing;
}

void render(void* p, int16_t* out, int frames) {
    Inst* m = static_cast<Inst*>(p);
    float L[128], R[128];
    int done = 0;
    while (done < frames) {
        int nfr = std::min(128, frames - done);
        m->eng.process(L, R, nfr);
        for (int i = 0; i < nfr; ++i) {
            float l = L[i] * m->volume, r = R[i] * m->volume;
            l = l > 1.f ? 1.f : (l < -1.f ? -1.f : l);
            r = r > 1.f ? 1.f : (r < -1.f ? -1.f : r);
            out[2 * (done + i)] = int16_t(l * 32767.f);
            out[2 * (done + i) + 1] = int16_t(r * 32767.f);
        }
        done += nfr;
    }
}

// --------------------------------------------------------------- state
// Settings, the song file's name, and the whole song text when it has unsaved
// edits (so a project keeps your work even if you never pressed SAVE).
std::string stateText(Inst* m) {
    std::ostringstream o;
    o << "medmpc 1\n" << "file " << m->songFile << "\n"
      << "set " << m->sync << " " << m->tempo << " " << m->volume << " " << m->editStep << " " << m->instr
      << " " << m->padMode << " " << m->view << "\n";
    o << "mutes";
    for (int t = 0; t < med::kMaxTracks; ++t) o << " " << (m->song.trackMute[t] ? 1 : 0);
    o << "\n";
    if (m->dirty || m->songFile.empty()) {
        m->song.tempoBpm = m->tempo;
        o << "song\n" << med::saveSongText(m->song);
    }
    return o.str();
}

void loadState(Inst* m, const char* val) {
    std::istringstream in(val ? val : "");
    std::string line, file;
    int mutes[med::kMaxTracks] = {};
    bool haveMutes = false;
    while (std::getline(in, line)) {
        std::istringstream ls(line); std::string kw; ls >> kw;
        if (kw == "file") { std::getline(ls >> std::ws, file); }
        else if (kw == "set") ls >> m->sync >> m->tempo >> m->volume >> m->editStep >> m->instr >> m->padMode >> m->view;
        else if (kw == "mutes") { haveMutes = true; for (int t = 0; t < med::kMaxTracks; ++t) ls >> mutes[t]; }
        else if (kw == "song") {
            std::string rest((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            std::string base = file.empty() ? m->dir + "/songs" : file.substr(0, file.find_last_of('/'));
            m->post(Job{Job::LoadText, file, rest, base, 0});
            file.clear();
            break;
        }
    }
    if (!file.empty()) m->post(Job{Job::LoadFile, file, "", "", 0});
    m->tempo = med::clampv(m->tempo, 32, 255);
    m->instr = med::clampv(m->instr, 1, 63);
    m->edit = 0;
    if (haveMutes) for (int t = 0; t < med::kMaxTracks; ++t) m->mute[t] = m->song.trackMute[t] = mutes[t] != 0;
}

const mpc_engine_t kEngine = {create, destroy, midi, set_param, get_param, render, nullptr, song_pos};

} // namespace

extern "C" const mpc_engine_t* mpc_engine(void) { return &kEngine; }
