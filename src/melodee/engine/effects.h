// SPDX-License-Identifier: MIT
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#pragma once
#include "melodee/engine/dsp.h"
#include "melodee/engine/effect_info.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>

// Melodee's effects, written for sample-base: one Effect object per chain
// slot, changed in place on the audio thread. Effects that need delay
// memory (reverbs, echoes, chorus, flanger, tape) take a block from a pool
// made up front, so nothing allocates while audio runs; when the pool is
// used up the effect passes sound through untouched.
namespace melodee {

class DelayPool {
public:
    static constexpr unsigned blocks = 48;
    static constexpr unsigned half = 144000;          // 1.5 s at 96 kHz (3.3 s at 44.1), one channel
    static constexpr unsigned block_floats = 2 * half;
    // `count` blocks (a print host's pool holds only what its one track's chains need).
    explicit DelayPool(unsigned count = blocks);
    // A free block (nullptr when none is), never cleared here: one never written since it was cleared first
    // (`clean` true), else the effect clears it a slice a block (Effect::process), so a project's load or a new kind
    // never stops the audio thread for the 1.1 MB a block holds.
    float* take(bool& clean);
    void give(float* block);
    unsigned free_blocks() const { unsigned n = 0; for (bool u : used) n += !u; return n; }
    // Off the audio thread while it is parked (EngineHost::park, a project load): every free block written since it
    // was last cleared is cleared now, so the next effect to take one finds it clean. Returns the blocks cleared.
    unsigned scrub();
private:
    std::unique_ptr<float[]> memory;
    std::array<bool, blocks> used {}, dirty {};
};

// The song's clock as tempo-synced effects hear it (Pumper), and the
// transport plug-ins hear (plugin/plugin_rack.cpp): the host sets it at the
// start of each block, before any effect runs. Audio thread only.
struct EffectClock {
    double quarter = 22050; // samples a quarter note
    double beats = 0;       // quarter notes since Play (running on while stopped), at the block's start
    // For plug-ins: the song plays (after any count-in), where it is at the block's start in quarter notes from its
    // top (Song: from bar 1 of the song; held where it stopped), the tempo and the time signature.
    bool playing = false;
    double song = 0;
    double bpm = 120;
    unsigned sig_beats = 4, sig_unit = 4; // 4/4
    uint64_t block = 0;     // which block: a plug-in heard in parts of a block counts on from its start
    // How many times `playing` has turned, on or off: a Stop and a Play taken before one block leave `playing` and the
    // place as they were, and count two here (melodee-hdslave: a sleeping plug-in is woken for them).
    uint32_t turns = 0;
    // The loop the song's place goes round while it plays, for plug-ins: on Song with its loop braced and the place
    // inside the brace (the mixdown plays the song once: none), from and to in quarter notes as `song` counts them.
    // Patterns play on with `song` counting up (each loops on its own; the place never goes back): none.
    bool looping = false;
    double loop_from = 0, loop_to = 0;
    // melodee-hdslave: where the bars count from, in quarter notes as `song` counts them, and how many whole bars came
    // before it. The Song: 0 and 0. Patterns with a time signature of their own (issue 93): the lead pattern's launch
    // in another signature starts the bars again there, in the new signature, so a bar's start is
    // bar_from + n bars of sig_beats / sig_unit, not a multiple of one bar from the top.
    double bar_from = 0;
    uint32_t bars_before = 0;
};
// The live host's clock, which its render workers read too. A print host (EngineHost::Lean) renders beside it on
// another thread with its own: it points effect_clock_now at that for its thread at the start of each block.
inline EffectClock effect_clock;
inline thread_local const EffectClock* effect_clock_now = &effect_clock;

bool effect_needs_memory(EffectKind kind); // delay memory from the pool

class Effect {
public:
    // How long Bypass takes to fade the effect out or in again (a cut between wet and dry clicks).
    static constexpr float bypass_seconds = 0.01f;
    void set_kind(EffectKind kind, DelayPool& pool, bool ready = true); // sets the kind's initial parameters too (ready: worked out now)
    void set_param(unsigned index, int value);
    // All six at once, worked out once (a project's load sets every effect: one update() each, not one a parameter).
    void set_params(const std::array<int16_t, effect_params>& values);
    // Bypassed, the effect fades out over bypass_seconds, then rests; when it comes back it starts from
    // silence (clear()), never from the echoes and tails it held when it stopped.
    void set_bypass(bool on) { bypass = on; ++changed; }
    EffectKind kind() const { return current; }
    bool bypassed() const { return bypass; }
    int param(unsigned index) const { return index < effect_params ? p[index] : 0; }
    void process(float* left, float* right, unsigned frames);
    // Forget everything it holds (delay lines, filters, envelopes), keeping its kind and parameters. Its delay memory is
    // cleared a slice a block from its next process(), which passes the sound through dry until it is all clear.
    void clear();
    bool clearing() const { return memory && cleared < DelayPool::block_floats; }
    // Frames to allow for the first wet signal or a later repeat at the current tempo.
    unsigned repeat_gap_frames(double quarter) const;
    bool holding_memory() const { return memory != nullptr; } // a kind that needs delay memory got a block
    // Off the audio thread while it is parked (a project load): what is left of its delay memory cleared now, so its
    // first process() plays it whole instead of passing the sound through dry while a slice a block is cleared.
    void finish_clearing() {
        if (!clearing()) return;
        std::fill(memory + cleared, memory + DelayPool::block_floats, 0.0f);
        cleared = DelayPool::block_floats;
        ++changed;
    }
    // Resting. An effect that hears silence and holds nothing gives
    // silence, and nothing in it moves but its slow swings: its host need not run it (EngineHost::run_chain()).
    //
    // process_silent(): process() for a block its caller knows is silent going in. True when the effect came out of
    // it as rest(frames) would have left it: to the last byte, but for running values under rest_floor, which may
    // still be turning over. It holds nothing that can still be heard. Kinds that keep sound in their memory which
    // silence does not flush out (a Looper's loop) never say so. The caller still looks at what came out.
    bool process_silent(float* left, float* right, unsigned frames);
    // What process() does to such an effect over `frames` of silence: its swings move on, a frame at a time as
    // there, and so does the place it writes at in its (empty) lines, so that it wakes exactly where it would have been.
    void rest(unsigned frames);
    // What counts as silence for resting: under 2^-95 (2.5e-29, -571 dB). The output's lowest bit is 4.7e-10, so
    // twenty such sounds, through any gain an effect or the compressor has, stay a trillion trillion times under it.
    static constexpr float rest_floor = 0x1p-95f;
    // Moves with every change from outside (its kind, a parameter, Bypass, a clear): a resting chain wakes.
    uint32_t changes() const { return changed; }
    // Roadmap P4, delay compensation: frames its output lags its input (a Limiter's LOOKAHEAD; 0 for the rest, and
    // bypassed or out of memory).
    unsigned latency() const { return current == EffectKind::Limiter && memory && !bypass ? delay : 0; }
    // Roadmap P4: what a Compressor's or Gate's detector hears for the next process() only (another track or bus,
    // `frames` of it); nullptr: what goes through it.
    void set_key(const float* left, const float* right) { key_l = left; key_r = right; }

private:
    struct Biquad {
        float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
        float run(float x) { float y = b0 * x + z1; z1 = b1 * x - a1 * y + z2; z2 = b2 * x - a2 * y; return y; }
    };
    struct Svf { float s1 = 0, s2 = 0; };
    void update();
    void reset_state(); // the running state back to silence (not the delay memory)
    // This frame's share of the wet sound: the kind's mix, times Bypass's fade as it moves a frame on.
    float blend() {
        float aim = bypass ? 0.0f : 1.0f;
        if (on != aim) on = aim > on ? std::min(aim, on + fade_step) : std::max(aim, on - fade_step);
        return mix * on;
    }
    void update_extra();                                    // the parity phase 7 effects (effects_extra.cpp)
    void process_extra(float* left, float* right, unsigned frames);
    template <EffectKind Kind> void extra_frames_of(float* left, float* right, unsigned frames);
    void reverb(float& l, float& r);
    void reverb_block(float* l, float* r, unsigned frames); // reverb() for a run of up to 128 frames, a stage at a time
    template <EffectKind Kind> void frames_of(float* left, float* right, unsigned frames, const float* heard_l, const float* heard_r);
    float delayed(const float* line, unsigned at, float back) const; // fractional read behind `at`
    // SYNC (roadmap P4): the delay's time this frame, gliding to the note value's at the clock's tempo (a tempo change
    // bends the echoes as a tape's speed would, never clicks); `limit` the line's reach. Off: the TIME it was given.
    float sync_back(float limit);
    float synced = 0; // frames, as it glides; 0 not yet set
    uint32_t changed = 0; // changes()

    EffectKind current = EffectKind::None;
    bool bypass = false;
    float on = 1, fade_step = 1;  // Bypass's fade: 1 heard, 0 bypassed; and how far it moves a frame
    bool resting = false;         // bypassed and faded out: not run, and cleared before it runs again
    std::array<int, effect_params> p {};
    float* memory = nullptr;
    DelayPool* home = nullptr; // the pool set_kind() took from: a Limiter takes a block only once it looks ahead
    unsigned cleared = DelayPool::block_floats; // of `memory`, floats cleared so far; all: ready
    static constexpr unsigned clear_slice = 16384; // floats cleared a process() call: about 10 us on the MPC
    void take_memory(DelayPool& pool);           // a block from the pool, to be cleared unless it is clean
    const float* key_l = nullptr; // set_key(): the detector's for this process() (roadmap P4)
    const float* key_r = nullptr;
    unsigned write = 0;

    // Derived values (update()).
    float mix = 1, a = 0, b = 0, c = 0, d = 0, e = 0;
    unsigned delay = 0;
    std::array<Biquad, 12> eq {}; // EQ: six; Amp sim: its tone stack and cabinet, three each a side
    float svf_g = 0.5f, svf_k = 1;
    // Per-frame constants written for 44.1 kHz frames, at the device's rate (dsp.h; the same at 44.1 kHz):
    // falls and one-pole steps (whose, update() says), white noise's level, the share of a frame's chance
    // kept, Shimmer's window (frames), and the rates' ratio for counts of 44.1 kHz frames (Crush, Spit, Tape).
    std::array<float, 2> fall {1, 1}, glide {0, 0};
    float noise_gain = 1, keep = 1, window = 2048;
    dsp::RateRatio ratio {};

    // Running state.
    float lfo = 0, env = 0, env2 = 0, gain = 1, hold_l = 0, hold_r = 0, tone_l = 0, tone_r = 0;
    unsigned hold_count = 0;
    std::array<Svf, 2> svf {};
    std::array<std::array<float, 6>, 2> allpass {};
    float phaser_l = 0, phaser_r = 0;
    // Shimmer: an octave-up shifter in the reverb's feedback; Spit: its spits; Formant: three band passes a side.
    unsigned shift_at = 0, spit_left = 0;
    float shift_phase = 0, shimmer_l = 0, shimmer_r = 0, spit_gain = 1;
    uint32_t seed = 0x9e3779b9u;
    std::array<Svf, 6> formant {};
    std::array<float, 3> formant_g {};
    float formant_k = 1;
    // Reverb: four combs and two allpasses a side, after a predelay, inside `memory`.
    std::array<unsigned, 8> comb_length {}, comb_at {};
    std::array<float, 8> comb_filter {};
    std::array<unsigned, 4> pass_length {}, pass_at {};
    unsigned predelay = 0;
    float feedback = 0, damp = 0;
    // Parity phase 7: Spring's dispersion (first-order allpasses, twelve a side),
    // Multi-chorus's voices, and small running values the newer effects keep.
    std::array<float, 24> chirp {};
    std::array<float, 6> voice_phase {};
    std::array<float, 8> state {};
};

} // namespace melodee
