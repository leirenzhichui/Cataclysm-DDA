#pragma once
#ifndef CATA_SRC_OFFSCREEN_REGION_EVENTS_H
#define CATA_SRC_OFFSCREEN_REGION_EVENTS_H

#include <array>
#include <string>
#include <vector>

#include "coordinates.h"

class JsonObject;
class JsonOut;

namespace offscreen::evacuation
{
using tile = tripoint_abs_omt;
struct stop {
    tile anchor;
    tile entrance;
    std::string terrain;
    std::vector<tile> path;
    int minutes = 0;
    int delay = 0;
};

struct lane {
    std::vector<stop> targets;
    // Distance to an obstacle first discovered while travelling, zero if known.
    int surprise = 0;
    bool blocked = false;
};

struct wave {
    tile origin;
    int day = 0;
    int blocked = 0;
    int late = 0;
    std::vector<stop> stops;
};

// One allocation per city, one reservation per building. Each reservation
// is subdivided before any inventories are inspected.
wave allocate( const tile &origin, int day, const std::array<lane, 4> &roads );
int share( const std::string &terrain, const std::string &entrance );
struct visit {
    tile origin;
    int minute = 0; // Effective time since the cataclysm.
    int limit = 0;
    int side = -1;
    int removed = 0;
    std::string status;
};

std::vector<visit> arrivals( const tile &pos, unsigned seed, int elapsed );
struct passage {
    tile origin;
    tile road;
    int minute = -1;
};
passage passing( const tile &pos, unsigned seed, int elapsed );
void write_info( JsonOut &out, const std::vector<visit> &visits );
void save( JsonOut &out );
void load( const JsonObject &obj );
void clear();
} // namespace offscreen::evacuation
#endif
