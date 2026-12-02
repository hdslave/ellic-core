// SPDX-License-Identifier: MIT
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#include "melodee/engine/stock_comp.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace melodee::stock {

namespace {

// A value from its 0..1 as the stock app's parameter types give it: min + (max - min) x value^curve.
float scaled(float value, float min, float max, float curve) {
    return std::fma(max - min, std::pow(value, curve), min);
}
// The processor's reciprocal estimate (8 bits), as the stock app's saturator divides by it.
float reciprocal_estimate(float x) {
    uint32_t bits;
    std::memcpy(&bits, &x, 4);
    const uint32_t exponent = (bits >> 23) & 0xff;
    if (exponent == 0 || exponent >= 253) return 1.0f / x;
    uint32_t a = 256 + ((bits >> 15) & 0xff);
    a = a * 2 + 1;
    const uint32_t b = (1u << 19) / a;
    const uint32_t r = (b + 1) / 2;
    const uint32_t out = (bits & 0x80000000u) | ((253 - exponent) << 23) | ((r & 0xff) << 15);
    float f;
    std::memcpy(&f, &out, 4);
    return f;
}
// dB of a gain, -100 below -100 dB.
float to_db(float v) {
    if (!(v > 0)) return -100.0f;
    const float l = std::log10(v);
    return l > -5.0f ? l * 20.0f : -100.0f;
}
// A gain from dB through the stock app's rational fit.
float from_db(float x) {
    const float c1 = 0x1.6fb836p-31f, c2 = 0x1.764b24p-23f, c3 = 0x1.63961ep-16f, c4 = 0x1.821294p-10f,
                c5 = 0x1.d791b8p-5f;
    const float p = std::fma(x, c1, c2), q = std::fma(-x, c1, c2);
    float n = std::fma(p, x, c3), d = std::fma(x, q, -c3);
    n = std::fma(n, x, c4);
    d = std::fma(d, x, c4);
    n = std::fma(n, x, c5);
    d = std::fma(d, x, -c5);
    n = std::fma(n, x, 1.0f);
    d = std::fma(d, x, 1.0f);
    return n / d;
}
constexpr float step_256 = 1.0f / 256.0f;

} // namespace

float comp_attack_ms(float value) { return scaled(value, 0.1f, 150.0f, 2.5f); }
float comp_release_ms(float value) { return scaled(value, 3.0f, 300.0f, 1.25f); }
float comp_amount_percent(float value) { return scaled(value, 0.0f, 100.0f, 2.0f / 3.0f); }
float comp_boost_percent(float value) { return scaled(value, 0.0f, 100.0f, 1.25f); }

void ColorCompressor::Glide::set(float v) {
    to = v;
    count = 256;
    step = (v - cur) * step_256;
}

float ColorCompressor::Glide::tick() {
    if (count < 0) return to;
    cur = std::fma(-static_cast<float>(count), step, to);
    --count;
    return cur;
}

void ColorCompressor::prepare(float sample_rate, unsigned frames) {
    rate = sample_rate;
    frames_per_block = std::max(1u, frames);
    filled = 0;
    shown = 1;
    if (ring.capacity() < 1536) ring.reserve(1536);
    attack_ms = release_ms = 0;
    held = 0;
    threshold.at(-10.0f);
    ratio.at(50.0f);
    knee.at(10.0f);
    makeup.at(1.0f);
    mix.at(0.0f);
    drive.at(0.0f);
    boost.at(1.0f);
    hard_knee = true;
    at = 0;
    hold = -1;
    ring.assign(std::max<size_t>(1, static_cast<size_t>(rate * 0.5f / static_cast<float>(frames_per_block))), 1.0f);
    block_low = 1;
    // The stock processor's own setup after that: the knee glides to -1 (soft, as the hard-knee flag is read before
    // the glide ends), no mix, the makeup on and at 1; then every value.
    knee.set(-1.0f);
    hard_knee = false;
    mix.set(0.0f);
    makeup.at(1.0f);
    started = true;
    const CompValues v = now;
    now.attack = now.release = now.amount = now.boost = now.color = now.bypass = -1; // every value set again
    set(v);
}

void ColorCompressor::set_attack(float ms) {
    if (ms == attack_ms) return;
    attack_ms = ms;
    const double t = static_cast<double>(ms * 0.001f * rate);
    attack_coef.set(static_cast<float>(std::exp(-0.9996723408132061 / t)));
}

void ColorCompressor::set_release(float ms) {
    if (ms == release_ms) return;
    release_ms = ms;
    const double t = static_cast<double>(ms * 0.001f * rate);
    release_coef.set(static_cast<float>(std::exp(-0.9996723408132061 / t)));
}

void ColorCompressor::set_ratio(float r) {
    const float old = ratio.to;
    ratio.set(r);
    if (ring.empty()) return;
    if (!(r >= old)) hold = at;
    bool scan = false;
    if (ring[at] == lowest) scan = hold < 0;
    const float low = block_low;
    ring[at] = low;
    at = static_cast<int>((at + 1) % static_cast<int>(ring.size()));
    if (at == hold) hold = -1;
    float to = low;
    if (scan) {
        to = *std::min_element(ring.begin(), ring.end());
        if (to == lowest) return;
    } else if (!(low < lowest || r < old)) {
        return;
    }
    lowest = to;
    makeup.set(std::min(1.0f / to, 100.0f));
}

void ColorCompressor::set_amount(float percent) {
    amount = percent * 0.01f;
    const float a = amount;
    const float five = a * 5.0f;
    const float r = std::fma(std::pow(a, five + 1.0f), 59.0f, 1.0f);
    float t = five / std::fma(a, 4.0f, 1.0f);
    t = t > 0x1.fef9dcp-1f ? 0x1.0624dep-9f : std::min(1.0f - t, 1.0f);
    set_ratio(r);
    threshold.set(to_db(t));
    const bool color = color_on;
    mix.set(std::max(std::min(a - (color ? 0x1.99999ap-4f : 0.25f), 1.0f), 0.0f));
    if (color) drive.set(a);
}

void ColorCompressor::set(const CompValues& v) {
    const CompValues was = now;
    now = v;
    if (!started) return;
    set_attack(comp_attack_ms(v.attack));
    set_release(comp_release_ms(v.release));
    // In the stock app's order; Amount reads Color as it was set last.
    if (v.amount != was.amount) set_amount(comp_amount_percent(v.amount));
    if (v.boost != was.boost) {
        const float b = comp_boost_percent(v.boost) * 0.01f;
        boost.set(b + 1.0f);
    }
    if (v.color != was.color) {
        color_on = v.color >= 0.5f;
        drive.set(color_on ? amount : 0.0f);
    }
    if ((v.bypass >= 0.5f) != (was.bypass >= 0.5f) && v.bypass < 0.5f) {
        // Bypass off: the makeup back at 1 and the threshold and ratio where they go.
        makeup.at(1.0f);
        threshold.at(threshold.to);
        ratio.at(ratio.to);
    }
}

float ColorCompressor::follow(float x) {
    const float a = attack_coef.tick(), r = release_coef.tick();
    const float coef = held >= x ? r : a;
    held = std::max(std::fma(held - x, coef, x), 0.0f);
    const float out = std::sqrt(held);
    return out > 0 ? to_db(out) : -96.0f;
}

float ColorCompressor::gain_of(float mid) {
    const float level = follow(mid * mid);
    const float thr = threshold.tick(), rat = ratio.tick(), k = knee.tick();
    const float over = level - thr;
    float db = 0;
    if (hard_knee) {
        if (level > thr) db = over / rat + (thr - level);
    } else if (k * k < over * over * 4.0f) {
        if (!(k >= over + over)) db = over / rat + (thr - level);
    } else {
        const float s = std::fma(k, 0.5f, over);
        db = (1.0f / rat - 1.0f) * 0.5f * (s * s) / k;
    }
    const float gain = from_db(db);
    block_low = std::min(block_low, gain);
    return gain;
}

void ColorCompressor::block_end() {
    if (ring.empty()) return;
    bool scan = false;
    if (ring[at] == lowest) scan = hold < 0;
    const float low = block_low;
    ring[at] = low;
    at = static_cast<int>((at + 1) % static_cast<int>(ring.size()));
    if (at == hold) hold = -1;
    float to = low;
    if (scan) {
        to = *std::min_element(ring.begin(), ring.end());
        if (to == lowest) return;
    } else if (!(low < lowest)) {
        return;
    }
    lowest = to;
    makeup.set(std::min(1.0f / to, 100.0f));
}

void ColorCompressor::process(float* left, float* right, unsigned frames) {
    if (now.bypass >= 0.5f) { shown = 1; return; }
    for (unsigned n = 0; n < frames; ++n) {
        if (filled == 0) block_low = 1;
        const float b = boost.tick();
        float l = left[n] * b, r = right[n] * b;
        const float gain = gain_of((l + r) * 0.5f);
        const float mk = std::max(makeup.tick(), 1.0f);
        const float d = drive.tick(), k = mix.tick();
        const float g = gain * mk;
        l *= g;
        r *= g;
        const float inv = reciprocal_estimate(std::fma(-d, 6.0f, 18.0f));
        auto shape = [inv](float v) {
            const float sign = v > 0 ? 1.0f : -1.0f;
            const float t = v * sign * inv;
            const float u = (2.0f - t) * t;
            const float w = (2.0f - u) * u;
            return (2.0f - w) * (w * sign);
        };
        left[n] = std::fma(shape(l) - l, k, l);
        right[n] = std::fma(shape(r) - r, k, r);
        if (++filled == frames_per_block) {
            filled = 0;
            shown = block_low;
            block_end();
        }
    }
}

} // namespace melodee::stock
