#pragma once
#ifndef CATA_SRC_ANIMAL_HABITAT_H
#define CATA_SRC_ANIMAL_HABITAT_H

#include <array>
#include <memory>

#include "calendar.h"
#include "coordinates.h"

class JsonObject;
class JsonOut;
class monster;
class submap;
class map;

namespace animal_habitat
{
// Per submap, in deer, wolf, wild rabbit and squirrel order. Slots are
// ecological targets, not a cap on existing animals or moving herds.
struct capacity_profile {
    std::array<double, 4> slots{};
    double forage = 0;
    double water = 0;
    double cover = 0;
    double danger = 0;
};

capacity_profile carrying_capacity( const tripoint_abs_sm &key, const submap &sm,
                                    time_point when = calendar::turn );
double grazing_load( const std::array<double, 4> &counts );
int family_limit( const monster &mon, const submap &sm, time_point when );

struct terrain_cache;
class scoped_survey
{
    public:
        explicit scoped_survey( bool stable );
        ~scoped_survey();
        scoped_survey( const scoped_survey & ) = delete;
        scoped_survey &operator=( const scoped_survey & ) = delete;
    private:
        terrain_cache *previous;
        std::unique_ptr<terrain_cache> active;
};
bool supports_family( const monster &mon, const submap &home, time_point when, bool predator,
                      int members );
bool range_meal( monster &mon, const submap &home, time_point when );
bool has_loose_items( const submap &sm );

struct observation {
    int portions = 0;
    int limit = 0;
    int meals = 0;
    int recovering = 0;
    int restored = 0;
    int winter_store = 0;
};

void regional_resources( const tripoint_abs_sm &key, const submap &sm, time_point when,
                         double &vegetation, double &prey, double &quality );
void settle_region( const tripoint_abs_sm &key, const submap &sm, double vegetation, double prey );
int prey_stock( const tripoint_abs_sm &key );
observation inspect( const tripoint_abs_sm &key );
bool open_range( const monster &mon, const submap &sm, time_point when = calendar::turn );
bool natural_step( const tripoint_abs_ms &pos, const submap &sm, time_point when = calendar::turn );
bool suitable_site( const tripoint_abs_ms &pos, const submap &sm, time_point when = calendar::turn );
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
