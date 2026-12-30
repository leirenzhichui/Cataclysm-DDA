#pragma once
#ifndef CATA_SRC_OFFSCREEN_EVENTS_H
#define CATA_SRC_OFFSCREEN_EVENTS_H

#include <map>
#include <string>

#include "calendar.h"
#include "coordinates.h"

class JsonObject;
class JsonOut;
class monster;
class Creature;
class item;

namespace offscreen
{
// Only progress is stored here. Health, inventory and positions stay on the real creatures.
enum class tactic : int { approach, melee, shoot, retreat, pursue, investigate, evacuate, shelter,
                          survey, migrate, search, settled, scouted, forage, trek, retrieve };

struct action {
    std::string target;
    int seconds = 0;
    int round = 0;
    tactic kind = tactic::approach;
    int began = 0;
    tripoint_abs_ms attacker_pos;
    tripoint_abs_ms target_pos;
    int duration = 30;
    std::string weapon;
    // Cardinal steps still to walk to the supply, never an absolute jump.
    std::string route = {};
    bool water = false;
};

struct clock {
    time_point through = calendar::turn_zero;
    int fire_seconds = 0;
    int walk_seconds = 0;
    std::map<std::string, action> actions;
};

clock &progress( const tripoint_abs_sm &pos, time_point from );
bool responding_to( const tripoint_abs_sm &pos, const tripoint_abs_ms &source );
bool engaged( const tripoint_abs_sm &pos, const std::string &id );
void release( const tripoint_abs_sm &pos );
void discard( const tripoint_abs_sm &pos );
void sync_option();
time_duration enabled_elapsed( time_point from, time_point to );
std::string identity( monster &mon );
void record_death( Creature &who, time_point when );
time_point death_time( const Creature &who );
void date_corpse( const Creature &who, item &corpse );
void generated( const tripoint_abs_omt &pos, time_point when, unsigned mask );
int generation_turn( const tripoint_abs_omt &pos, unsigned quadrant );
void save( JsonOut &out );
void load( const JsonObject &obj );
void clear();
} // namespace offscreen

#endif // CATA_SRC_OFFSCREEN_EVENTS_H
