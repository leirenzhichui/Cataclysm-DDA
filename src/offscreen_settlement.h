#pragma once
#ifndef CATA_SRC_OFFSCREEN_SETTLEMENT_H
#define CATA_SRC_OFFSCREEN_SETTLEMENT_H

#include <set>
#include <vector>

#include "calendar.h"
#include "coordinates.h"

class JsonOut;
class JsonObject;
class submap;
class npc;
class basecamp;

namespace offscreen::settlement
{
void clear();
void save( JsonOut &out );
void load( const JsonObject &obj );

basecamp *assigned_base( npc &who );
void feed( basecamp &camp, npc &who, int cost, time_point when, bool &ate, bool &drank );

// Ephemeral, rebuilt from actual actors at each encounter deadline.
struct group {
    std::vector<npc *> residents;
    bool attacked = false;
    bool unsafe = false;
    bool idle = false;

    void prepare( const tripoint_abs_sm &pos, time_point start, int &dt );
    void advance( const tripoint_abs_sm &pos, submap &sm, int dt, time_point end,
                  const std::set<tripoint_abs_ms> &occupied );
};
} // namespace offscreen::settlement
#endif
