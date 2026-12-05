// Functional test of the MED Tracker plugin core through its mpc_engine() API
// (no VST wrapper): load the demo, play it under a simulated MPC transport,
// follow MPC loops, edit from pads, save, reload, and restore a project chunk.
extern "C" {
#include "engine.h"
}
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <unistd.h>

static int fails = 0;
#define CHECK(c, ...) do { bool _ok = (c); printf("%s ", _ok ? "ok  " : "FAIL"); printf(__VA_ARGS__); printf("\n"); if (!_ok) ++fails; } while (0)

static const mpc_engine_t* E;
static std::string get(void* i, const char* k) { char b[300000]; b[0] = 0; E->get_param(i, k, b, sizeof b); return b; }
static void set(void* i, const char* k, const char* v) { E->set_param(i, k, v); }
static void press(void* i, const char* k) { set(i, k, "1"); set(i, k, "0"); }

static double ppq = 0;
static std::vector<int16_t> rec;
static double block(void* i, bool playing, double bpm = 120) {
    int16_t buf[256];
    E->song_pos(i, playing ? ppq : -1, bpm, playing, 128);
    E->render(i, buf, 128);
    double acc = 0;
    for (int k = 0; k < 256; ++k) acc += double(buf[k]) * buf[k];
    rec.insert(rec.end(), buf, buf + 256);
    if (playing) ppq += 128.0 * bpm / 60.0 / 44100.0;
    return acc;
}
static bool waitFor(void* i, const char* key, const char* needle, int ms = 3000) {
    for (int t = 0; t < ms / 5; ++t) { block(i, false); if (get(i, key).find(needle) != std::string::npos) return true; usleep(5000); }
    return false;
}
static void writeWav(const char* path) {
    FILE* f = fopen(path, "wb");
    uint32_t data = uint32_t(rec.size() * 2), riff = 36 + data, sr = 44100, br = sr * 4, fmt = 16;
    uint16_t pcm = 1, ch = 2, ba = 4, bits = 16;
    fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f); fwrite(&fmt, 4, 1, f);
    fwrite(&pcm, 2, 1, f); fwrite(&ch, 2, 1, f); fwrite(&sr, 4, 1, f); fwrite(&br, 4, 1, f); fwrite(&ba, 2, 1, f); fwrite(&bits, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f); fwrite(rec.data(), 2, rec.size(), f); fclose(f);
}

int main(int argc, char** argv) {
    const char* data = argc > 1 ? argv[1] : "data";
    E = mpc_engine();
    void* a = E->create(data);

    CHECK(waitFor(a, "song_name", "demo"), "scan finds the demo song: %s", get(a, "song_name").c_str());
    CHECK(waitFor(a, "smp_name", "hat"), "scan finds the samples: %s", get(a, "smp_name").c_str());
    set(a, "song", "0"); press(a, "load");
    CHECK(waitFor(a, "status", "loaded"), "load: %s", get(a, "status").c_str());
    CHECK(get(a, "pos").find("demo") != std::string::npos, "position readout names the song: %s", get(a, "pos").c_str());
    CHECK(get(a, "th5") == "TRK 06" && get(a, "th6") == " ", "headers show the block's 6 tracks (%s|%s)", get(a, "th5").c_str(), get(a, "th6").c_str());
    CHECK(get(a, "c40").find("C-3 07") == 0, "line 0 track 1 is the kick: %s", get(a, "c40").c_str());

    // play 16 bars-worth? 8 s at 120 bpm under MPC transport
    rec.clear(); ppq = 0;
    double sec[8] = {};
    for (int b = 0; b < int(8 * 44100 / 128); ++b) sec[b * 128 / 44100] += block(a, true);
    bool loud = true;
    for (int s = 0; s < 8; ++s) { double rms = std::sqrt(sec[s] / (44100.0 * 2)) / 32768.0; if (rms < 0.02) loud = false; printf("     second %d rms %.3f\n", s, rms); }
    CHECK(loud, "audio every second while playing");
    // 8 s at 120 bpm = 16 beats = 64 lines: back to seq 1 line 0
    CHECK(get(a, "pos").find("SEQ 01") == 0, "after 64 lines the sequence moved on: %s", get(a, "pos").c_str());
    writeWav("build/demo_render.wav");

    // MPC loops a 2-bar region: ppq jumps 8 -> 0. The tracker must follow.
    ppq = 0;
    for (int b = 0; b < 200; ++b) block(a, true);           // ~2.3 beats in
    ppq = 0.0; block(a, true);
    CHECK(get(a, "ln4") == ">000" || get(a, "ln4") == ">001", "follows an MPC loop back to the start (%s)", get(a, "ln4").c_str());
    ppq = 6.0; block(a, true);                               // a jump forward: beat 6 = line 24
    CHECK(get(a, "ln4") == ">024", "follows a jump to beat 6 (%s)", get(a, "ln4").c_str());
    // small tempo lurch: no relocation (line keeps counting)
    for (int b = 0; b < 50; ++b) block(a, true, 128);
    CHECK(get(a, "ln4") >= ">024", "tempo change keeps playing (%s)", get(a, "ln4").c_str());

    // stop, and silence follows
    double tail = 0; for (int b = 0; b < 400; ++b) tail = block(a, false);
    CHECK(tail == 0.0, "stopping the MPC silences the pattern");

    // edit from the pads: track 6 (empty), line 4
    set(a, "edit", "1"); set(a, "seq", "0"); set(a, "cur_track", "6"); set(a, "cur_line", "4"); set(a, "instr", "3");
    unsigned char on[3] = {0x90, 64, 100}, off[3] = {0x80, 64, 0};
    E->midi(a, on, 3); E->midi(a, off, 3);
    CHECK(get(a, "cur_line") == "5", "pad entry advances the cursor by the edit step (line %s)", get(a, "cur_line").c_str());
    CHECK(get(a, "c35").find("E-3 03") == 0, "pad note E4 is written as E-3 with instrument 03: %s", get(a, "c35").c_str());
    set(a, "cur_line", "4");
    set(a, "cmd", "12"); set(a, "data", "48");   // 0C30: volume 48
    CHECK(get(a, "c45") == "[E-3 03 0C30]", "command/data knobs write the cursor cell: %s", get(a, "c45").c_str());
    press(a, "note_up"); press(a, "oct_up");
    CHECK(get(a, "c45").find("F-4") != std::string::npos, "note+ and oct+ edit the cell: %s", get(a, "c45").c_str());
    CHECK(get(a, "pos").find(" *") != std::string::npos, "song marked as edited");

    // the project chunk carries unsaved edits
    std::string st = get(a, "state");
    CHECK(st.find("\nsong\n") != std::string::npos && st.find("F-4 03 0C30") != std::string::npos, "state chunk holds the edited song (%d bytes)", int(st.size()));
    void* b = E->create(data);
    set(b, "state", st.c_str());
    CHECK(waitFor(b, "status", "loaded"), "restore on a new instance: %s", get(b, "status").c_str());
    set(b, "seq", "0"); set(b, "cur_track", "6"); set(b, "cur_line", "4");
    CHECK(get(b, "c45").find("F-4 03 0C30") == 0, "restored instance has the edit: %s", get(b, "c45").c_str());
    E->destroy(b);

    // save to a new file, start a new song, reload the saved one
    set(a, "edit", "0");
    press(a, "save");
    CHECK(waitFor(a, "status", "saved"), "save: %s", get(a, "status").c_str());
    CHECK(get(a, "pos").find(" *") == std::string::npos, "saved song no longer marked as edited");
    press(a, "new_song");
    CHECK(get(a, "c40").find("---") == 0, "new song is empty: %s", get(a, "c40").c_str());
    // find the saved file in the list (scan is redone after a save)
    bool found = false;
    for (int s = 0; s < 10 && !found; ++s) { char v[8]; snprintf(v, sizeof v, "%d", s); set(a, "song", v); waitFor(a, "song_name", "/", 200);
        if (get(a, "song_name").find("demo") != std::string::npos) found = true; }
    press(a, "load");
    CHECK(waitFor(a, "status", "loaded"), "reload the saved song: %s", get(a, "status").c_str());
    set(a, "seq", "0"); set(a, "cur_track", "6"); set(a, "cur_line", "4");
    CHECK(get(a, "c45").find("F-4 03 0C30") == 0, "saved file kept the edit: %s", get(a, "c45").c_str());

    // assign a WAV from samples/ to instrument 05 and play it from a pad
    set(a, "instr", "5"); set(a, "smp", "0"); press(a, "assign");
    CHECK(waitFor(a, "status", "instr 05"), "assign sample: %s", get(a, "status").c_str());
    CHECK(get(a, "instr_name").find("05 ") == 0 && get(a, "instr_name") != "05 (empty)", "instrument 05 now named %s", get(a, "instr_name").c_str());
    unsigned char on2[3] = {0x90, 60, 127};
    E->midi(a, on2, 3);
    double e = 0; for (int k = 0; k < 20; ++k) e += block(a, false);
    CHECK(e > 0, "pad plays the assigned sample");

    // free mode: plays by itself at the song tempo
    set(a, "sync", "1"); set(a, "play", "1");
    double fe = 0; for (int k = 0; k < 700; ++k) fe += block(a, false);
    CHECK(fe > 0 && get(a, "ln4") != ">000", "free mode plays without the MPC transport (%s)", get(a, "ln4").c_str());
    set(a, "play", "0");

    E->destroy(a);
    printf(fails ? "FAILED (%d)\n" : "ALL PASSED\n", fails);
    return fails ? 1 : 0;
}
