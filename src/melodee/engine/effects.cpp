// SPDX-License-Identifier: MIT
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#include "melodee/engine/effects.h"
#include "melodee/engine/rbj.h"
#include <type_traits>
#include <new>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace melodee {
namespace {
using K = EffectKind;
constexpr float two_pi = 2 * dsp::pi;
float fs() { return dsp::sample_rate(); } // the device's rate now
float db(float decibels) { return std::pow(10.0f, decibels / 20.0f); }
float follow(float seconds) { return std::exp(-1.0f / std::max(seconds * fs(), 1.0f)); }
bool needs_memory(K k) { return effect_needs_memory(k); }
// Where each part of a reverb sits inside its block (floats).
// Room for 96 kHz: the reverb's lengths are Freeverb's at 44.1 kHz, stretched to the device's rate.
constexpr unsigned pre_length = 9600, comb_base = 2 * pre_length, comb_room = 3500, pass_base = comb_base + 8 * comb_room, pass_room = 1540;
float stretch() { return fs() / dsp::model_rate; } // 44.1 kHz lengths to the device's rate
// Shimmer's shifter after the reverb's parts: a short line a side, room for its window at 96 kHz.
constexpr unsigned shift_base = pass_base + 4 * pass_room, shift_room = 4608;
static_assert(shift_base + 2 * shift_room < DelayPool::block_floats, "shimmer fits in its block");
// Formants of five vowels (A E I O U), Hz.
constexpr float vowel_formants[5][3] {{800, 1150, 2900}, {400, 1700, 2600}, {280, 2200, 2950}, {450, 800, 2830}, {325, 700, 2530}};

using rbj::shelf;
using rbj::peak;
} // namespace

bool effect_needs_memory(EffectKind k) {
    switch (k) {
    case K::Room: case K::Reverb: case K::Plate: case K::Echo: case K::TapeEcho: case K::PingPong: case K::Chorus:
    case K::Flanger: case K::Tape: case K::Shimmer: case K::Looper: case K::PedalChorus:
    case K::DiffDelay: case K::SampleDelay: case K::Spring: case K::Ensemble: case K::MultiChorus: case K::Vinyl: case K::TapeEmu:
        return true;
    default: return false;
    }
}

DelayPool::DelayPool(unsigned count) : memory(new float[size_t(std::min(count, blocks)) * block_floats]()) {
    for (unsigned n = std::min(count, blocks); n < blocks; ++n) used[n] = true; // blocks it does not hold, never taken
}
float* DelayPool::take(bool& clean) {
    int pick = -1;
    for (unsigned n = 0; n < blocks; ++n) // a clean one first: nothing to clear
        if (!used[n] && (pick < 0 || (dirty[size_t(pick)] && !dirty[n]))) pick = int(n);
    if (pick < 0) return nullptr;
    used[size_t(pick)] = true;
    clean = !dirty[size_t(pick)];
    dirty[size_t(pick)] = true; // in use: written from now on
    return memory.get() + size_t(pick) * block_floats;
}
void DelayPool::give(float* block) {
    if (!block) return;
    used[size_t((block - memory.get()) / block_floats)] = false;
}
unsigned DelayPool::scrub() {
    unsigned scrubbed = 0;
    for (unsigned n = 0; n < blocks; ++n) {
        if (used[n] || !dirty[n]) continue;
        float* block = memory.get() + size_t(n) * block_floats;
        std::fill(block, block + block_floats, 0.0f);
        dirty[n] = false;
        ++scrubbed;
    }
    return scrubbed;
}

void Effect::take_memory(DelayPool& pool) {
    bool clean = false;
    memory = pool.take(clean);
    cleared = memory && !clean ? 0 : DelayPool::block_floats;
}

void Effect::set_kind(EffectKind kind, DelayPool& pool, bool ready) {
    if (memory && !needs_memory(kind)) { pool.give(memory); memory = nullptr; }
    if (!memory && needs_memory(kind)) take_memory(pool); // cleared a slice a block if it is not clean (process())
    else if (memory) cleared = 0;                          // the same block, cleared the same way
    current = kind;
    home = &pool;
    const auto& info = effect_info(kind);
    for (unsigned n = 0; n < effect_params; ++n) p[n] = info.params[n].label ? info.params[n].initial : 0;
    on = bypass ? 0.0f : 1.0f; resting = false; // a new kind starts where Bypass is, not fading
    reset_state();
    ++changed;
    if (ready) update();
}

void Effect::reset_state() {
    write = 0; lfo = 0; env = env2 = 0; gain = 1; hold_l = hold_r = tone_l = tone_r = 0; hold_count = 0;
    svf = {}; allpass = {}; phaser_l = phaser_r = 0; comb_filter = {}; comb_at = {}; pass_at = {};
    shift_at = spit_left = 0; shift_phase = shimmer_l = shimmer_r = 0; spit_gain = 1; formant = {};
    chirp = {}; voice_phase = {}; state = {};
    for (auto& q : eq) q.z1 = q.z2 = 0;
}

void Effect::clear() {
    if (memory) cleared = 0; // a slice a block from the next process(), dry until done
    ++changed;
    reset_state();
    update(); // Multi-chorus spreads its voices round the turn again
}

void Effect::set_params(const std::array<int16_t, effect_params>& values) {
    const auto& info = effect_info(current);
    for (unsigned n = 0; n < effect_params; ++n)
        if (info.params[n].label) p[n] = std::clamp<int>(values[n], info.params[n].min, info.params[n].max);
    ++changed;
    if (current == K::Limiter && home) { // LOOKAHEAD: its line from the pool while it looks ahead (as set_param)
        if (p[2] > 0 && !memory) take_memory(*home);
        else if (p[2] == 0 && memory) { home->give(memory); memory = nullptr; }
        write = 0;
    }
    update();
}

void Effect::set_param(unsigned index, int value) {
    if (index >= effect_params) return;
    const auto& info = effect_info(current).params[index];
    if (!info.label) return;
    p[index] = std::clamp<int>(value, info.min, info.max);
    ++changed;
    if (current == K::Limiter && index == 2 && home) { // LOOKAHEAD: its line from the pool while it looks ahead
        if (p[2] > 0 && !memory) take_memory(*home);
        else if (p[2] == 0 && memory) { home->give(memory); memory = nullptr; }
        write = 0;
    }
    update();
}

// Turns the parameters into what process() uses: a..e and the filters.
void Effect::update() {
    auto pct = [&](unsigned n) { return p[n] / 100.0f; };
    mix = 1;
    ratio = dsp::rate_ratio(); keep = dsp::model_frames(); noise_gain = dsp::noise_level();
    switch (current) {
    case K::Room: case K::Reverb: case K::Plate: case K::Shimmer: {
        float scale = ((current == K::Plate ? 0.55f : current == K::Room ? 0.6f : 0.8f) + pct(0) * 0.4f) * stretch();
        static const unsigned combs[] {1116, 1188, 1277, 1356}, passes[] {556, 441};
        float spread = 1 + pct(5) * 0.025f;
        for (unsigned n = 0; n < 4; ++n) {
            comb_length[n] = std::min(comb_room - 1, unsigned(combs[n] * scale));
            comb_length[n + 4] = std::min(comb_room - 1, unsigned(combs[n] * scale * spread));
        }
        for (unsigned n = 0; n < 2; ++n) { pass_length[n] = unsigned(passes[n] * scale); pass_length[n + 2] = unsigned(passes[n] * scale * spread); }
        for (unsigned n = 0; n < 8; ++n) comb_at[n] %= std::max(comb_length[n], 1u);
        for (unsigned n = 0; n < 4; ++n) pass_at[n] %= std::max(pass_length[n], 1u);
        // Decay time to comb feedback: -60 dB after `seconds` through the average comb.
        float seconds = std::clamp(time_seconds(p[1]), 0.2f, 12.0f);
        feedback = std::pow(10.0f, -3.0f * (1250 * scale) / (seconds * fs()));
        damp = dsp::fall_per_frame(pct(2) * (current == K::Plate ? 0.3f : 0.6f)); // the combs' low pass, its corner at any rate
        mix = pct(3);
        predelay = std::min(pre_length - 1, unsigned(pct(4) * 0.1f * fs()));
        if (current == K::Shimmer) {
            predelay = 0;
            // How much of the octave goes round again. The four combs raise the lowest frequencies the most, 0.03 of the
            // input each over 1 - feedback, and an octave up hardly moves those: past a gain of 1 round the loop the
            // sound grew for ever. So the loop's gain stays at 0.9 or less, and a high pass at 30 Hz (e, in
            // frames_of()) keeps out a steady offset, which is its own octave up.
            d = std::min(pct(4) * 0.5f, 0.9f * (1 - feedback) / (4 * 0.03f));
            e = 1 - std::exp(-two_pi * 30 / fs());
        }
        window = 2048.0f * dsp::device_frames(); // Shimmer's grains, 46 ms at any rate
        break;
    }
    case K::Looper:
        delay = std::clamp(unsigned(time_seconds(p[0]) * fs()), 64u, DelayPool::half - 1);
        write %= delay;
        a = pct(2); mix = pct(3);
        break;
    case K::PedalChorus:
        a = rate_hertz(p[0]) * 0.6f; b = pct(1);
        c = 1 - std::exp(-two_pi * (1500 + pct(2) * 7000) / fs()); // the dark wet of a bucket brigade
        mix = pct(3);
        break;
    case K::PedalPhaser: a = rate_hertz(p[0]) * 0.5f; b = pct(1); c = p[2] ? 0.6f : 0; mix = pct(3); break;
    case K::Spit: a = pct(0); b = pct(1); mix = pct(2); break;
    case K::Formant: {
        float at = pct(0) * 4, shift = std::exp2(p[2] / 12.0f);
        unsigned v = std::min(3u, unsigned(at));
        float frac = at - float(v);
        for (unsigned n = 0; n < 3; ++n) {
            float hz = (vowel_formants[v][n] + (vowel_formants[v + 1][n] - vowel_formants[v][n]) * frac) * shift;
            formant_g[n] = std::tan(dsp::pi * std::min(hz, fs() * 0.45f) / fs());
        }
        formant_k = 1.2f - pct(1) * 1.1f; // narrower bands with more RESO
        mix = pct(3);
        break;
    }
    case K::Echo: case K::TapeEcho: case K::PingPong:
        glide[1] = dsp::step_per_frame(1 - std::exp(-1.0f / (0.05f * float(dsp::model_rate)))); // SYNC's glide (roadmap P4)
        delay = std::min(DelayPool::half - 64, unsigned(time_seconds(p[0]) * fs()));
        a = pct(1);                                                   // feedback
        mix = pct(2);
        b = 1 - std::exp(-two_pi * (800 + pct(current == K::TapeEcho ? 4 : 3) * 9000) / fs()); // tone: lowpass in the loop
        c = current == K::TapeEcho ? pct(3) : 0;                       // wow
        if (current == K::TapeEcho) { // the drive into its saturation: 1.2, less where the echoes would never end
            float loop = a * 1.2f; // a repeat's level over the one before: 0.9 at FEEDBACK 75, then on to 0.97 at 95
            if (loop > 0.9f) loop = 0.9f + (loop - 0.9f) * (0.07f / 0.24f);
            e = a > 0 ? loop / a : 1.2f;
        }
        break;
    case K::Chorus: case K::Flanger:
        a = rate_hertz(p[0]); b = pct(1);
        c = current == K::Flanger ? p[2] / 100.0f : 0;
        mix = pct(current == K::Flanger ? 3 : 2);
        break;
    case K::Phaser: a = rate_hertz(p[0]); b = pct(1); c = pct(2); mix = pct(3); break;
    case K::AutoPan: case K::Tremolo: a = rate_hertz(p[0]); b = pct(1); c = float(p[2]); glide[0] = dsp::step_per_frame(0.01f); break;
    case K::Drive: case K::Fuzz:
        a = db(pct(0) * (current == K::Fuzz ? 40 : 24));
        b = 1 - std::exp(-two_pi * (1000 + pct(1) * 15000) / fs());
        mix = pct(2);
        break;
    case K::Tape: a = db(pct(0) * 18); c = pct(1); mix = pct(2); break;
    case K::Crush: a = std::exp2(float(p[0] - 1)); delay = 1 + unsigned(pct(1) * 31); mix = pct(2); break;
    case K::Eq: {
        float coefficients[5];
        float mid = 200 * std::pow(25.0f, pct(3));
        for (unsigned side = 0; side < 2; ++side) {
            shelf(coefficients, 120, float(p[0]), false);
            eq[side * 3] = {coefficients[0], coefficients[1], coefficients[2], coefficients[3], coefficients[4], eq[side * 3].z1, eq[side * 3].z2};
            peak(coefficients, mid, float(p[1]), 0.9f);
            eq[side * 3 + 1] = {coefficients[0], coefficients[1], coefficients[2], coefficients[3], coefficients[4], eq[side * 3 + 1].z1, eq[side * 3 + 1].z2};
            shelf(coefficients, 6000, float(p[2]), true);
            eq[side * 3 + 2] = {coefficients[0], coefficients[1], coefficients[2], coefficients[3], coefficients[4], eq[side * 3 + 2].z1, eq[side * 3 + 2].z2};
        }
        break;
    }
    case K::Filter: {
        float hz = 20.0f * std::exp2(pct(0) * 9.97f);
        svf_g = std::tan(dsp::pi * std::min(hz, fs() * 0.45f) / fs());
        svf_k = 2 - 1.9f * pct(1);
        break;
    }
    case K::Width: a = p[0] / 100.0f; break;
    case K::Compressor:
        a = float(p[0]); b = float(std::max(p[1], 1)); c = db(float(p[2]));
        d = follow(time_seconds(p[3]) * 0.1f); e = follow(time_seconds(p[4]));
        mix = pct(5);
        break;
    case K::Gate: // its level's fall, and the gain's way up
        a = db(float(p[0])); e = follow(time_seconds(p[1]));
        fall[0] = dsp::fall_per_frame(0.999f); glide[0] = dsp::step_per_frame(0.05f);
        break;
    case K::Transient: // the fast and slow levels' falls
        a = p[0] / 100.0f; b = p[1] / 100.0f; mix = pct(2);
        fall = {dsp::fall_per_frame(0.98f), dsp::fall_per_frame(0.9995f)};
        break;
    case K::Limiter: // LOOKAHEAD: frames the sound waits while the gain comes down to meet it
        a = db(float(p[0])); e = follow(time_seconds(p[1]) * 0.5f);
        delay = std::min(DelayPool::half - 1, unsigned(std::lround(p[2] * fs() / 1000)));
        break;
    default: update_extra(); break;
    }
}

float Effect::delayed(const float* line, unsigned at, float back) const {
    float position = float(at) + DelayPool::half - back;
    unsigned i = unsigned(position);
    float frac = position - float(i);
    float x0 = line[i % DelayPool::half], x1 = line[(i + 1) % DelayPool::half];
    return x0 + (x1 - x0) * frac;
}

void Effect::reverb(float& l, float& r) {
    float* pre = memory;
    pre[write % pre_length] = l; pre[pre_length + write % pre_length] = r;
    unsigned back = (write + pre_length - predelay) % pre_length;
    float in[2] {pre[back] * 0.03f, pre[pre_length + back] * 0.03f};
    float out[2] {0, 0};
    for (unsigned side = 0; side < 2; ++side) {
        for (unsigned n = side * 4; n < side * 4 + 4; ++n) {
            float* line = memory + comb_base + n * comb_room;
            float y = line[comb_at[n]];
            comb_filter[n] = y * (1 - damp) + comb_filter[n] * damp;
            line[comb_at[n]] = in[side] + comb_filter[n] * feedback;
            if (++comb_at[n] >= comb_length[n]) comb_at[n] = 0;
            out[side] += y;
        }
        for (unsigned n = side * 2; n < side * 2 + 2; ++n) {
            float* line = memory + pass_base + n * pass_room;
            float buffered = line[pass_at[n]];
            float y = -out[side] + buffered;
            line[pass_at[n]] = out[side] + buffered * 0.5f;
            if (++pass_at[n] >= pass_length[n]) pass_at[n] = 0;
            out[side] = y;
        }
    }
    l = out[0]; r = out[1];
}

// reverb() for a whole run of frames, a stage at a time: the predelay for every frame, then each comb line over
// them all, then each allpass. Every line runs on its own state alone, and each frame's sums are added in reverb()'s
// order, so a frame comes out as reverb() makes it; a line read along for the run, not one frame of eight lines at once.
void Effect::reverb_block(float* l, float* r, unsigned frames) {
    float* pre = memory;
    std::array<float, 128> in_l, in_r;
    for (unsigned f = 0; f < frames; ++f) {
        const unsigned at = write + f;
        pre[at % pre_length] = l[f]; pre[pre_length + at % pre_length] = r[f];
        unsigned back = (at + pre_length - predelay) % pre_length;
        in_l[f] = pre[back] * 0.03f; in_r[f] = pre[pre_length + back] * 0.03f;
        l[f] = 0; r[f] = 0;
    }
    for (unsigned side = 0; side < 2; ++side) {
        const float* in = side ? in_r.data() : in_l.data();
        float* out = side ? r : l;
        for (unsigned n = side * 4; n < side * 4 + 4; ++n) {
            float* line = memory + comb_base + n * comb_room;
            unsigned at = comb_at[n];
            const unsigned length = comb_length[n];
            float filter = comb_filter[n];
            for (unsigned f = 0; f < frames; ++f) {
                float y = line[at];
                filter = y * (1 - damp) + filter * damp;
                line[at] = in[f] + filter * feedback;
                if (++at >= length) at = 0;
                out[f] += y;
            }
            comb_at[n] = at;
            comb_filter[n] = filter;
        }
        for (unsigned n = side * 2; n < side * 2 + 2; ++n) {
            float* line = memory + pass_base + n * pass_room;
            unsigned at = pass_at[n];
            const unsigned length = pass_length[n];
            for (unsigned f = 0; f < frames; ++f) {
                float buffered = line[at];
                float y = -out[f] + buffered;
                line[at] = out[f] + buffered * 0.5f;
                if (++at >= length) at = 0;
                out[f] = y;
            }
            pass_at[n] = at;
        }
    }
    write += frames;
}

unsigned Effect::repeat_gap_frames(double quarter) const {
    if (!memory || bypass || mix <= 0) return 0;
    // These wet paths read older frames even when the delay has no tempo control.
    // Count serial stages in each path and the longest of its parallel taps.
    switch (current) {
    case K::Room: case K::Plate: case K::Reverb: case K::Shimmer: {
        unsigned path = 0;
        for (unsigned side = 0; side < 2; ++side) {
            const auto first = comb_length.begin() + 4 * side;
            path = std::max(path, *std::max_element(first, first + 4) + pass_length[2 * side] + pass_length[2 * side + 1]);
        }
        return predelay + path + (current == K::Shimmer ? unsigned(std::ceil(window)) + 2 : 1);
    }
    case K::Limiter: return latency(); // a pad insert delays its send and the input to the track chain
    case K::Looper: return delay + 1; // a recorded loop can play after RECORD is turned off
    case K::Chorus: return unsigned(std::ceil((0.015f + 0.007f * b) * fs())) + 2;
    case K::Flanger: return unsigned(std::ceil((0.003f + 0.0025f * b) * fs())) + 2;
    case K::PedalChorus: return unsigned(std::ceil((0.009f + 0.0045f * b) * fs())) + 2;
    case K::Ensemble: return unsigned(std::ceil(c + b + d * 0.0012f * fs())) + 2;
    case K::MultiChorus: return unsigned(std::ceil(c + b)) + 2;
    case K::Tape: return unsigned(std::ceil(0.005f * fs() * (1 + c * 0.6f))) + 2;
    case K::Vinyl: return unsigned(std::ceil((0.004f + c * 0.0025f) * fs())) + 2;
    case K::TapeEmu: return unsigned(std::ceil((0.008f + a * 0.003f + c * 0.004f) * fs())) + 2;
    default: break;
    }
    // The first wet frame goes through the predelay and one spring round trip.
    if (current == K::Spring) return predelay + std::max(comb_length[0], comb_length[1]) + 1;
    if (current == K::SampleDelay) return unsigned(std::ceil(std::max(a, b))) + 1;
    const int sync = delay_sync_param(current);
    if (sync < 0) return 0;
    const double beats = delay_sync_quarters(p[size_t(sync)]);
    // A synced read head glides from its last position towards the new tempo.
    double frames = beats > 0 ? std::max(double(synced), std::min(quarter * beats, double(DelayPool::half - 64))) : double(delay);
    if (current == K::TapeEcho) frames *= 1.0 + c * 0.004; // longest point of its wow
    if (current == K::DiffDelay) { // the four diffusers can delay the repeat on either side
        unsigned longest = 0;
        for (unsigned side = 0; side < 2; ++side) {
            unsigned path = 0;
            for (unsigned i = side * 4; i < side * 4 + 4; ++i) path += comb_length[i];
            longest = std::max(longest, path);
        }
        frames += longest;
    }
    return unsigned(std::ceil(frames)) + 2; // include the interpolated tap's last frame
}

float Effect::sync_back(float limit) {
    int index = delay_sync_param(current);
    double quarters = index >= 0 ? delay_sync_quarters(p[size_t(index)]) : 0;
    if (quarters <= 0) { synced = 0; return float(delay); }
    float target = std::clamp(float(quarters * effect_clock_now->quarter), 2.0f, limit);
    if (synced <= 0) synced = target;
    synced += (target - synced) * glide[1]; // about 50 ms to a new tempo
    return synced;
}

// Effect::process()'s frames for one kind: the switch below takes `Kind`, known here, so each kind's loop holds its
// own case alone.
template <EffectKind Kind>
void Effect::frames_of(float* left, float* right, unsigned frames, const float* heard_l, const float* heard_r) {
    if constexpr (Kind == K::Room || Kind == K::Reverb || Kind == K::Plate) { // the reverb a stage at a time (reverb_block())
        std::array<float, 128> wet_l, wet_r;
        for (unsigned from = 0; from < frames; from += 128) {
            const unsigned n = std::min(frames - from, 128u);
            std::copy(left + from, left + from + n, wet_l.begin());
            std::copy(right + from, right + from + n, wet_r.begin());
            reverb_block(wet_l.data(), wet_r.data(), n);
            for (unsigned f = 0; f < n; ++f) {
                float l = left[from + f], r = right[from + f];
                float m = blend();
                left[from + f] = l + (wet_l[f] - l) * m;
                right[from + f] = r + (wet_r[f] - r) * m;
            }
        }
        return;
    }
    float* line_l = memory;
    float* line_r = memory ? memory + DelayPool::half : nullptr;
    // Compressor: an envelope at or under comp_quiet cannot be over the threshold (1 % under it, far more than the
    // logarithm's rounding). There it passes at its gain alone, as the sums below would have it, their log and power
    // left out. No shortcut with a threshold under -119 dB, where the envelope's floor of 1e-6 could be over it.
    const bool comp_short = Kind == K::Compressor && a > -119.0f;
    const float comp_quiet = comp_short ? db(a) * 0.99f : 0.0f;
    // The echoes' SYNC: its note value and the tempo stand for the whole call, so what sync_back() looked up for
    // every frame is looked up once; each frame keeps only its glide.
    const bool syncs = Kind == K::Echo || Kind == K::TapeEcho || Kind == K::PingPong;
    const float sync_limit = float(DelayPool::half - 64);
    double sync_quarters = 0;
    float sync_target = 0;
    if (syncs) {
        int index = delay_sync_param(current);
        sync_quarters = index >= 0 ? delay_sync_quarters(p[size_t(index)]) : 0;
        if (sync_quarters > 0) sync_target = std::clamp(float(sync_quarters * effect_clock_now->quarter), 2.0f, sync_limit);
    }
    for (unsigned f = 0; f < frames; ++f) {
        float l = left[f], r = right[f], wet_l = l, wet_r = r;
        switch (Kind) {
        case K::Room: case K::Reverb: case K::Plate:
            reverb(wet_l, wet_r);
            ++write;
            break;
        case K::Shimmer: {
            // The reverb hears the input and its own sound an octave up, through the high pass (state: what it takes out).
            state[0] += (shimmer_l - state[0]) * e; state[1] += (shimmer_r - state[1]) * e;
            wet_l = l + (shimmer_l - state[0]) * d; wet_r = r + (shimmer_r - state[1]) * d;
            reverb(wet_l, wet_r);
            ++write;
            // Octave up: two taps read twice as fast as the line is written,
            // each faded in and out over the window, half a window apart.
            float* sl = memory + shift_base;
            float* sr = sl + shift_room;
            sl[shift_at] = wet_l; sr[shift_at] = wet_r;
            shift_phase += 1; if (shift_phase >= window) shift_phase -= window;
            float out[2] {0, 0};
            for (float offset : {0.0f, window / 2}) {
                float ph = std::fmod(shift_phase + offset, window), back = window - ph + 1;
                float g = std::sin(dsp::pi * ph / window);
                float at = float(shift_at) + shift_room - back;
                unsigned i = unsigned(at);
                float fr = at - float(i);
                const float* lines[2] {sl, sr};
                for (unsigned side = 0; side < 2; ++side) {
                    float x0 = lines[side][i % shift_room], x1 = lines[side][(i + 1) % shift_room];
                    out[side] += (x0 + (x1 - x0) * fr) * g * g; // sin² windows half a window apart sum to one
                }
            }
            if (++shift_at >= shift_room) shift_at = 0;
            shimmer_l = out[0]; shimmer_r = out[1];
            break;
        }
        case K::Looper: {
            // The loop plays under the input; RECORD on adds the input to it, KEEP fading what was there.
            float loop_l = line_l[write], loop_r = line_r[write];
            wet_l = l + loop_l; wet_r = r + loop_r;
            if (p[1]) { line_l[write] = dsp::soft_clip(loop_l * a + l); line_r[write] = dsp::soft_clip(loop_r * a + r); } // layers never run away
            if (++write >= delay) write = 0;
            break;
        }
        case K::PedalChorus: {
            lfo += a / fs(); lfo -= std::floor(lfo);
            float tri = 1 - 4 * std::fabs(lfo - 0.5f); // -1..1
            line_l[write] = (l + r) * 0.5f;            // one line, read twice for width
            float base = 0.009f * fs(), depth = 0.0045f * fs() * b;
            float w1 = dsp::soft_clip(delayed(line_l, write, base + depth * tri) * 1.3f) / 1.3f;
            float w2 = dsp::soft_clip(delayed(line_l, write, base - depth * tri) * 1.3f) / 1.3f;
            tone_l += (w1 - tone_l) * c; tone_r += (w2 - tone_r) * c;
            wet_l = (l + tone_l) * 0.7f; wet_r = (r + tone_r) * 0.7f;
            if (++write >= DelayPool::half) write = 0;
            break;
        }
        case K::PedalPhaser: {
            lfo += a / fs(); lfo -= std::floor(lfo);
            if ((f & 15) == 0) {
                float tri = 1 - 2 * std::fabs(2 * lfo - 1); // 0..1
                float hz = 160 * std::exp2(b * 3.8f * tri);
                float t = std::tan(dsp::pi * hz / fs());
                env2 = (t - 1) / (t + 1);
            }
            float x[2] {l + phaser_l * c, r + phaser_r * c};
            for (unsigned side = 0; side < 2; ++side)
                for (unsigned n = 0; n < 4; ++n) { auto& s = allpass[side][n]; float y = env2 * x[side] + s; s = x[side] - env2 * y; x[side] = y; }
            phaser_l = x[0]; phaser_r = x[1];
            wet_l = (l + x[0]) * 0.5f; wet_r = (r + x[1]) * 0.5f;
            break;
        }
        case K::Spit: {
            // Now and then a spit: a few milliseconds held, crushed and jumping in level.
            seed = seed * 1664525u + 1013904223u;
            if (!spit_left && (seed >> 8) % 100000 < unsigned(a * a * 120) && dsp::kept(seed, keep)) { // as often a second at any rate
                spit_left = unsigned(float(90 + (seed >> 4) % 900) * dsp::device_frames());   // 2-22 ms
                spit_gain = 0.4f + float((seed >> 12) % 100) / 60.0f;
            }
            float steps = std::exp2(10 - b * 7);
            if (spit_left) {
                --spit_left;
                unsigned every = 2 + unsigned(b * 14);
                if (dsp::every_model_frames(hold_count++, every, ratio)) { hold_l = std::round(l * steps) / steps; hold_r = std::round(r * steps) / steps; }
                wet_l = dsp::soft_clip(hold_l * spit_gain * 2) * 0.6f; wet_r = dsp::soft_clip(hold_r * spit_gain * 2) * 0.6f;
            } else {
                wet_l = dsp::soft_clip(l * (1 + b)) / (1 + b * 0.5f); wet_r = dsp::soft_clip(r * (1 + b)) / (1 + b * 0.5f);
            }
            break;
        }
        case K::Formant: {
            static constexpr float gains[3] {1.0f, 0.6f, 0.3f};
            float x[2] {l, r}, y[2] {0, 0};
            for (unsigned side = 0; side < 2; ++side)
                for (unsigned n = 0; n < 3; ++n) {
                    auto& s = formant[side * 3 + n];
                    float g = formant_g[n];
                    float hp = (x[side] - (formant_k + g) * s.s1 - s.s2) / (1 + g * (g + formant_k));
                    float bp = g * hp + s.s1, lp = g * bp + s.s2;
                    s.s1 = g * hp + bp; s.s2 = g * bp + lp;
                    y[side] += bp * formant_k * gains[n] * 1.6f; // band pass at unit peak, then weighted
                }
            wet_l = y[0]; wet_r = y[1];
            break;
        }
        case K::Echo: case K::TapeEcho: case K::PingPong: {
            float back; // SYNC: a note value (roadmap P4); else TIME. As sync_back(), its look-ups taken before the loop.
            if (sync_quarters <= 0) { synced = 0; back = float(delay); }
            else {
                if (synced <= 0) synced = sync_target;
                synced += (sync_target - synced) * glide[1]; // about 50 ms to a new tempo
                back = synced;
            }
            if (Kind == K::TapeEcho) { lfo += 0.6f / fs(); lfo -= std::floor(lfo); back *= 1 + c * 0.004f * std::sin(two_pi * lfo); }
            float dl = delayed(line_l, write, back), dr = delayed(line_r, write, back);
            tone_l += (dl - tone_l) * b; tone_r += (dr - tone_r) * b;
            float fl = tone_l * a, fr = tone_r * a;
            if (Kind == K::TapeEcho) { fl = dsp::soft_clip(fl * e); fr = dsp::soft_clip(fr * e); }
            if (Kind == K::PingPong) { line_l[write] = (l + r) * 0.5f + fr; line_r[write] = fl; }
            else { line_l[write] = l + fl; line_r[write] = r + fr; }
            wet_l = dl; wet_r = dr;
            if (++write >= DelayPool::half) write = 0;
            break;
        }
        case K::Chorus: case K::Flanger: {
            lfo += a / fs(); lfo -= std::floor(lfo);
            float base = Kind == K::Chorus ? 0.015f * fs() : 0.003f * fs(), depth = Kind == K::Chorus ? 0.007f * fs() : 0.0025f * fs();
            float ml = base + depth * b * std::sin(two_pi * lfo), mr = base + depth * b * std::sin(two_pi * (lfo + 0.25f));
            wet_l = delayed(line_l, write, ml); wet_r = delayed(line_r, write, mr);
            line_l[write] = l + wet_l * c; line_r[write] = r + wet_r * c;
            if (++write >= DelayPool::half) write = 0;
            break;
        }
        case K::Phaser: {
            lfo += a / fs(); lfo -= std::floor(lfo);
            if ((f & 15) == 0) {
                float hz = 300 * std::exp2(b * 3.5f * (0.5f + 0.5f * std::sin(two_pi * lfo)));
                float t = std::tan(dsp::pi * hz / fs());
                env2 = (t - 1) / (t + 1); // one allpass coefficient for all stages
            }
            float x[2] {l + phaser_l * c, r + phaser_r * c};
            for (unsigned side = 0; side < 2; ++side)
                for (auto& s : allpass[side]) { float y = env2 * x[side] + s; s = x[side] - env2 * y; x[side] = y; }
            phaser_l = x[0]; phaser_r = x[1];
            wet_l = (l + x[0]) * 0.5f; wet_r = (r + x[1]) * 0.5f;
            break;
        }
        case K::AutoPan: {
            lfo += a / fs(); lfo -= std::floor(lfo);
            float s = std::sin(two_pi * lfo) * b;
            wet_l = l * std::min(1.0f, 1 - s); wet_r = r * std::min(1.0f, 1 + s);
            break;
        }
        case K::Tremolo: {
            lfo += a / fs(); lfo -= std::floor(lfo);
            float wave = c ? (lfo < 0.5f ? 1.0f : -1.0f) : std::sin(two_pi * lfo);
            gain += ((1 - b * (0.5f - 0.5f * wave)) - gain) * glide[0]; // smoothed, so the square does not click
            wet_l = l * gain; wet_r = r * gain;
            break;
        }
        case K::Drive:
            tone_l += (dsp::soft_clip(l * a) - tone_l) * b; tone_r += (dsp::soft_clip(r * a) - tone_r) * b;
            wet_l = tone_l / std::sqrt(a) * 1.5f; wet_r = tone_r / std::sqrt(a) * 1.5f;
            break;
        case K::Fuzz: {
            auto fuzz = [&](float x) { x *= a; return x > 0 ? std::min(x, 0.6f) : std::max(x, -0.9f); };
            tone_l += (fuzz(l) - tone_l) * b; tone_r += (fuzz(r) - tone_r) * b;
            wet_l = tone_l; wet_r = tone_r;
            break;
        }
        case K::Tape: {
            lfo += 0.8f / fs(); lfo -= std::floor(lfo);
            float back = 0.005f * fs() * (1 + c * 0.6f * std::sin(two_pi * lfo));
            line_l[write] = l; line_r[write] = r;
            wet_l = dsp::soft_clip(delayed(line_l, write, back) * a) / std::sqrt(a);
            wet_r = dsp::soft_clip(delayed(line_r, write, back) * a) / std::sqrt(a);
            if (++write >= DelayPool::half) write = 0;
            break;
        }
        case K::Crush:
            if (dsp::every_model_frames(hold_count++, delay, ratio)) { hold_l = std::round(l * a) / a; hold_r = std::round(r * a) / a; } // held RATE's 44.1 kHz frames
            wet_l = hold_l; wet_r = hold_r;
            break;
        case K::Eq:
            wet_l = eq[2].run(eq[1].run(eq[0].run(l)));
            wet_r = eq[5].run(eq[4].run(eq[3].run(r)));
            break;
        case K::Filter: {
            float* io[2] {&wet_l, &wet_r};
            for (unsigned side = 0; side < 2; ++side) {
                auto& s = svf[side];
                float x = *io[side];
                float hp = (x - (svf_k + svf_g) * s.s1 - s.s2) / (1 + svf_g * (svf_g + svf_k));
                float bp = svf_g * hp + s.s1, lp = svf_g * bp + s.s2;
                s.s1 = svf_g * hp + bp; s.s2 = svf_g * bp + lp;
                *io[side] = p[2] == 0 ? lp : p[2] == 1 ? bp : hp;
            }
            break;
        }
        case K::Width: {
            float mid = (l + r) * 0.5f, side = (l - r) * 0.5f * a;
            wet_l = mid + side; wet_r = mid - side;
            break;
        }
        case K::Compressor: {
            float level = std::max(std::fabs(heard_l[f]), std::fabs(heard_r[f]));
            env = level > env ? level + (env - level) * d : level + (env - level) * e;
            float reduce = 0;
            if (!(comp_short && env <= comp_quiet)) { // near the threshold or over it (or not a number): worked out as ever
                float over = 20 * std::log10(std::max(env, 1e-6f)) - a;
                reduce = over > 0 ? over * (1 - 1 / b) : 0;
            }
            float g = reduce != 0 ? db(-reduce) * c : c; // db(-0) is 1 exactly
            wet_l = l * g; wet_r = r * g;
            break;
        }
        case K::Gate: {
            float level = std::max(std::fabs(heard_l[f]), std::fabs(heard_r[f]));
            env = level > env ? level : level + (env - level) * fall[0];
            float target = env > a ? 1.0f : 0.0f;
            gain = target > gain ? gain + (target - gain) * glide[0] : target + (gain - target) * e;
            wet_l = l * gain; wet_r = r * gain;
            break;
        }
        case K::Transient: {
            float level = std::max(std::fabs(l), std::fabs(r));
            env = level > env ? level + (env - level) * fall[0] : level + (env - level) * fall[1];   // fast
            env2 = level > env2 ? level + (env2 - level) * fall[1] : level + (env2 - level) * fall[1]; // slow
            float attack = (env - env2) / (env2 + 1e-3f), sustain = (env2 - env) / (env + 1e-3f);
            float g = std::clamp(1 + a * std::max(attack, 0.0f) + b * std::max(sustain, 0.0f), 0.0f, 4.0f);
            wet_l = l * g; wet_r = r * g;
            break;
        }
        case K::Limiter: {
            float level = std::max(std::fabs(l), std::fabs(r));
            if (delay && memory) { // looking ahead (roadmap P4): the sound `delay` frames late, the gain ready for it
                line_l[write] = l; line_r[write] = r;
                unsigned back = (write + DelayPool::half - delay) % DelayPool::half;
                float late_l = line_l[back], late_r = line_r[back];
                if (++write >= DelayPool::half) write = 0;
                // The loudest of the last `delay` frames, held that long, then let go at the release's pace.
                if (level >= env) { env = level; hold_count = delay; }
                else if (hold_count) --hold_count;
                else env = level + (env - level) * e;
                float target = env > a ? a / env : 1.0f;
                float& left_frames = state[0]; // the way down in hand: frames of it left, and its step a frame
                float& step = state[1];
                if (target < gain - step * left_frames) { step = (gain - target) / float(delay); left_frames = float(delay); } // lands as the peak comes out
                if (left_frames > 0) { gain -= step; left_frames -= 1; }
                else if (target > gain) gain = target + (gain - target) * e;
                wet_l = std::clamp(late_l * gain, -a, a); wet_r = std::clamp(late_r * gain, -a, a);
                l = late_l; r = late_r; // the dry side waits as long (MIX is always all wet; Bypass fades to it)
                break;
            }
            float target = level > a ? a / level : 1.0f;
            gain = target < gain ? target : target + (gain - target) * e;
            wet_l = l * gain; wet_r = r * gain;
            break;
        }
        default: break;
        }
        float m = blend();
        left[f] = l + (wet_l - l) * m;
        right[f] = r + (wet_r - r) * m;
    }
}

namespace {
// Kinds whose lines are run through whole, a frame at a time, with what comes back out of them heard. Once such an
// effect has given silence for longer than its lines are long, they hold nothing. Other kinds that keep sound in
// their memory (a Looper's loop) are never taken for empty.
bool empties(EffectKind k) {
    switch (k) {
    case K::Room: case K::Reverb: case K::Plate: case K::Shimmer: case K::Echo: case K::TapeEcho: case K::PingPong:
    case K::Chorus: case K::Flanger: case K::Tape: return true;
    default: return false;
    }
}
}

// Each kind as its frames_of() case moves it when nothing sounds: the place it writes at in its lines and its slow
// swing, a frame at a time. The places matter though the lines are empty: a delay reads at a fraction worked out
// from where it writes, and the same sound a different way round the line would differ in its last bits.
void Effect::rest(unsigned frames) {
    // As process(): these run nothing, so nothing moves.
    if (current == K::None || current == K::Plugin || !effect_info(current).built) return;
    if (needs_memory(current) && !memory) return;
    if (bypass && on <= 0) return;
    auto round = [&](unsigned& at, unsigned length) { // `frames` times: if (++at >= length) at = 0
        if (at < length) at = (at + frames) % length; // inside its line, as it always is: the same place in one step
        else for (unsigned f = 0; f < frames; ++f) if (++at >= length) at = 0;
    };
    auto reverb_places = [&] { // reverb() and reverb_block(): each comb and allpass round its own length
        for (unsigned n = 0; n < 8; ++n) round(comb_at[n], comb_length[n]);
        for (unsigned n = 0; n < 4; ++n) round(pass_at[n], pass_length[n]);
        write += frames;
    };
    float swing = 0;
    switch (current) {
    case K::Room: case K::Reverb: case K::Plate: reverb_places(); return;
    case K::Shimmer:
        reverb_places();
        for (unsigned f = 0; f < frames; ++f) { shift_phase += 1; if (shift_phase >= window) shift_phase -= window; }
        round(shift_at, shift_room);
        return;
    case K::Echo: case K::PingPong: round(write, DelayPool::half); return;
    case K::TapeEcho: round(write, DelayPool::half); swing = 0.6f / fs(); break;
    case K::Tape: round(write, DelayPool::half); swing = 0.8f / fs(); break;
    case K::Chorus: case K::Flanger: round(write, DelayPool::half); swing = a / fs(); break;
    case K::AutoPan: swing = a / fs(); break;
    case K::Crush: hold_count += frames; return; // its count of frames for RATE
    case K::Phaser: { // its swing every frame; its allpass coefficient from it at every sixteenth frame of a call, of which the last stays
        const float step = a / fs();
        const unsigned last = (frames - 1) & ~15u;
        for (unsigned f = 0; f < frames; ++f) {
            lfo += step; lfo -= std::floor(lfo);
            if (f == last) {
                float hz = 300 * std::exp2(b * 3.5f * (0.5f + 0.5f * std::sin(two_pi * lfo)));
                float t = std::tan(dsp::pi * hz / fs());
                env2 = (t - 1) / (t + 1);
            }
        }
        return;
    }
    default: return;
    }
    for (unsigned f = 0; f < frames; ++f) { lfo += swing; lfo -= std::floor(lfo); }
}

bool Effect::process_silent(float* left, float* right, unsigned frames) {
    static_assert(std::is_trivially_copyable_v<Effect>, "process_silent() keeps a copy of the effect, byte for byte");
    // No rest: memory still being cleared; a kind whose memory silence does not empty; sound held in its lines
    // that is not heard (no wet share), which could come back when its MIX is turned up.
    const bool off = bypass && on <= 0; // resting already: cleared before it runs again
    const bool may = !clearing() && (!memory || empties(current)) && (!memory || off || (mix > 0 && on > 0));
    if (!may) { process(left, right, frames); return false; }
    alignas(Effect) unsigned char kept[sizeof(Effect)];
    std::memcpy(kept, static_cast<const void*>(this), sizeof(Effect));
    process(left, right, frames);
    Effect* was = std::launder(reinterpret_cast<Effect*>(kept));
    was->rest(frames);
    if (std::memcmp(kept, static_cast<const void*>(this), sizeof(Effect)) == 0) return true;
    // Not to the byte. What may still differ: the running values that sound moves, where both the old and the new
    // are under rest_floor. A filter's last bits can go round for ever at 1e-38 under the flush to zero (a product
    // that small is flushed, a sum is not), and an echo takes minutes to fall from there to nothing: neither can be
    // heard, reach the output's lowest bit or come back. Everything else must be as rest() left it: its places and
    // swings, its parameters, whatever is not listed here.
    auto small = [](float& old, float now) { if (std::fabs(old) < rest_floor && std::fabs(now) < rest_floor) old = now; };
    small(was->env, env); small(was->env2, env2); small(was->gain, gain); small(was->hold_l, hold_l); small(was->hold_r, hold_r);
    small(was->tone_l, tone_l); small(was->tone_r, tone_r); small(was->phaser_l, phaser_l); small(was->phaser_r, phaser_r);
    small(was->shimmer_l, shimmer_l); small(was->shimmer_r, shimmer_r); small(was->spit_gain, spit_gain);
    for (size_t n = 0; n < svf.size(); ++n) { small(was->svf[n].s1, svf[n].s1); small(was->svf[n].s2, svf[n].s2); }
    for (size_t side = 0; side < allpass.size(); ++side) for (size_t n = 0; n < allpass[side].size(); ++n) small(was->allpass[side][n], allpass[side][n]);
    for (size_t n = 0; n < formant.size(); ++n) { small(was->formant[n].s1, formant[n].s1); small(was->formant[n].s2, formant[n].s2); }
    for (size_t n = 0; n < comb_filter.size(); ++n) small(was->comb_filter[n], comb_filter[n]);
    for (size_t n = 0; n < chirp.size(); ++n) small(was->chirp[n], chirp[n]);
    for (size_t n = 0; n < state.size(); ++n) small(was->state[n], state[n]);
    for (size_t n = 0; n < eq.size(); ++n) { small(was->eq[n].z1, eq[n].z1); small(was->eq[n].z2, eq[n].z2); }
    return std::memcmp(kept, static_cast<const void*>(this), sizeof(Effect)) == 0;
}

void Effect::process(float* left, float* right, unsigned frames) {
    const float* keyed_l = key_l; // what set_key() gave this call (roadmap P4)
    const float* keyed_r = key_r;
    key_l = key_r = nullptr;
    if (current == K::None || current == K::Plugin || !effect_info(current).built) return; // a plug-in: the host runs it
    if (needs_memory(current) && !memory) return; // the pool ran out: sound passes through
    // Bypass fades the effect out (blend()), then it rests; back again, it starts from silence, so no echo or
    // tail it held when it stopped comes back long after.
    fade_step = 1.0f / std::max(bypass_seconds * fs(), 1.0f);
    if (bypass && on <= 0) { resting = true; return; }
    if (resting) { clear(); resting = false; }
    if (memory && cleared < DelayPool::block_floats) { // a block being cleared, a slice a call: until it is done the effect
        unsigned n = std::min(clear_slice, DelayPool::block_floats - cleared); // sounds as with an empty line (its dry share)
        std::fill(memory + cleared, memory + cleared + n, 0.0f);
        cleared += n;
        if (cleared < DelayPool::block_floats) {
            float keep = 1 - mix * on;
            for (unsigned f = 0; f < frames; ++f) { left[f] *= keep; right[f] *= keep; }
            return;
        }
    }
    if (current >= K::DiffDelay) { process_extra(left, right, frames); return; }
    const float* heard_l = keyed_l ? keyed_l : left; // a keyed Compressor or Gate hears its key (roadmap P4)
    const float* heard_r = keyed_r ? keyed_r : right;
    // The frame loop for this kind (frames_of()): its switch settled when compiled, not once a frame.
    switch (current) {
    case K::Room: frames_of<K::Room>(left, right, frames, heard_l, heard_r); break;
    case K::Reverb: frames_of<K::Reverb>(left, right, frames, heard_l, heard_r); break;
    case K::Plate: frames_of<K::Plate>(left, right, frames, heard_l, heard_r); break;
    case K::Shimmer: frames_of<K::Shimmer>(left, right, frames, heard_l, heard_r); break;
    case K::Echo: frames_of<K::Echo>(left, right, frames, heard_l, heard_r); break;
    case K::TapeEcho: frames_of<K::TapeEcho>(left, right, frames, heard_l, heard_r); break;
    case K::PingPong: frames_of<K::PingPong>(left, right, frames, heard_l, heard_r); break;
    case K::Looper: frames_of<K::Looper>(left, right, frames, heard_l, heard_r); break;
    case K::Chorus: frames_of<K::Chorus>(left, right, frames, heard_l, heard_r); break;
    case K::Flanger: frames_of<K::Flanger>(left, right, frames, heard_l, heard_r); break;
    case K::Phaser: frames_of<K::Phaser>(left, right, frames, heard_l, heard_r); break;
    case K::PedalChorus: frames_of<K::PedalChorus>(left, right, frames, heard_l, heard_r); break;
    case K::PedalPhaser: frames_of<K::PedalPhaser>(left, right, frames, heard_l, heard_r); break;
    case K::AutoPan: frames_of<K::AutoPan>(left, right, frames, heard_l, heard_r); break;
    case K::Tremolo: frames_of<K::Tremolo>(left, right, frames, heard_l, heard_r); break;
    case K::Drive: frames_of<K::Drive>(left, right, frames, heard_l, heard_r); break;
    case K::Tape: frames_of<K::Tape>(left, right, frames, heard_l, heard_r); break;
    case K::Crush: frames_of<K::Crush>(left, right, frames, heard_l, heard_r); break;
    case K::Spit: frames_of<K::Spit>(left, right, frames, heard_l, heard_r); break;
    case K::Fuzz: frames_of<K::Fuzz>(left, right, frames, heard_l, heard_r); break;
    case K::Eq: frames_of<K::Eq>(left, right, frames, heard_l, heard_r); break;
    case K::Filter: frames_of<K::Filter>(left, right, frames, heard_l, heard_r); break;
    case K::Formant: frames_of<K::Formant>(left, right, frames, heard_l, heard_r); break;
    case K::Width: frames_of<K::Width>(left, right, frames, heard_l, heard_r); break;
    case K::Compressor: frames_of<K::Compressor>(left, right, frames, heard_l, heard_r); break;
    case K::Gate: frames_of<K::Gate>(left, right, frames, heard_l, heard_r); break;
    case K::Transient: frames_of<K::Transient>(left, right, frames, heard_l, heard_r); break;
    case K::Limiter: frames_of<K::Limiter>(left, right, frames, heard_l, heard_r); break;
    default: frames_of<K::None>(left, right, frames, heard_l, heard_r); break;
    }
}

} // namespace melodee
