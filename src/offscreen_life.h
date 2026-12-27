#pragma once
#ifndef CATA_SRC_OFFSCREEN_LIFE_H
#define CATA_SRC_OFFSCREEN_LIFE_H

#include "calendar.h"

class npc;
class basecamp;
class item;

namespace offscreen
{
// The remainder follows the person across map boundaries and saves.
int life_deadline( const npc &who );
bool safe_ration( const npc &who, const item &food, time_point when, bool drink );
int supply_request( const npc &who );
void request_supplies( npc &who, int mask );
int advance_life( npc &who, int seconds, time_point end, bool danger, basecamp *camp = nullptr );
time_point body_through( const npc &who );
} // namespace offscreen

#endif
