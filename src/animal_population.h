#pragma once
#ifndef CATA_SRC_ANIMAL_POPULATION_H
#define CATA_SRC_ANIMAL_POPULATION_H

#include <set>
#include <vector>

#include "calendar.h"
#include "coordinates.h"

class JsonObject;
class JsonOut;
class monster;
class map;

namespace animal_population
{
void write_region( JsonOut &out, const tripoint_abs_sm &center, int radius );
void clear();
void save( JsonOut &out );
void load( const JsonObject &obj );
void observe( const monster &mon );
void loss( const monster &mon, time_point when );
void tick( map &here );
std::vector<time_point> checkpoints( time_point first );
void tick_at( map &here, time_point when );
void catch_up( const tripoint_abs_sm &origin, int width,
               point_rel_sm shift = point_rel_sm::zero );
void advance_site( const tripoint_abs_sm &key, time_point when );
void projected( const tripoint_abs_sm &key, bool present );
void resumed( const tripoint_abs_sm &key );
void revisit();
void regional( const std::set<tripoint_abs_sm> &keys );
void background( const tripoint_abs_ms &player );
} // namespace animal_population
#endif
