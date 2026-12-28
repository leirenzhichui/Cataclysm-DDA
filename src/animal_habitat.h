#pragma once
#ifndef CATA_SRC_ANIMAL_HABITAT_H
#define CATA_SRC_ANIMAL_HABITAT_H

#include "calendar.h"
#include "coordinates.h"

class JsonObject;
class JsonOut;
class monster;
class submap;
class map;

namespace animal_habitat
{
struct observation {
    int portions = 0;
    int limit = 0;
    int meals = 0;
    int recovering = 0;
    int restored = 0;
    int winter_store = 0;
};

int prey_stock( const tripoint_abs_sm &key );
observation inspect( const tripoint_abs_sm &key );
bool open_range( const monster &mon, const submap &sm );
bool natural_step( const tripoint_abs_ms &pos, const submap &sm );
bool suitable_site( const tripoint_abs_ms &pos, const submap &sm );
bool feed( const monster &mon, submap &sm, time_point when, bool local );
int food_score( const tripoint_abs_sm &key, time_point when, bool predator );
bool small_prey( const monster &mon, const submap &sm, time_point when );
bool protected_grass( const tripoint_abs_ms &at );
bool graze( submap &sm, const tripoint_abs_ms &at, time_point when, bool local );
void grow( const tripoint_abs_sm &key, submap &sm, time_point when, bool local );
bool pending( const tripoint_abs_ms &at );
void tick( map &here );
void clear();
void save( JsonOut &out );
void load( const JsonObject &obj );
} // namespace animal_habitat
#endif
