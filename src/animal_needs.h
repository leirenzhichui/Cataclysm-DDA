#pragma once
#ifndef CATA_SRC_ANIMAL_NEEDS_H
#define CATA_SRC_ANIMAL_NEEDS_H

#include <set>

#include "calendar.h"
#include "coordinates.h"

class monster;
class item;
class submap;

namespace animal_needs
{
enum class diet { none, herbivore, omnivore, carnivore };
struct status {
    diet kind = diet::none;
    int fullness = 100;
    int reserve = 100;
};
status inspect( const monster &mon );
int natural_meals( const monster &mon );
bool managed( const monster &mon );
bool hunting( const monster &hunter, const monster &prey );
bool potential_prey( const monster &hunter, const monster &prey );
void fed( monster &mon, time_point when );
void kill( monster &hunter, monster &prey, time_point when );
void remains( const monster &mon, item &corpse );

void arrive( monster &mon );
void local_turn( monster &mon, bool leaving = false );
bool local_move( monster &mon );
int deadline( const monster &mon, bool approaching );
// The remote scheduler owns virtual time. The local clock is rebased on
// arrival, never advanced a second time by on_load.
bool remote_turn( monster &mon, int seconds, time_point end, submap &sm,
                  const std::set<tripoint_abs_ms> &occupied, bool danger, tripoint_abs_ms &step,
                  bool &approaching );
} // namespace animal_needs
#endif
