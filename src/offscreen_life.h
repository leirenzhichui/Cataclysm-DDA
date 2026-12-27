#pragma once
#ifndef CATA_SRC_OFFSCREEN_LIFE_H
#define CATA_SRC_OFFSCREEN_LIFE_H

#include "calendar.h"

class npc;

namespace offscreen
{
// The remainder follows the person across map boundaries and saves.
int life_deadline( const npc &who );
int advance_life( npc &who, int seconds, time_point end, bool danger );
time_point body_through( const npc &who );
} // namespace offscreen

#endif
