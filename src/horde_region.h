#pragma once
#ifndef CATA_SRC_HORDE_REGION_H
#define CATA_SRC_HORDE_REGION_H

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
