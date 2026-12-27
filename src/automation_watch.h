#pragma once
#ifndef CATA_SRC_AUTOMATION_WATCH_H
#define CATA_SRC_AUTOMATION_WATCH_H

#include <string>
#include <utility>
#include <vector>

#include "coords_fwd.h"

class JsonObject;
class JsonOut;
class Creature;
class item;

namespace automation::tracking
{
inline constexpr char monster_key[] = "__cdda_test_watch";
std::string change( const JsonObject &obj, bool remove, std::string &description );
void write( JsonOut &out, bool playing );
void sample_changes( bool force = false );
std::string watched_slots( const tripoint_abs_sm &pos );
void combat( const Creature &attacker, const Creature &victim, int damage,
             const std::string &event = {}, int occurred = -1, int round = 0, bool catch_up = false,
             int spent = 0, int ammo = -1 );
void travel( const Creature &who, const tripoint_abs_ms &from, const tripoint_abs_ms &to,
             int occurred, bool fleeing, const std::string &stage = {} );
void death( const Creature &who );
void escaped( const Creature &who, int occurred );
void remains( const Creature &who, const item &body );
void processed( const tripoint_abs_sm &pos, bool catch_up );
std::vector<std::pair<tripoint_bub_ms, std::string>> markers();
void clear();
} // namespace automation::tracking
#endif // CATA_SRC_AUTOMATION_WATCH_H
