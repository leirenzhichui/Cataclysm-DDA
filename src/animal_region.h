#pragma once
#ifndef CATA_SRC_ANIMAL_REGION_H
#define CATA_SRC_ANIMAL_REGION_H

#include <cstdint>
#include <set>

#include "coordinates.h"

class JsonObject;
class JsonOut;
class monster;

namespace animal_region
{
// The first four gauges are instantaneous. The remaining counters start
// from zero on load/clear and can be differenced around a single operation.
struct work_stats {
    std::int64_t records = 0;
    std::int64_t remote = 0;
    std::int64_t pending = 0;
    std::int64_t departures = 0;
    std::int64_t scanned = 0;
    std::int64_t processed = 0;
    std::int64_t steps = 0;
};
work_stats performance();
void clear();
void save( JsonOut &out );
void load( const JsonObject &obj );
void depart( const monster &mon );
void leave( const tripoint_abs_sm &pos );
void background();
void prepare( const tripoint_abs_sm &origin, int width,
              point_rel_sm shift = point_rel_sm::zero );
bool active( const tripoint_abs_sm &key );
void return_to_map( const std::set<tripoint_abs_sm> &keys );
} // namespace animal_region
#endif
