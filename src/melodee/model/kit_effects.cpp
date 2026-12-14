// SPDX-License-Identifier: MIT
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#include "melodee/model/kit_effects.h"
#include "melodee/model/pad_params.h"
#include <array>
#include <cstring>

namespace melodee {
namespace {
// A compressor's or gate's key where the kit comes from, as KitEffects keeps it; and back, onto track `t`.
uint8_t kept_key(uint8_t key, unsigned track) { return key == fx_key_track(track) ? fx_key_track(0) : uint8_t(0); }
uint8_t placed_key(uint8_t key, unsigned t) { return key ? fx_key_track(t) : uint8_t(0); }

Chain kept_chain(const Chain& from, unsigned track, uint8_t& lost) {
    Chain out {{}, from.size};
    unsigned n = 0;
    for (unsigned k = 0; k < from.count(); ++k) {
        if (from.slots[k].kind == plugin_effect_kind) { ++lost; continue; }
        out.slots[n] = from.slots[k];
        out.slots[n++].key = kept_key(from.slots[k].key, track);
    }
    return out;
}
Strip kept_strip(Strip s, unsigned track) { s.comp_key = kept_key(s.comp_key, track); return s; }

bool same_slot(const EffectSlot& a, const EffectSlot& b) {
    return a.kind == b.kind && a.bypass == b.bypass && a.params == b.params && a.key == b.key;
}
bool same_chain(const Chain& a, const Chain& b) {
    if (a.count() != b.count()) return false;
    for (unsigned k = 0; k < a.count(); ++k) if (!same_slot(a.slots[k], b.slots[k])) return false;
    return true;
}
bool same_strip(const Strip& a, const Strip& b) {
    for (unsigned p = 0; p < unsigned(StripPart::Count); ++p) if (strip_get(a, StripPart(p)) != strip_get(b, StripPart(p))) return false;
    return true;
}
bool same_bus(const Bus& a, const Bus& b) {
    return a.level == b.level && !a.mute && !b.mute && same_chain(a.fx, b.fx) && same_strip(a.strip, b.strip);
}
bool same_sub(const Submix& a, const Submix& b) {
    return !std::strncmp(a.name, b.name, sizeof(a.name)) && a.mix.level == b.mix.level && a.mix.pan == b.mix.pan && !a.mix.mute && !b.mix.mute
        && a.mix.sends == b.mix.sends && same_chain(a.fx, b.fx) && same_strip(a.strip, b.strip);
}

// A compressor or gate on any channel that hears `key`.
bool keyed_by(const Project& p, uint8_t key) {
    for (unsigned n = 0; n < mix_chain_count; ++n) for (const auto& s : p.chain(n).slots) if (s.used() && s.key == key) return true;
    for (unsigned n = 0; n < strip_channels; ++n) if (p.strip(n).comp_key == key) return true;
    return false;
}

// The same one at any number, else a free one, the wanted number first; -1 none.
template <class Same, class Free> int place(unsigned wanted, unsigned count, Same&& same, Free&& free_at) {
    for (unsigned k = 0; k < count; ++k) if (same((wanted + k) % count)) return int((wanted + k) % count);
    if (free_at(wanted)) return int(wanted);
    for (unsigned n = 0; n < count; ++n) if (free_at(n)) return int(n);
    return -1;
}
} // namespace

KitEffects kit_effects(const Project& from, unsigned track, const KitPads& pads) {
    KitEffects out;
    track %= track_count;
    unsigned buses = 0, subs = 0;
    auto sent = [&](const std::array<uint8_t, bus_count>& sends) { for (unsigned b = 0; b < bus_count; ++b) if (sends[b]) buses |= 1u << b; };
    for (unsigned n = 0; n < sampler_pads; ++n) {
        const auto& pad = from.tracks[track].pads[n];
        if (!pads[n] || !pad.used()) continue;
        sent(pad.sends);
        if (pad.out) subs |= 1u << (pad.out - 1) % sub_count;
    }
    for (unsigned s = 0; s < sub_count; ++s) if (from.subs[s].plain() && from.subs[s].strip.flat()) subs &= ~(1u << s); // as it comes: no effects
    for (unsigned s = 0; s < sub_count; ++s) {
        if (!(subs >> s & 1)) continue;
        Submix& sub = out.subs[s];
        sub = from.subs[s];
        sub.mix.mute = sub.mix.solo = false; // played by hand, as a pad's mute
        sub.fx = kept_chain(from.subs[s].fx, track, out.lost);
        sub.strip = kept_strip(sub.strip, track);
        sent(sub.mix.sends);
    }
    out.has_subs = uint8_t(subs);
    for (unsigned b = 0; b < bus_count; ++b) {
        if (!(buses >> b & 1) || (!from.buses[b].fx.count() && from.buses[b].strip.flat())) continue; // no effects
        Bus& bus = out.buses[b];
        const uint8_t before = out.lost;
        bus = from.buses[b];
        bus.mute = false;
        bus.fx = kept_chain(from.buses[b].fx, track, out.lost);
        bus.strip = kept_strip(bus.strip, track);
        if (out.lost != before && !bus.fx.count()) { out.bare_buses |= uint8_t(1u << b); bus = Bus {}; } // what is left would only be louder
        else out.has_buses |= uint8_t(1u << b);
    }
    return out;
}

bool bus_free(const Project& p, const PatternBank& patterns, unsigned bus, unsigned t, const Track& into, const KitPads& waiting) {
    bus %= bus_count;
    const auto& b = p.buses[bus];
    if (b.mute || b.fx.count() || !b.strip.flat()) return false;
    for (unsigned n = 0; n < track_count; ++n) {
        const Track& tr = n == t ? into : p.tracks[n];
        if (tr.mix.sends[bus]) return false;
        for (unsigned k = 0; k < sampler_pads; ++k) if (tr.pads[k].sends[bus] && !(n == t && waiting[k])) return false;
    }
    for (const auto& sub : p.subs) if (sub.mix.sends[bus]) return false;
    for (const auto& m : p.loop_mix) if (m.send && m.bus == bus) return false;
    if (keyed_by(p, fx_key_bus(bus))) return false;
    const unsigned pad_send = motion_pad_param(PadParam(unsigned(PadParam::SendA) + bus));
    auto moves = [&](unsigned param) { return param == motion_send(bus) || param == motion_return(bus) || param == pad_send; };
    for (const auto& m : p.modulators) {
        if (m.kind == ModKind::Follower && m.source == track_count + bus) return false;
        for (const auto& target : m.targets) if (target.used() && moves(target.param)) return false;
    }
    for (const auto& m : p.macros) for (const auto& target : m.targets) if (target.used() && moves(target.param)) return false;
    for (const auto& track : patterns.at) for (const auto& pattern : track) for (const auto& point : pattern.motion) if (moves(point.param)) return false;
    return true;
}

bool sub_free(const Project& p, unsigned sub, unsigned t, const Track& into, const KitPads& waiting) {
    sub %= sub_count;
    if (!p.subs[sub].plain() || !p.subs[sub].strip.flat()) return false;
    for (unsigned n = 0; n < track_count; ++n) {
        const Track& tr = n == t ? into : p.tracks[n];
        if (tr.mix.out == out_sub(sub)) return false;
        for (unsigned k = 0; k < sampler_pads; ++k) if (tr.pads[k].out == out_sub(sub) && !(n == t && waiting[k])) return false;
    }
    return !keyed_by(p, fx_key_sub(sub));
}

KitPlaced place_kit_effects(const KitEffects& from, Project& to, const PatternBank& patterns, unsigned t, Track& into,
                            const KitPads& now, const KitPads& waiting) {
    KitPlaced result;
    t %= track_count;
    // Where each bus and submix of the kit went: itself when the kit does not say what it is, -1 nowhere.
    std::array<int, bus_count> bus_at;
    std::array<int, sub_count> sub_at;
    // What the pads that landed use: one whose sample found no slot is not there.
    unsigned buses = 0, subs = 0;
    auto sent = [&](const std::array<uint8_t, bus_count>& sends) { for (unsigned b = 0; b < bus_count; ++b) if (sends[b]) buses |= 1u << b; };
    for (unsigned k = 0; k < sampler_pads; ++k) {
        if (!now[k] || !into.pads[k].used()) continue;
        sent(into.pads[k].sends);
        if (into.pads[k].out) subs |= 1u << (into.pads[k].out - 1) % sub_count;
    }
    for (unsigned s = 0; s < sub_count; ++s) if (subs & from.has_subs & 1u << s) sent(from.subs[s].mix.sends);
    // Taken by this call: nothing feeds them until the pads are numbered below. From the start those the kit has no
    // effects on, whose sends and outputs keep their number (an MPC program's go to the project's own buses).
    unsigned buses_taken = buses & ~unsigned(from.has_buses | from.bare_buses), subs_taken = subs & ~unsigned(from.has_subs);
    buses &= from.has_buses; subs &= from.has_subs;
    unsigned subs_short = 0; // the kit's submixes that lost a send
    auto on_track = [&](Chain& fx, Strip& strip) {
        for (auto& s : fx.slots) s.key = placed_key(s.key, t);
        strip.comp_key = placed_key(strip.comp_key, t);
    };
    auto renumber = [&](std::array<uint8_t, bus_count>& sends) { // false: a send went nowhere
        std::array<uint8_t, bus_count> next {};
        bool kept = true;
        for (unsigned b = 0; b < bus_count; ++b) {
            if (!sends[b]) continue;
            if (bus_at[b] < 0) kept = false;
            else next[unsigned(bus_at[b])] = sends[b];
        }
        sends = next;
        return kept;
    };
    for (unsigned b = 0; b < bus_count; ++b) {
        bus_at[b] = from.bare_buses >> b & 1 ? -1 : int(b);
        if (!(buses >> b & 1)) continue;
        Bus bus = from.buses[b];
        on_track(bus.fx, bus.strip);
        // One the kit has twice stays two: a bus taken by this call is neither free nor the same.
        bus_at[b] = place(b, bus_count, [&](unsigned n) { return !(buses_taken >> n & 1) && same_bus(to.buses[n], bus); },
                          [&](unsigned n) { return !(buses_taken >> n & 1) && bus_free(to, patterns, n, t, into, waiting); });
        if (bus_at[b] < 0) continue;
        const unsigned n = unsigned(bus_at[b]);
        buses_taken |= 1u << n;
        if (same_bus(to.buses[n], bus)) continue;
        to.buses[n] = bus;
        result.changed = true;
    }
    for (unsigned s = 0; s < sub_count; ++s) {
        sub_at[s] = int(s);
        if (!(subs >> s & 1)) continue;
        Submix sub = from.subs[s];
        on_track(sub.fx, sub.strip);
        if (!renumber(sub.mix.sends)) subs_short |= 1u << s;
        sub_at[s] = place(s, sub_count, [&](unsigned n) { return !(subs_taken >> n & 1) && same_sub(to.subs[n], sub); },
                          [&](unsigned n) { return !(subs_taken >> n & 1) && sub_free(to, n, t, into, waiting); });
        if (sub_at[s] < 0) continue;
        const unsigned n = unsigned(sub_at[s]);
        subs_taken |= 1u << n;
        if (same_sub(to.subs[n], sub)) continue;
        to.subs[n] = sub;
        result.changed = true;
    }
    for (unsigned k = 0; k < sampler_pads; ++k) {
        auto& pad = into.pads[k];
        if (!now[k] || !pad.used()) continue;
        bool kept = renumber(pad.sends);
        if (pad.out) {
            const unsigned was = (pad.out - 1) % sub_count;
            const int at = sub_at[was];
            pad.out = at < 0 ? out_master : out_sub(unsigned(at));
            kept &= at >= 0 && !(subs_short >> was & 1);
        }
        result.dry += !kept;
    }
    return result;
}

} // namespace melodee
