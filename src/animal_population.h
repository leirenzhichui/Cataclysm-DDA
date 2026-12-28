#pragma once
#ifndef CATA_SRC_ANIMAL_POPULATION_H
#define CATA_SRC_ANIMAL_POPULATION_H

#include <set>

#include "calendar.h"
#include "coordinates.h"

class JsonObject;
class JsonOut;
class monster;
class map;

namespace animal_population
{
void clear();
void save( JsonOut &out );
void load( const JsonObject &obj );
void observe( const monster &mon );
void loss( const monster &mon, time_point when );
void tick( map &here );
void resumed( const tripoint_abs_sm &key );
void revisit();
void regional( const std::set<tripoint_abs_sm> &keys );
void background( const tripoint_abs_ms &player );
} // namespace animal_population
#endif
