#pragma once
#ifndef CATA_SRC_OFFSCREEN_WILDERNESS_H
#define CATA_SRC_OFFSCREEN_WILDERNESS_H

#include <string>

#include "calendar.h"
#include "coordinates.h"
#include "offscreen_history.h"

class JsonObject;
class JsonOut;
class submap;
namespace offscreen::region
{
struct location;
}

namespace offscreen::wild
{
using tile = tripoint_abs_omt;

std::string habitat( const region::location &loc );
bool candidate( const region::location &loc );
void remember( const region::location &loc, const std::string &baseline );
bool pending( const tile &pos );
void cancel( const tile &pos );
void arrive( const region::location &loc, const history::footprint &parts,
             const std::string &baseline, unsigned seed );
void resume( const tripoint_abs_sm &pos, submap &sm );

// A natural spark is a live fd_fire. Distance is bounded, even through saves.
bool fuel( const tripoint_abs_ms &pos, const submap &sm, point_sm_ms p );
int remaining( const tripoint_abs_ms &pos );
void spread( const tripoint_abs_ms &pos, int left );
void exhausted( const tripoint_abs_ms &pos, submap &sm, point_sm_ms p, time_point when );
void clear();
void save( JsonOut &out );
void load( const JsonObject &obj );
void write( JsonOut &out, const region::location &loc );
} // namespace offscreen::wild
#endif
