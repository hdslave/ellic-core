// SPDX-License-Identifier: MIT
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#pragma once
#include "melodee/model/project.h"
#include <bitset>
#include <cstdint>

// The effects a kit's pads play through outside the kit (melodee-sample issue 109): the buses its pads send to
// (PadSound::sends) and the submixes they play into (PadSound::out). A kit names them by number, so onto another
// project they are placed first and the pads' numbers changed to match. Pure.
namespace melodee {

struct PatternBank;
using KitPads = std::bitset<sampler_pads>;

// As they are numbered where the kit comes from; one without effects there (no chain, its strip flat) is left out, and
// the pads keep its number. A plug-in is another project's: left out of their chains. A
// compressor or gate keyed by the kit's own track has fx_key_track(0), one keyed by anything else hears itself.
struct KitEffects {
    std::array<Bus, bus_count> buses {};
    std::array<Submix, sub_count> subs {}; // each with its strip
    uint8_t has_buses = 0, has_subs = 0;   // a bit each
    uint8_t bare_buses = 0;                // buses sent to that had plug-ins alone: nothing left to send into
    uint8_t lost = 0;                      // plug-ins left out
    bool any() const { return has_buses || has_subs || bare_buses; }
};
// What `pads` of the kit on `track` need: their buses, their submixes, and the buses those submixes send to.
KitEffects kit_effects(const Project& from, unsigned track, const KitPads& pads);

// Places `from` in `to`, for the pads `now` of `into` (the kit that becomes track `t`, its pads still numbered as
// `from` is), and renumbers those pads. A bus or submix of the project that is the same already is used; else one that
// is free takes it, its own number first. With none free the project keeps its own: the pads do not send there, or
// play into the master, dry. `waiting`: every pad of `into` not numbered for `to` yet (`now` among them).
struct KitPlaced {
    unsigned dry = 0;     // pads that lost a send, their submix or a send of it
    bool changed = false; // a bus or submix of `to` was filled
};
KitPlaced place_kit_effects(const KitEffects& from, Project& to, const PatternBank& patterns, unsigned t, Track& into,
                            const KitPads& now, const KitPads& waiting);

// Whether bus `bus` (submix `sub`) is as it comes and nothing feeds it, hears it or moves it: the tracks' sends and
// Motion, the pads, the submixes, the loops, modulators, macros, and the compressors and gates keyed by it. Track `t`
// counts as `into`, without the pads `waiting`.
bool bus_free(const Project& project, const PatternBank& patterns, unsigned bus, unsigned t, const Track& into, const KitPads& waiting);
bool sub_free(const Project& project, unsigned sub, unsigned t, const Track& into, const KitPads& waiting);

} // namespace melodee
