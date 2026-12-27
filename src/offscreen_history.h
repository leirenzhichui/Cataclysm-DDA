#pragma once
#ifndef CATA_SRC_OFFSCREEN_HISTORY_H
#define CATA_SRC_OFFSCREEN_HISTORY_H

#include <array>
#include <map>
#include <string>
#include <vector>

#include "coordinates.h"

class JsonObject;
class JsonOut;
class submap;
class item;

namespace offscreen::history
{
using footprint = std::array<submap *, 4>;

enum class profile : int { none, grocery, home, warehouse, perimeter };

struct site {
    tripoint_abs_omt anchor;
    profile kind = profile::none;
    int rotation = 0;
    std::string terrain;
    int activity = -1;
    bool loot = true;
    bool doors = true;
    bool windows = true;
    bool movement = true;
};

struct result {
    int days = 0;
    std::string access;
    std::vector<int> wear;
    int eligible = 0;
    int removed = 0;
    int broken = 0;
    int opened = 0;
    int moved = 0;
    // Each entry: day, removed stacks, windows, doors, relocated spawn points.
    std::vector<std::array<int, 5>> visits;
    // Goods consumed or carried out of this location, counted by item type.
    std::map<std::string, int> cargo;
};

site identify( const tripoint_abs_omt &pos, const std::string &terrain, int rotation );
std::vector<int> visit_days( const site &place, unsigned seed, int days );
result resolve( const site &place, const tripoint_abs_omt &pos, const footprint &parts,
                unsigned seed, int days );
// Only mark unclaimed food at a verified, unmodified site or in a test fixture.
bool original_material( const item &it, const tripoint_abs_ms &pos );
void mark_food( item &it, const tripoint_abs_ms &pos, int index );
bool original_food( const item &it, const tripoint_abs_ms &pos );
// The outer item bears the provenance. Check its contents again at pickup.
const item *original_supply( const item &it, const tripoint_abs_ms &pos, bool water );
void remember( const tripoint_abs_omt &pos );
bool is_start( const tripoint_abs_omt &pos );
void protect_start( const tripoint_abs_omt &pos );
void arrive( const tripoint_abs_omt &pos );
void save( JsonOut &out );
void load( const JsonObject &obj );
void clear();
void write_info( JsonOut &out, const tripoint_abs_omt &pos, const std::string &city );
} // namespace offscreen::history
#endif // CATA_SRC_OFFSCREEN_HISTORY_H
