#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cpos.h>
#include <cpos/audio.hpp>

extern "C" {
#include "config.h"
#include "doomfeatures.h"
#include "doomtype.h"
#include "i_sound.h"
#include "w_wad.h"
#include "z_zone.h"
#include "deh_str.h"
}

namespace {
    constexpr int NUM_CHANNELS = 16;
    constexpr int OUT_RATE = 48000;
    constexpr int CHUNK_FRAMES = 1024;
    constexpr size_t CHUNK_BYTES = CHUNK_FRAMES * 2 * sizeof(int16_t);
    constexpr int RING_SLOTS = 16;
    constexpr uint64_t TARGET_LEAD_MS = 125;

    // ---------------- SFX State ----------------
    struct CachedSfx {
        uint32_t sample_rate = 11025;
        uint32_t length = 0;
        uint8_t* data = nullptr;
    };

    struct Channel {
        bool active = false;
        const CachedSfx* sfx = nullptr;
        uint64_t pos_fp = 0;
        uint64_t step_fp = 0;
        int left_vol = 0;
        int right_vol = 0;
    };

    int64_t g_audio_pid = -1;
    bool g_sound_ok = false;
    Channel g_channels[NUM_CHANNELS];

    CachedSfx* g_sfx_cache = nullptr;
    int g_sfx_cache_cap = 0;

    int64_t g_shm_ids[RING_SLOTS] = {};
    int16_t* g_shm_ptrs[RING_SLOTS] = {};
    int g_ring_idx = 0;
    bool g_use_sfx_prefix = true;

    uint64_t g_stream_start_ms = 0;
    uint64_t g_frames_pushed = 0;
    bool g_clock_started = false;

    // ---------------- MUS Music Synth State ----------------
    constexpr int MUS_VOICES = 24;
    constexpr int MUS_CHANNELS = 16;
    constexpr int MUS_TICK_RATE = 140;

    enum class Timbre : uint8_t {
        Guitar,   // Overdriven 2-op FM (GM 24-31)
        Bass,     // Punchy FM bass (GM 32-39)
        Lead,     // Sustained brass/organ/strings/synth (GM 16-23, 40-95)
        Pluck,    // Piano/bell/percussive melodic (GM 0-15, 96-127)
        Kick,     // Pitch-swept sine thump
        Snare,    // Noise + body tone
        HiHat,    // High-pass metallic noise
        Cymbal,   // Shimmering crash/ride
        Tom,      // Pitched drum sweep
    };

    struct MusSong {
        uint8_t* data = nullptr;
        uint32_t score_start = 0;
        uint32_t score_end = 0;
    };

    struct MusChannelState {
        uint8_t program = 0;
        uint8_t volume = 127;
        uint8_t pan = 64;
        uint8_t last_vel = 100;
        uint8_t bend = 128; // 0..255 (128 = center, +-2 semitones)
    };

    struct SynthVoice {
        bool active = false;
        bool released = false;
        uint8_t ch = 0;
        uint8_t note = 0;
        uint8_t vel = 100;
        Timbre timbre = Timbre::Lead;

        uint32_t phase = 0;
        uint32_t mod_phase = 0;
        uint32_t base_step = 0;
        uint32_t step = 0;
        uint32_t mod_step = 0;

        int32_t env = 0;        // 0..65536
        int32_t sustain = 32768;
        int32_t attack_rate = 300;
        int32_t decay_rate = 5;
        int32_t release_rate = 20;
        bool in_attack = true;
        uint32_t age = 0;
    };

    // Exact 32-bit phase increments for octave 8 (MIDI notes 108..119) at 48,000 Hz
    constexpr uint32_t OCT8_STEPS[12] = {
        374557749u, 396830113u, 420426866u, 445426743u,
        471913189u, 499974619u, 529704648u, 561202520u,
        594573372u, 629928537u, 667386026u, 707070873u,
    };

    int16_t g_sin_lut[256] = {};
    bool g_sin_ready = false;

    MusSong* g_mus_song = nullptr;
    uint32_t g_mus_pos = 0;
    uint32_t g_mus_delay_ticks = 0;
    int32_t g_mus_tick_accum = 0;
    bool g_mus_playing = false;
    bool g_mus_paused = false;
    bool g_mus_looping = false;
    int g_mus_volume = 100; // 0..127

    MusChannelState g_mus_ch[MUS_CHANNELS];
    SynthVoice g_voices[MUS_VOICES];
    uint32_t g_voice_clock = 0;
    uint32_t g_rng = 0x13579BDFu;
    int32_t g_prev_noise = 0;

    void init_sin_lut() {
        if (g_sin_ready) return;
        // Pure-integer Bhaskara I sine approximation (0..127 half-wave, mirrored to 128..255)
        for (int i = 0; i < 128; ++i) {
            int64_t u = static_cast<int64_t>(i) * (128 - i);
            int64_t num = 16 * u * 32767;
            int64_t den = 81920 - 4 * u;
            int32_t val = static_cast<int32_t>(num / den);
            if (val > 32767) val = 32767;
            g_sin_lut[i] = static_cast<int16_t>(val);
            g_sin_lut[i + 128] = static_cast<int16_t>(-val);
        }
        g_sin_ready = true;
    }

    uint32_t midi_note_to_step(uint8_t note) {
        int semi = note % 12;
        int oct = note / 12; // MIDI 108 (C8) -> oct 9
        if (oct <= 9) {
            return OCT8_STEPS[semi] >> (9 - oct);
        }
        return OCT8_STEPS[semi] << (oct - 9);
    }

    uint32_t apply_pitch_bend(uint32_t base_step, uint8_t bend) {
        int32_t d = static_cast<int32_t>(bend) - 128;
        if (d == 0) return base_step;
        if (d > 0) {
            uint64_t delta = (static_cast<uint64_t>(base_step) * static_cast<uint64_t>(d) * 125u) >> 17;
            return base_step + static_cast<uint32_t>(delta);
        }
        uint64_t delta = (static_cast<uint64_t>(base_step) * static_cast<uint64_t>(-d) * 112u) >> 17;
        return (delta < base_step) ? (base_step - static_cast<uint32_t>(delta)) : 1u;
    }

    Timbre program_to_timbre(uint8_t prog) {
        if (prog >= 24 && prog <= 31) return Timbre::Guitar;
        if (prog >= 32 && prog <= 39) return Timbre::Bass;
        if (prog <= 15 || prog >= 96) return Timbre::Pluck;
        return Timbre::Lead;
    }

    SynthVoice* alloc_voice(uint8_t ch, uint8_t note) {
        // Reuse same ch+note if already sounding
        for (int i = 0; i < MUS_VOICES; ++i) {
            if (g_voices[i].active && g_voices[i].ch == ch && g_voices[i].note == note) {
                return &g_voices[i];
            }
        }
        for (int i = 0; i < MUS_VOICES; ++i) {
            if (!g_voices[i].active) return &g_voices[i];
        }
        // Steal oldest released voice, or oldest voice overall
        int best = 0;
        for (int i = 1; i < MUS_VOICES; ++i) {
            if (g_voices[i].released && !g_voices[best].released) {
                best = i;
            } else if (g_voices[i].released == g_voices[best].released &&
                       g_voices[i].age < g_voices[best].age) {
                best = i;
            }
        }
        return &g_voices[best];
    }

    void mus_reset_channels() {
        for (int i = 0; i < MUS_CHANNELS; ++i) {
            g_mus_ch[i] = MusChannelState{};
        }
        for (int i = 0; i < MUS_VOICES; ++i) {
            g_voices[i].active = false;
        }
    }

    void mus_note_on(uint8_t ch, uint8_t note, uint8_t vel) {
        if (vel == 0) return;
        SynthVoice* v = alloc_voice(ch, note);
        *v = SynthVoice{};
        v->active = true;
        v->ch = ch;
        v->note = note;
        v->vel = vel;
        v->age = ++g_voice_clock;
        v->in_attack = true;
        v->env = 0;

        if (ch == 15) {
            // Percussion channel
            v->released = false;
            v->sustain = 0;
            v->attack_rate = 16384; // Instant transient
            if (note == 35 || note == 36) {
                v->timbre = Timbre::Kick;
                v->step = midi_note_to_step(52); // Starts ~165 Hz, sweeps down
                v->decay_rate = 11;
            } else if (note == 38 || note == 40 || note == 37) {
                v->timbre = Timbre::Snare;
                v->step = midi_note_to_step(54);
                v->decay_rate = 12;
            } else if (note == 42 || note == 44) {
                v->timbre = Timbre::HiHat;
                v->decay_rate = 34; // Tight closed hat
            } else if (note == 46) {
                v->timbre = Timbre::HiHat;
                v->decay_rate = 10; // Open hat
            } else if (note == 49 || note == 51 || note == 52 || note == 55 || note == 57 || note == 59) {
                v->timbre = Timbre::Cymbal;
                v->step = midi_note_to_step(84);
                v->decay_rate = 4;
            } else {
                v->timbre = Timbre::Tom;
                uint8_t tom_note = (note >= 41 && note <= 50) ? static_cast<uint8_t>(note + 5) : 48;
                v->step = midi_note_to_step(tom_note);
                v->decay_rate = 9;
            }
            v->base_step = v->step;
            return;
        }

        const MusChannelState& cs = g_mus_ch[ch];
        v->timbre = program_to_timbre(cs.program);
        v->base_step = midi_note_to_step(note);
        v->step = apply_pitch_bend(v->base_step, cs.bend);

        switch (v->timbre) {
            case Timbre::Guitar:
                v->mod_step = v->step * 2;
                v->attack_rate = 360;
                v->decay_rate = 4;
                v->sustain = 46000;
                v->release_rate = 28;
                break;
            case Timbre::Bass:
                v->mod_step = v->step;
                v->attack_rate = 420;
                v->decay_rate = 7;
                v->sustain = 30000;
                v->release_rate = 26;
                break;
            case Timbre::Pluck:
                v->mod_step = v->step * 3;
                v->attack_rate = 500;
                v->decay_rate = 8;
                v->sustain = 12000;
                v->release_rate = 20;
                break;
            default: // Lead / Strings / Brass / Organ
                v->mod_step = v->step * 2;
                v->attack_rate = 140;
                v->decay_rate = 3;
                v->sustain = 50000;
                v->release_rate = 14;
                break;
        }
    }

    void mus_note_off(uint8_t ch, uint8_t note) {
        if (ch == 15) return; // Let percussion decay naturally
        for (int i = 0; i < MUS_VOICES; ++i) {
            if (g_voices[i].active && g_voices[i].ch == ch && g_voices[i].note == note) {
                g_voices[i].released = true;
                g_voices[i].in_attack = false;
            }
        }
    }

    void mus_update_channel_bend(uint8_t ch) {
        uint8_t bend = g_mus_ch[ch].bend;
        for (int i = 0; i < MUS_VOICES; ++i) {
            if (g_voices[i].active && g_voices[i].ch == ch && ch != 15) {
                g_voices[i].step = apply_pitch_bend(g_voices[i].base_step, bend);
                if (g_voices[i].timbre == Timbre::Bass) {
                    g_voices[i].mod_step = g_voices[i].step;
                } else if (g_voices[i].timbre == Timbre::Pluck) {
                    g_voices[i].mod_step = g_voices[i].step * 3;
                } else {
                    g_voices[i].mod_step = g_voices[i].step * 2;
                }
            }
        }
    }

    void mus_step_tick() {
        if (!g_mus_playing || g_mus_paused || !g_mus_song) return;

        if (g_mus_delay_ticks > 0) {
            --g_mus_delay_ticks;
            return;
        }

        const uint8_t* data = g_mus_song->data;
        uint32_t end = g_mus_song->score_end;

        int safety = 0;
        while (g_mus_playing && safety++ < 256) {
            if (g_mus_pos >= end) {
                if (g_mus_looping) {
                    g_mus_pos = g_mus_song->score_start;
                    mus_reset_channels();
                } else {
                    g_mus_playing = false;
                }
                return;
            }

            uint8_t ev = data[g_mus_pos++];
            bool has_delay = (ev & 0x80u) != 0;
            uint8_t type = (ev >> 4) & 0x07u;
            uint8_t ch = ev & 0x0Fu;

            switch (type) {
                case 0: { // Release note
                    if (g_mus_pos >= end) { g_mus_playing = false; return; }
                    uint8_t note = data[g_mus_pos++] & 0x7Fu;
                    mus_note_off(ch, note);
                    break;
                }
                case 1: { // Play note
                    if (g_mus_pos >= end) { g_mus_playing = false; return; }
                    uint8_t b = data[g_mus_pos++];
                    uint8_t note = b & 0x7Fu;
                    if (b & 0x80u) {
                        if (g_mus_pos >= end) { g_mus_playing = false; return; }
                        g_mus_ch[ch].last_vel = data[g_mus_pos++] & 0x7Fu;
                    }
                    mus_note_on(ch, note, g_mus_ch[ch].last_vel);
                    break;
                }
                case 2: { // Pitch bend
                    if (g_mus_pos >= end) { g_mus_playing = false; return; }
                    g_mus_ch[ch].bend = data[g_mus_pos++];
                    mus_update_channel_bend(ch);
                    break;
                }
                case 3: { // System event
                    if (g_mus_pos >= end) { g_mus_playing = false; return; }
                    uint8_t sys = data[g_mus_pos++] & 0x7Fu;
                    if (sys == 10 || sys == 11) { // All sounds/notes off
                        for (int i = 0; i < MUS_VOICES; ++i) {
                            if (g_voices[i].active && g_voices[i].ch == ch) {
                                g_voices[i].active = false;
                            }
                        }
                    } else if (sys == 14) { // Reset channel controllers
                        g_mus_ch[ch].volume = 127;
                        g_mus_ch[ch].pan = 64;
                        g_mus_ch[ch].bend = 128;
                    }
                    break;
                }
                case 4: { // Controller change
                    if (g_mus_pos + 1 >= end) { g_mus_playing = false; return; }
                    uint8_t ctrl = data[g_mus_pos++] & 0x7Fu;
                    uint8_t val = data[g_mus_pos++] & 0x7Fu;
                    if (ctrl == 0) {
                        g_mus_ch[ch].program = val;
                    } else if (ctrl == 3) {
                        g_mus_ch[ch].volume = val;
                    } else if (ctrl == 4) {
                        g_mus_ch[ch].pan = val;
                    }
                    break;
                }
                case 5: // End of measure
                    break;
                case 6: // Score end
                    if (g_mus_looping) {
                        g_mus_pos = g_mus_song->score_start;
                        mus_reset_channels();
                    } else {
                        g_mus_playing = false;
                    }
                    return;
                default: // 7 = unused (1 byte)
                    if (g_mus_pos < end) ++g_mus_pos;
                    break;
            }

            if (has_delay) {
                uint32_t delay = 0;
                uint8_t b = 0;
                do {
                    if (g_mus_pos >= end) break;
                    b = data[g_mus_pos++];
                    delay = (delay << 7) | (b & 0x7Fu);
                } while (b & 0x80u);

                if (delay > 0) {
                    g_mus_delay_ticks = delay - 1;
                    return;
                }
            }
        }
    }

    inline int32_t next_noise() {
        uint32_t x = g_rng;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        g_rng = x;
        return static_cast<int32_t>(static_cast<int16_t>(x & 0xFFFFu));
    }

    void render_music_sample(int32_t& out_l, int32_t& out_r) {
        if (!g_mus_playing || g_mus_paused || !g_mus_song || g_mus_volume <= 0) {
            return;
        }

        // Exact 140 Hz MUS tick clock inside the 48,000 Hz sample loop
        g_mus_tick_accum += MUS_TICK_RATE;
        if (g_mus_tick_accum >= OUT_RATE) {
            g_mus_tick_accum -= OUT_RATE;
            mus_step_tick();
        }

        int32_t noise = next_noise();
        int32_t hp_noise = (noise - g_prev_noise) >> 1;
        g_prev_noise = noise;

        int32_t ml = 0;
        int32_t mr = 0;

        for (int i = 0; i < MUS_VOICES; ++i) {
            SynthVoice& v = g_voices[i];
            if (!v.active) continue;

            // Envelope step
            if (v.in_attack) {
                v.env += v.attack_rate;
                if (v.env >= 65536) {
                    v.env = 65536;
                    v.in_attack = false;
                }
            } else if (v.released) {
                v.env -= v.release_rate;
                if (v.env <= 0) {
                    v.active = false;
                    continue;
                }
            } else {
                if (v.env > v.sustain) {
                    v.env -= v.decay_rate;
                    if (v.env < v.sustain) v.env = v.sustain;
                }
                if (v.sustain == 0 && v.env <= 0) {
                    v.active = false;
                    continue;
                }
            }

            int32_t s = 0;
            switch (v.timbre) {
                case Timbre::Guitar: {
                    int32_t mod = g_sin_lut[(v.mod_phase >> 24) & 255u];
                    uint32_t idx = ((v.phase + static_cast<uint32_t>(mod << 16)) >> 24) & 255u;
                    s = (g_sin_lut[idx] * 3) >> 1;
                    // Soft overdrive clipping for crunchy Doom metal guitar
                    if (s > 19000) s = 19000 + ((s - 19000) >> 2);
                    else if (s < -19000) s = -19000 + ((s + 19000) >> 2);
                    v.phase += v.step;
                    v.mod_phase += v.mod_step;
                    break;
                }
                case Timbre::Bass: {
                    int32_t mod = g_sin_lut[(v.mod_phase >> 24) & 255u];
                    uint32_t idx = ((v.phase + static_cast<uint32_t>(mod << 15)) >> 24) & 255u;
                    s = g_sin_lut[idx];
                    v.phase += v.step;
                    v.mod_phase += v.mod_step;
                    break;
                }
                case Timbre::Pluck: {
                    int32_t mod = g_sin_lut[(v.mod_phase >> 24) & 255u];
                    int32_t depth = (v.env >> 10); // Brighter at note attack
                    uint32_t idx = ((v.phase + static_cast<uint32_t>((mod * depth) << 10)) >> 24) & 255u;
                    s = g_sin_lut[idx];
                    v.phase += v.step;
                    v.mod_phase += v.mod_step;
                    break;
                }
                case Timbre::Lead: {
                    int32_t mod = g_sin_lut[(v.mod_phase >> 24) & 255u];
                    uint32_t idx = ((v.phase + static_cast<uint32_t>(mod << 14)) >> 24) & 255u;
                    s = g_sin_lut[idx];
                    v.phase += v.step;
                    v.mod_phase += v.mod_step;
                    break;
                }
                case Timbre::Kick: {
                    s = g_sin_lut[(v.phase >> 24) & 255u];
                    v.phase += v.step;
                    if (v.step > 3700000u) v.step -= (v.step >> 9); // Sweep down to ~42 Hz
                    break;
                }
                case Timbre::Snare: {
                    int32_t body = g_sin_lut[(v.phase >> 24) & 255u];
                    v.phase += v.step;
                    s = (noise >> 1) + (body >> 1);
                    break;
                }
                case Timbre::HiHat: {
                    s = hp_noise >> 1;
                    break;
                }
                case Timbre::Cymbal: {
                    int32_t ring = g_sin_lut[(v.phase >> 24) & 255u];
                    v.phase += v.step;
                    s = (hp_noise >> 1) + (ring >> 3);
                    break;
                }
                case Timbre::Tom: {
                    s = g_sin_lut[(v.phase >> 24) & 255u];
                    v.phase += v.step;
                    if (v.step > 4500000u) v.step -= (v.step >> 11);
                    break;
                }
            }

            // Apply envelope & velocity/channel volume
            int32_t amp = (static_cast<int32_t>(v.vel) * g_mus_ch[v.ch].volume) >> 7;
            int32_t scaled = (s * (v.env >> 4)) >> 12;
            scaled = (scaled * amp) >> 7;

            int32_t pan = g_mus_ch[v.ch].pan; // 0 (L) .. 64 (C) .. 127 (R)
            ml += (scaled * (127 - pan)) >> 9;
            mr += (scaled * pan) >> 9;
        }

        // Apply master music volume while keeping headroom for SFX
        out_l += (ml * g_mus_volume) >> 7;
        out_r += (mr * g_mus_volume) >> 7;
    }

    // ---------------- SFX Helpers ----------------
    const CachedSfx* cache_sfx(sfxinfo_t* sfxinfo) {
        if (!sfxinfo) return nullptr;
        while (sfxinfo->link != nullptr) sfxinfo = sfxinfo->link;

        int lumpnum = sfxinfo->lumpnum;
        if (lumpnum < 0) return nullptr;

        if (lumpnum >= g_sfx_cache_cap) {
            int new_cap = lumpnum + 128;
            auto* next = static_cast<CachedSfx*>(
                std::realloc(g_sfx_cache, sizeof(CachedSfx) * static_cast<size_t>(new_cap))
            );
            if (!next) return nullptr;
            for (int i = g_sfx_cache_cap; i < new_cap; ++i) next[i] = CachedSfx{};
            g_sfx_cache = next;
            g_sfx_cache_cap = new_cap;
        }

        CachedSfx& entry = g_sfx_cache[lumpnum];
        if (entry.data != nullptr) return &entry;

        int lumplen = W_LumpLength(lumpnum);
        if (lumplen < 8) return nullptr;

        const auto* data = static_cast<const uint8_t*>(W_CacheLumpNum(lumpnum, PU_STATIC));
        if (!data) return nullptr;

        if (data[0] != 0x03 || data[1] != 0x00) {
            W_ReleaseLumpNum(lumpnum);
            return nullptr;
        }

        uint32_t samplerate = static_cast<uint32_t>(data[2]) | (static_cast<uint32_t>(data[3]) << 8);
        uint32_t length = static_cast<uint32_t>(data[4])
                        | (static_cast<uint32_t>(data[5]) << 8)
                        | (static_cast<uint32_t>(data[6]) << 16)
                        | (static_cast<uint32_t>(data[7]) << 24);

        if (length <= 48 || samplerate == 0) {
            W_ReleaseLumpNum(lumpnum);
            return nullptr;
        }
        if (length > static_cast<uint32_t>(lumplen - 8)) {
            length = static_cast<uint32_t>(lumplen - 8);
        }

        const uint8_t* pcm_src = data + 8 + 16;
        uint32_t pcm_len = length - 32;
        auto* copy = static_cast<uint8_t*>(std::malloc(pcm_len));
        if (!copy) {
            W_ReleaseLumpNum(lumpnum);
            return nullptr;
        }
        std::memcpy(copy, pcm_src, pcm_len);
        W_ReleaseLumpNum(lumpnum);

        entry.sample_rate = samplerate;
        entry.length = pcm_len;
        entry.data = copy;
        return &entry;
    }

    void update_vol_sep(Channel& ch, int vol, int sep) {
        if (vol < 0) vol = 0;
        if (vol > 127) vol = 127;
        if (sep < 0) sep = 0;
        if (sep > 255) sep = 255;

        ch.left_vol  = (vol * (255 - sep)) / 256;
        ch.right_vol = (vol * sep) / 256;
    }

    void mix_one_chunk() {
        int slot = g_ring_idx;
        g_ring_idx = (g_ring_idx + 1) % RING_SLOTS;
        int16_t* dst = g_shm_ptrs[slot];
        if (!dst) return;

        bool any_sfx = false;
        for (int c = 0; c < NUM_CHANNELS; ++c) {
            if (g_channels[c].active) { any_sfx = true; break; }
        }
        bool any_music = (g_mus_playing && !g_mus_paused && g_mus_song != nullptr && g_mus_volume > 0);

        if (!any_sfx && !any_music) {
            std::memset(dst, 0, CHUNK_BYTES);
        } else {
            for (int f = 0; f < CHUNK_FRAMES; ++f) {
                int32_t acc_l = 0;
                int32_t acc_r = 0;

                if (any_music) {
                    render_music_sample(acc_l, acc_r);
                }

                if (any_sfx) {
                    for (int c = 0; c < NUM_CHANNELS; ++c) {
                        Channel& ch = g_channels[c];
                        if (!ch.active || !ch.sfx) continue;

                        uint32_t idx = static_cast<uint32_t>(ch.pos_fp >> 16);
                        if (idx >= ch.sfx->length) {
                            ch.active = false;
                            continue;
                        }

                        int32_t s0 = static_cast<int32_t>(ch.sfx->data[idx]) - 128;
                        int32_t s1 = (idx + 1 < ch.sfx->length)
                                   ? (static_cast<int32_t>(ch.sfx->data[idx + 1]) - 128)
                                   : 0;
                        int32_t frac = static_cast<int32_t>(ch.pos_fp & 0xFFFFu);
                        int32_t s = s0 + (((s1 - s0) * frac) >> 16);

                        acc_l += s * ch.left_vol;
                        acc_r += s * ch.right_vol;
                        ch.pos_fp += ch.step_fp;
                    }
                }

                if (acc_l > 32767) acc_l = 32767;
                if (acc_l < -32768) acc_l = -32768;
                if (acc_r > 32767) acc_r = 32767;
                if (acc_r < -32768) acc_r = -32768;

                dst[f * 2 + 0] = static_cast<int16_t>(acc_l);
                dst[f * 2 + 1] = static_cast<int16_t>(acc_r);
            }
        }

        cpos::sys::IpcMessage msg{};
        msg.type = audio::MSG_PLAY_SHM;
        msg.a0 = static_cast<uint64_t>(g_shm_ids[slot]);
        msg.a1 = static_cast<uint64_t>(CHUNK_BYTES);
        cpos::sys::ipc_send(static_cast<uint32_t>(g_audio_pid), &msg);
        cpos::sys::yield();
    }

    // ---------------- Sound Module Callbacks ----------------
    boolean I_CPOS_InitSound(boolean use_sfx_prefix) {
        init_sin_lut();
        g_use_sfx_prefix = (use_sfx_prefix != 0);
        g_audio_pid = cpos::sys::service_find(audio::SERVICE_NAME);
        if (g_audio_pid <= 0) {
            std::printf("DOOM Audio: service '%s' not found (pid=%lld)\n",
                        audio::SERVICE_NAME, (long long)g_audio_pid);
            return false;
        }

        for (int i = 0; i < RING_SLOTS; ++i) {
            g_shm_ids[i] = cpos::sys::shm_create(CHUNK_BYTES);
            if (g_shm_ids[i] < 0) return false;
            g_shm_ptrs[i] = static_cast<int16_t*>(cpos::sys::shm_map(g_shm_ids[i]));
            if (!g_shm_ptrs[i]) return false;
            std::memset(g_shm_ptrs[i], 0, CHUNK_BYTES);
        }

        g_sound_ok = true;
        g_clock_started = false;
        g_frames_pushed = 0;
        std::printf("DOOM Audio: hooked to ComputiOS audio service (PID %lld)\n",
                    (long long)g_audio_pid);
        return true;
    }

    void I_CPOS_ShutdownSound() {
        g_sound_ok = false;
        g_clock_started = false;
        for (int i = 0; i < g_sfx_cache_cap; ++i) std::free(g_sfx_cache[i].data);
        std::free(g_sfx_cache);
        g_sfx_cache = nullptr;
        g_sfx_cache_cap = 0;
    }

    int I_CPOS_GetSfxLumpNum(sfxinfo_t* sfx) {
        char namebuf[9];
        while (sfx->link != nullptr) sfx = sfx->link;
        if (g_use_sfx_prefix) {
            std::snprintf(namebuf, sizeof(namebuf), "ds%s", DEH_String(sfx->name));
        } else {
            std::snprintf(namebuf, sizeof(namebuf), "%s", DEH_String(sfx->name));
        }
        return W_GetNumForName(namebuf);
    }

    void I_CPOS_UpdateSound() {
        if (!g_sound_ok) return;

        uint64_t now = cpos::sys::uptime_ms();
        if (!g_clock_started) {
            g_stream_start_ms = now;
            g_frames_pushed = 0;
            g_clock_started = true;
        }

        uint64_t elapsed_ms = now - g_stream_start_ms;
        uint64_t pushed_ms = (g_frames_pushed * 1000ULL) / OUT_RATE;

        if (pushed_ms < elapsed_ms) {
            g_stream_start_ms = now;
            g_frames_pushed = 0;
            elapsed_ms = 0;
            pushed_ms = 0;
        }

        int loops = 0;
        while (pushed_ms < elapsed_ms + TARGET_LEAD_MS && loops < 4) {
            mix_one_chunk();
            g_frames_pushed += CHUNK_FRAMES;
            pushed_ms = (g_frames_pushed * 1000ULL) / OUT_RATE;
            ++loops;
        }
    }

    void I_CPOS_UpdateSoundParams(int handle, int vol, int sep) {
        if (!g_sound_ok || handle < 0 || handle >= NUM_CHANNELS) return;
        update_vol_sep(g_channels[handle], vol, sep);
    }

    int I_CPOS_StartSound(sfxinfo_t* sfxinfo, int channel, int vol, int sep) {
        if (!g_sound_ok || channel < 0 || channel >= NUM_CHANNELS) return -1;
        const CachedSfx* sfx = cache_sfx(sfxinfo);
        if (!sfx) return -1;

        Channel& ch = g_channels[channel];
        ch.active = false;
        ch.sfx = sfx;
        ch.pos_fp = 0;
        ch.step_fp = (static_cast<uint64_t>(sfx->sample_rate) << 16) / OUT_RATE;
        update_vol_sep(ch, vol, sep);
        ch.active = true;

        I_CPOS_UpdateSound();
        return channel;
    }

    void I_CPOS_StopSound(int handle) {
        if (!g_sound_ok || handle < 0 || handle >= NUM_CHANNELS) return;
        g_channels[handle].active = false;
    }

    boolean I_CPOS_SoundIsPlaying(int handle) {
        if (!g_sound_ok || handle < 0 || handle >= NUM_CHANNELS) return false;
        return g_channels[handle].active;
    }

    void I_CPOS_PrecacheSounds(sfxinfo_t* sounds, int num_sounds) {
        if (!g_sound_ok) return;
        for (int i = 0; i < num_sounds; ++i) {
            char namebuf[9];
            sfxinfo_t* sfx = &sounds[i];
            while (sfx->link != nullptr) sfx = sfx->link;
            std::snprintf(namebuf, sizeof(namebuf), "ds%s", DEH_String(sfx->name));
            if (W_CheckNumForName(namebuf) >= 0) {
                sfx->lumpnum = W_GetNumForName(namebuf);
                cache_sfx(sfx);
            }
        }
    }

    // ---------------- Music Module Callbacks ----------------
    boolean I_CPOS_InitMusic() {
        init_sin_lut();
        mus_reset_channels();
        std::printf("DOOM Music: built-in MUS FM synth initialized\n");
        return true;
    }

    void I_CPOS_ShutdownMusic() {
        g_mus_playing = false;
        g_mus_song = nullptr;
        mus_reset_channels();
    }

    void I_CPOS_SetMusicVolume(int volume) {
        if (volume < 0) volume = 0;
        if (volume > 127) volume = 127;
        g_mus_volume = volume;
    }

    void I_CPOS_PauseSong() {
        g_mus_paused = true;
    }

    void I_CPOS_ResumeSong() {
        g_mus_paused = false;
    }

    void* I_CPOS_RegisterSong(void* data, int len) {
        if (!data || len < 16) return nullptr;
        const auto* raw = static_cast<const uint8_t*>(data);

        // Verify DMX MUS header ("MUS\x1A")
        if (raw[0] != 'M' || raw[1] != 'U' || raw[2] != 'S' || raw[3] != 0x1A) {
            return nullptr;
        }

        uint32_t score_len = static_cast<uint32_t>(raw[4]) | (static_cast<uint32_t>(raw[5]) << 8);
        uint32_t score_start = static_cast<uint32_t>(raw[6]) | (static_cast<uint32_t>(raw[7]) << 8);
        if (score_start >= static_cast<uint32_t>(len)) return nullptr;

        uint32_t score_end = score_start + score_len;
        if (score_end > static_cast<uint32_t>(len)) score_end = static_cast<uint32_t>(len);

        auto* song = static_cast<MusSong*>(std::malloc(sizeof(MusSong)));
        if (!song) return nullptr;
        song->data = static_cast<uint8_t*>(std::malloc(static_cast<size_t>(len)));
        if (!song->data) {
            std::free(song);
            return nullptr;
        }
        std::memcpy(song->data, raw, static_cast<size_t>(len));
        song->score_start = score_start;
        song->score_end = score_end;
        return song;
    }

    void I_CPOS_UnRegisterSong(void* handle) {
        if (!handle) return;
        auto* song = static_cast<MusSong*>(handle);
        if (g_mus_song == song) {
            g_mus_playing = false;
            g_mus_song = nullptr;
            mus_reset_channels();
        }
        std::free(song->data);
        std::free(song);
    }

    void I_CPOS_PlaySong(void* handle, boolean looping) {
        if (!handle) return;
        g_mus_song = static_cast<MusSong*>(handle);
        g_mus_pos = g_mus_song->score_start;
        g_mus_delay_ticks = 0;
        g_mus_tick_accum = 0;
        g_mus_looping = (looping != 0);
        g_mus_paused = false;
        mus_reset_channels();
        g_mus_playing = true;
    }

    void I_CPOS_StopSong() {
        g_mus_playing = false;
        mus_reset_channels();
    }

    boolean I_CPOS_MusicIsPlaying() {
        return g_mus_playing;
    }

    void I_CPOS_PollMusic() {
        I_CPOS_UpdateSound();
    }

    snddevice_t g_sound_devices[] = {
        SNDDEVICE_SB,
        SNDDEVICE_PAS,
        SNDDEVICE_GUS,
        SNDDEVICE_WAVEBLASTER,
        SNDDEVICE_SOUNDCANVAS,
        SNDDEVICE_AWE32,
    };

    snddevice_t g_music_devices[] = {
        SNDDEVICE_ADLIB,
        SNDDEVICE_SB,
        SNDDEVICE_PAS,
        SNDDEVICE_GUS,
        SNDDEVICE_WAVEBLASTER,
        SNDDEVICE_SOUNDCANVAS,
        SNDDEVICE_GENMIDI,
        SNDDEVICE_AWE32,
    };
}

extern "C" void CPOS_PumpAudio() {
    I_CPOS_UpdateSound();
}

extern "C" sound_module_t DG_sound_module = {
    g_sound_devices,
    static_cast<int>(sizeof(g_sound_devices) / sizeof(g_sound_devices[0])),
    I_CPOS_InitSound,
    I_CPOS_ShutdownSound,
    I_CPOS_GetSfxLumpNum,
    I_CPOS_UpdateSound,
    I_CPOS_UpdateSoundParams,
    I_CPOS_StartSound,
    I_CPOS_StopSound,
    I_CPOS_SoundIsPlaying,
    I_CPOS_PrecacheSounds,
};

extern "C" music_module_t DG_music_module = {
    g_music_devices,
    static_cast<int>(sizeof(g_music_devices) / sizeof(g_music_devices[0])),
    I_CPOS_InitMusic,
    I_CPOS_ShutdownMusic,
    I_CPOS_SetMusicVolume,
    I_CPOS_PauseSong,
    I_CPOS_ResumeSong,
    I_CPOS_RegisterSong,
    I_CPOS_UnRegisterSong,
    I_CPOS_PlaySong,
    I_CPOS_StopSong,
    I_CPOS_MusicIsPlaying,
    I_CPOS_PollMusic,
};

extern "C" {
    int use_libsamplerate = 0;
    float libsamplerate_scale = 0.65f;
}