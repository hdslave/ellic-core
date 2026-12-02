// SPDX-License-Identifier: MIT
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#include "melodee/engine/stock_pad.h"
#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>

namespace melodee::stock {

const FilterTables& filter_tables(float rate) {
    // Found without a lock (the audio thread's voices); made under one, once a rate, and kept for good.
    static std::array<std::atomic<const FilterTables*>, 16> made {};
    for (const auto& m : made)
        if (const FilterTables* t = m.load(std::memory_order_acquire); t && t->rate == rate) return *t;
    static std::mutex lock;
    std::lock_guard<std::mutex> hold(lock);
    for (const auto& m : made)
        if (const FilterTables* t = m.load(std::memory_order_acquire); t && t->rate == rate) return *t;
    auto t = std::make_unique<FilterTables>();
    t->rate = rate;
    const double sr = rate, top = std::min(20000.0, sr * 0.5) / 20.0, two_pi = 6.283185307179586;
    for (unsigned i = 0; i <= 1024; ++i) {
        const double x = double(float(i * (1.0 / 1024))), hz = std::pow(top, x) * 20.0;
        const double half = hz * 0.5 * two_pi / sr; // the 2-pole's angle: half the frame's
        t->two_pole[i] = std::sin(half) == 0 ? 0.0f : float(2.0 * (1.0 - std::cos(half)) / std::sin(half));
        const double w = hz * two_pi / sr;
        t->one_pole[i] = std::cos(w) == 0 ? 0.0f : float((1.0 - std::sin(w)) / std::cos(w));
        const double c = std::cos(w);
        t->low_one[i] = float(1.0 - ((2.0 - c) - std::sqrt((3.0 - c) * (1.0 - c))));
    }
    t->glide = float(std::exp(-two_pi * (1000.0 / (sr * 1.5))));
    for (auto& m : made)
        if (!m.load(std::memory_order_relaxed)) { m.store(t.get(), std::memory_order_release); return *t.release(); }
    static FilterTables spare; // more rates than places: the last one asked for (not met in practice)
    spare = *t;
    return spare;
}

float table_at(const std::array<float, 1025>& table, float cutoff) {
    const float at = std::clamp(cutoff, 0.0f, 1.0f) * 1024.0f;
    const int i = int(at);
    const int j = (i + 1) & ~((i >> 10) & 1); // the last point twice
    return table[size_t(i)] + (at - float(i)) * (table[size_t(j)] - table[size_t(i)]);
}

namespace {
using K = FilterKind;
// Stages of a kind's state-variable filter (1 for the 2-pole types).
unsigned stages(K kind) {
    switch (kind) {
    case K::Lp4: case K::Hp4: case K::Bp4: case K::Bs4: case K::Bb4: return 2;
    case K::Lp6: case K::Hp6: case K::Bp6: case K::Bs6: case K::Bb6: return 3;
    case K::Lp8: case K::Hp8: case K::Bp8: case K::Bs8: case K::Bb8: return 4;
    default: return 1;
    }
}
} // namespace

FilterKind kind_of_type(int type) {
    static constexpr K kinds[] {K::Off, K::Lp1, K::Lp2, K::Lp4, K::Lp6, K::Lp8, K::Hp1, K::Hp2, K::Hp4, K::Hp6, K::Hp8,
                                K::Bp2, K::Bp4, K::Bp6, K::Bp8, K::Bs2, K::Bs4, K::Bs6, K::Bs8, K::Bb2, K::Bb4, K::Bb6, K::Bb8};
    if (type == 29) return K::Classic;
    return type > 0 && type < int(std::size(kinds)) ? kinds[type] : K::Off;
}

void Filter::coefficients(float cutoff, float reso, float& g_out, float& k_out, float& d_out) const {
    if (type == FilterKind::Hp1) { g_out = table_at(tables->one_pole, cutoff); k_out = d_out = 0; return; }
    if (type == FilterKind::Lp1) { g_out = table_at(tables->low_one, cutoff); k_out = d_out = 0; return; }
    const float gg = table_at(tables->two_pole, cutoff);
    const unsigned n = stages(type);
    const float q = type == FilterKind::Classic ? reso * 15.0f + 0.8543307185173035f
                  : n == 2 ? std::sqrt(reso * 7.5f + 0.5f) : n == 3 ? std::pow(reso * 7.5f + 0.5f, 1.0f / 3.0f)
                  : n == 4 ? std::pow(reso * 7.5f + 0.5f, 0.25f) : reso * 7.5f + 0.5f;
    const float kk = 1.0f / q, h = gg * 0.5f;
    g_out = gg; k_out = kk; d_out = 1.0f / (h * (kk + h) + 1.0f);
}

void Filter::start(FilterKind kind, float cutoff, float reso, float rate, bool single) {
    type = kind;
    one_channel = single;
    tables = &filter_tables(rate);
    sides[0] = sides[1] = Side {};
    if (type == FilterKind::Off) return;
    coefficients(cutoff, reso, g_to, k_to, d_to);
    g = g_to; k = k_to; d = d_to;
}

void Filter::aim(float cutoff, float reso) {
    if (type != FilterKind::Off) coefficients(cutoff, reso, g_to, k_to, d_to);
}

float Filter::run(Side& s, float x, float gg, float kk, float dd) const {
    const float dg = dd * gg, c = 1.0f - (kk + gg) * dg;
    switch (type) {
    case FilterKind::Classic:
    case FilterKind::Lp2:
    case FilterKind::Bp2:
    case FilterKind::Hp2: { // one stage; the first half step takes the mean of this frame and the last half step's
        s.m = (s.m + x) * 0.5f;
        const float p = s.b1 + gg * s.a1;
        const float a = dg * (s.m - s.b1) + c * s.a1;
        const float out = type == FilterKind::Bp2 ? a : type == FilterKind::Hp2 ? (one_channel ? x - kk * a - p : s.m - p - kk * a) : p;
        s.b1 = p + gg * a;
        s.a1 = dg * (x - p) + c * a;
        return out;
    }
    case FilterKind::Lp4: { // two stages, the second fed the first's low pass; both half steps take the frame
        const float p2 = s.b2 + gg * s.a2, p1 = s.b1 + gg * s.a1;
        const float a2 = dg * (s.b1 - s.b2) + c * s.a2, a1 = dg * (x - s.b1) + c * s.a1;
        s.b1 = a1 * gg + p1; s.b2 = a2 * gg + p2;
        s.a1 = dg * (x - p1) + c * a1; s.a2 = dg * (p1 - p2) + c * a2;
        return p2;
    }
    case FilterKind::Hp4: { // the second stage fed the first's high pass
        s.m = (s.m + x) * 0.5f;
        const float p1 = s.b1 + gg * s.a1, p2 = s.b2 + gg * s.a2;
        const float h1 = s.m - kk * s.a1 - s.b1;
        const float a1 = dg * (s.m - s.b1) + c * s.a1;
        const float a2 = dg * (h1 - s.b2) + c * s.a2;
        const float h2 = x - kk * a1 - p1;
        const float out = h2 - kk * a2 - p2;
        s.a1 = dg * (x - p1) + c * a1; s.b1 = a1 * gg + p1;
        s.a2 = dg * (h2 - p2) + c * a2; s.b2 = a2 * gg + p2;
        return out;
    }
    case FilterKind::Bp4: { // the second stage fed the first's band pass
        s.m = (s.m + x) * 0.5f;
        const float p1 = s.b1 + gg * s.a1, p2 = s.b2 + gg * s.a2;
        const float a1 = dg * (s.m - s.b1) + c * s.a1;
        const float a2 = dg * (s.a1 - s.b2) + c * s.a2;
        s.b1 = a1 * gg + p1; s.a1 = dg * (x - p1) + c * a1;
        s.b2 = a2 * gg + p2; s.a2 = dg * (a1 - p2) + c * a2;
        return a2;
    }
    case FilterKind::Hp1: { // y = c y + (1 + c) / 2 (x - x1)
        s.y = gg * s.y + (x - s.x1) * 0.5f * (gg + 1.0f);
        s.x1 = x;
        return s.y;
    }
    case FilterKind::Lp1: { // y = y2 + g (x + (1 - g) x1 + (g - 2) y2), y2 two frames back
        const float y = s.y2 + (x + (1.0f - gg) * s.x1 + (gg - 2.0f) * s.y2) * gg;
        s.y2 = s.y; s.y = y; s.x1 = x;
        return y;
    }
    case FilterKind::Off: break;
    default: return cascade(s, x, gg, kk, dd);
    }
    return x;
}

// Stage i's band pass a and low pass b, two half steps a frame: the first fed the mean of this frame and the last half
// step's (the low pass: the frame), the second the frame; each stage fed the one before's output of its kind (Band
// Stop and Boost: the input less k times, or plus, the stages' band passes so far).
float Filter::cascade(Side& s, float x, float gg, float kk, float dd) const {
    const unsigned n = stages(type);
    const float dg = dd * gg, c = 1.0f - (kk + gg) * dg;
    std::array<float, 4> p {}, a1 {};
    switch (type) {
    case K::Lp6: case K::Lp8: {
        for (unsigned i = 0; i < n; ++i) p[i] = s.b[i] + gg * s.a[i];
        for (unsigned i = 0; i < n; ++i) a1[i] = dg * ((i ? s.b[i - 1] : x) - s.b[i]) + c * s.a[i];
        for (unsigned i = 0; i < n; ++i) {
            s.b[i] = a1[i] * gg + p[i];
            s.a[i] = dg * ((i ? p[i - 1] : x) - p[i]) + c * a1[i];
        }
        return p[n - 1];
    }
    case K::Hp6: case K::Hp8: {
        s.m = (s.m + x) * 0.5f;
        float u = s.m;
        for (unsigned i = 0; i < n; ++i) {
            p[i] = s.b[i] + gg * s.a[i];
            a1[i] = dg * (u - s.b[i]) + c * s.a[i];
            u = u - kk * s.a[i] - s.b[i];
        }
        float v = x;
        for (unsigned i = 0; i < n; ++i) {
            const float h = v - kk * a1[i] - p[i];
            s.a[i] = dg * (v - p[i]) + c * a1[i];
            s.b[i] = a1[i] * gg + p[i];
            v = h;
        }
        return v;
    }
    case K::Bp6: case K::Bp8: {
        s.m = (s.m + x) * 0.5f;
        for (unsigned i = 0; i < n; ++i) {
            p[i] = s.b[i] + gg * s.a[i];
            a1[i] = dg * ((i ? s.a[i - 1] : s.m) - s.b[i]) + c * s.a[i];
        }
        for (unsigned i = 0; i < n; ++i) {
            s.b[i] = a1[i] * gg + p[i];
            s.a[i] = dg * ((i ? a1[i - 1] : x) - p[i]) + c * a1[i];
        }
        return a1[n - 1];
    }
    default: { // Band Stop (the input less k a) and Band Boost (plus a)
        const bool boost = type == K::Bb2 || type == K::Bb4 || type == K::Bb6 || type == K::Bb8;
        s.m = (s.m + x) * 0.5f;
        float u = s.m;
        for (unsigned i = 0; i < n; ++i) {
            p[i] = s.b[i] + gg * s.a[i];
            a1[i] = dg * (u - s.b[i]) + c * s.a[i];
            u = boost ? u + s.a[i] : u - s.a[i] * kk;
        }
        float v = x, out = n == 1 && !one_channel ? s.m : x; // one stage, two channels: the output from the mean, as High 2's
        for (unsigned i = 0; i < n; ++i) {
            out = boost ? out + a1[i] : out - a1[i] * kk;
            const float next = boost ? v + a1[i] : v - a1[i] * kk;
            s.a[i] = dg * (v - p[i]) + c * a1[i];
            s.b[i] = a1[i] * gg + p[i];
            v = next;
        }
        return out;
    }
    }
}

void Filter::process(float& left, float& right) {
    if (type == FilterKind::Off) return;
    const float a = tables->glide;
    g = a * (g - g_to) + g_to; k = a * (k - k_to) + k_to; d = a * (d - d_to) + d_to;
    left = run(sides[0], left, g, k, d);
    right = run(sides[1], right, g, k, d);
}

} // namespace melodee::stock
