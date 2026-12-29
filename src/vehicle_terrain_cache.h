#pragma once
#ifndef CATA_SRC_VEHICLE_TERRAIN_CACHE_H
#define CATA_SRC_VEHICLE_TERRAIN_CACHE_H

#include "coordinates.h"
#include "map.h"
#include "mapdata.h"
#include "point.h"

// A single-cell equivalent of build_outside_cache's padded indoor mask.
// Vehicle interiors are overlaid only after terrain transparency is built.
inline bool terrain_outside_vehicle( const map &here, const tripoint_bub_ms &p )
{
    if( p.z() < 0 ) {
        return false;
    }
    for( int dx = -1; dx <= 1; ++dx ) {
        for( int dy = -1; dy <= 1; ++dy ) {
            if( here.has_flag_ter_or_furn( ter_furn_flag::TFLAG_INDOORS, p + point( dx, dy ) ) ) {
                return false;
            }
        }
    }
    return true;
}

#endif // CATA_SRC_VEHICLE_TERRAIN_CACHE_H
