#pragma once
#ifndef CATA_SRC_HORDE_REGION_H
#define CATA_SRC_HORDE_REGION_H

#include <array>
#include <optional>

#include "coordinates.h"

class JsonObject;
class JsonOut;
class monster;
struct mongroup;

namespace horde_region
{
// Surface regions are four OMTs square and world-aligned, even west/north of zero.
tripoint_abs_ms origin( const tripoint_abs_ms &where );
void clear();
void sync_rate();

// One 24 x 24 map-square tile per entry, row-major from the northwest.
using density_grid = std::array<int, 16>;
struct layout_changes {
    int scattered = 0;
    int clustered = 0;
    int clusters = 0;
    int crossed = 0;
    int held = 0;
};
void redistribute();
density_grid terrain_weights( const tripoint_abs_ms &key );
void record_layout( const tripoint_abs_ms &key, const layout_changes &changes );
void save( JsonOut &out );
void load( const JsonObject &obj );
void visit( const tripoint_abs_ms &where );
void death( const monster &mon );
void revived( const monster &mon );
void moved( const monster &mon, const tripoint_abs_ms &from, bool offscreen = true );
void moved( const mongroup &group, const tripoint_abs_sm &from );
void converted( const mongroup &group, int budget, int zombies );

// The lock belongs to the automation session, never to a player save.
bool start( const tripoint_abs_ms &where );
void stop();
void write( JsonOut &out, std::optional<tripoint_abs_ms> where = std::nullopt,
            bool detailed = false );
} // namespace horde_region

#endif // CATA_SRC_HORDE_REGION_H
