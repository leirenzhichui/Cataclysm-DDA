#pragma once
#ifndef CATA_SRC_OFFSCREEN_REGION_H
#define CATA_SRC_OFFSCREEN_REGION_H

#include <string>
#include <vector>

#include "coordinates.h"
#include "offscreen_history.h"

class JsonObject;
class JsonOut;
struct oter_t;

namespace offscreen::region
{
// A profile describes permissions, not a promise that an event happened.
struct rule {
    std::string id;
    std::string base;
    std::string source;
    std::string anomaly;
    int resources = 0;
    int defense = 0;
    int activity = 0;
    int fuel = 0;
    int recovery = 0;
    int animals = 0;
    bool settlement = false;
    bool loot = false;
    bool doors = false;
    bool windows = false;
    bool movement = false;
    bool fire = false;
    bool migration = false;
    bool conflict = false;
    bool read_only = true;
};

struct match {
    rule attributes;
    std::string terrain;
    std::string source;
    std::string method;
    std::string parent;
    std::string guard;
};

void load( const JsonObject &jo, const std::string &src );
void track_parent( const JsonObject &jo );
void reset();
void finalize();
match classify( const oter_t &terrain );
void catalog( JsonOut &out, int offset );

struct location {
    match type;
    tripoint_abs_omt pos;
    tripoint_abs_omt anchor;
    point_abs_omt block;
    point_abs_omt region;
    std::string city;
    std::string city_key;
    std::string special;
    std::string extra;
    std::string name;
    int rotation = 0;
};

point_abs_omt partition( const point_abs_omt &p, int width );
location inspect( const tripoint_abs_omt &pos );
history::site site_for( const location &loc );
void write( JsonOut &out, const tripoint_abs_omt &pos );
} // namespace offscreen::region
#endif
