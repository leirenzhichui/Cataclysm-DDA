#pragma once
#ifndef CATA_SRC_ANIMAL_NEEDS_H
#define CATA_SRC_ANIMAL_NEEDS_H

#include <functional>
#include <optional>
#include <set>
#include <vector>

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
struct totals {
    int crossings;
    int births;
    int small_prey;
};
totals history( const monster &mon );
int natural_meals( const monster &mon );
bool free_wildlife( const monster &mon );
bool managed( const monster &mon );
bool hunting( const monster &hunter, const monster &prey );
bool potential_prey( const monster &hunter, const monster &prey );
void fed( monster &mon, time_point when );
void kill( monster &hunter, monster &prey, time_point when );
void remains( const monster &mon, item &corpse );

bool controls_birth( const monster &mon );
bool juvenile( const monster &mon );
void local_population();
std::optional<tripoint_abs_ms> nest( monster &mon, time_point when, const submap &sm,
                                    const std::vector<monster *> &neighbors,
                                    const std::set<tripoint_abs_ms> &occupied );
void born( monster &parent, monster &child, time_point when );
void crossed( monster &mon, tripoint_abs_sm from, time_point when );
void arrive( monster &mon );
void local_turn( monster &mon, bool leaving = false );
bool local_move( monster &mon );
int deadline( const monster &mon, bool approaching );
// The remote scheduler owns virtual time. The local clock is rebased on
// arrival, never advanced a second time by on_load.
bool remote_turn( monster &mon, int seconds, time_point end, submap &sm,
                  const std::set<tripoint_abs_ms> &occupied, bool danger, tripoint_abs_ms &step,
                  bool &approaching, const std::function<bool( const tripoint_abs_ms & )> &allowed );
} // namespace animal_needs
#endif
