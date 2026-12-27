#include "offscreen_anomaly.h"
#include "offscreen_region.h"

#include <algorithm>
#include <cstdint>
#include <tuple>

#include "calendar.h"
#include "city.h"
#include "json.h"
#include "offscreen_wilderness.h"
#include "offscreen_events.h"
#include "omdata.h"
#include "options.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "point.h"
#include "type_id.h"

namespace offscreen::region
{
point_abs_omt partition( const point_abs_omt &p, int width )
{
    const auto index = [width]( int n ) {
        return n / width - ( n % width < 0 ? 1 : 0 );
    };
    return point_abs_omt( index( p.x() ), index( p.y() ) );
}

static bool facility_special( const location &loc )
{
    const std::string &t = loc.type.terrain;
    const std::string &s = loc.special;
    if( loc.type.attributes.base != "facility" || loc.type.method != "explicit" ||
        loc.type.source != "dda" || loc.type.attributes.source != "dda" ) {
        return false;
    }
    return ( s == "hospital" && loc.type.attributes.id == "hospital_front" ) ||
           ( s == "military_outpost" && t == "outpost_parking" ) ||
           ( s == "mil_base" && t == "mil_base_road_entrance" ) ||
           ( s == "Lumbermill" && ( t == "lumbermill_0_0" || t == "lumbermill_1_0" ) ) ||
           ( s == "steel mill" && t == "steel_mill_0_3" ) ||
           ( ( s == "Cave" || s == "Cave w/ trail" ) && t == "cave" ) ||
           ( ( s == "Generic mine" || s == "Spiral mine" || s == "Wyrms mine" ) &&
             t == "mine_entrance" );
}

location inspect( const tripoint_abs_omt &pos )
{
    location loc;
    loc.anchor = loc.pos = pos;
    loc.block = partition( pos.xy(), 8 );
    loc.region = partition( pos.xy(), 32 );
    // The log is an observer. Even get_existing() may load a file from disk.
    point_abs_om region;
    tripoint_om_omt local;
    std::tie( region, local ) = project_remain<coords::om>( pos );
    const auto &loaded = overmap_buffer.loaded_overmaps();
    const auto found = loaded.find( region );
    if( found == loaded.end() ) {
        loc.type.guard = "unloaded";
        return loc;
    }
    const overmap &om = *found->second;
    const oter_id ot = om.ter( local );
    loc.name = ot->get_name( om_vision_level::full );
    loc.rotation = ot->get_rotation();
    match &m = loc.type;
    m = classify( *ot );
    loc.anchor = history::identify( pos, m.terrain, loc.rotation ).anchor;
    const auto special = om.overmap_special_at( local );
    if( special ) {
        loc.special = special->str();
    }
    loc.extra = om.extra( local ).str();
    if( !loc.extra.empty() ) {
        if( loc.extra == "mx_portal" || loc.extra == "mx_portal_in" ) {
            m.attributes.anomaly = "portal";
        } else if( loc.extra == "mx_fungal_zone" ) {
            m.attributes.anomaly = "fungal";
        } else if( loc.extra == "mx_crater" ) {
            m.attributes.anomaly = "crater";
        }
        m.guard = "extra";
    } else if( pos.z() != 0 ) {
        m.guard = "level";
    } else if( !loc.special.empty() && loc.special != m.terrain &&
               !facility_special( loc ) &&
               !( loc.special == "Gas Station" && m.attributes.id == "roadside_gas" ) &&
               !( loc.special == "Rural Gas Station" && m.terrain == "s_gas_rural" ) &&
               !( loc.special == "Farm Mutable" && m.terrain == "farm_2" ) &&
               !( loc.special == "Horse Farm Mutable" && m.terrain == "farm_horse_house_1" ) &&
               !( loc.special == "megastore" && m.terrain.compare( 0, 10, "megastore_" ) == 0 ) &&
               !( loc.special == "house_44" && m.terrain.compare( 0, 9, "house_44_" ) == 0 ) &&
               ( m.attributes.source == "dda" || m.method != "explicit" ) ) {
        m.guard = "special";
    }
    if( om.is_in_city( local ) ) {
        const city *best = nullptr;
        int64_t distance = 0;
        int64_t scale = 1;
        for( const city &c : om.cities ) {
            if( c.size < 0 ) {
                continue;
            }
            const int64_t x = local.x() - c.pos.x();
            const int64_t y = local.y() - c.pos.y();
            const int64_t d = x * x + y * y;
            const int64_t radius = std::max( c.size, 1 );
            const int64_t s = radius * radius;
            if( !best || d * scale < distance * s ||
                ( d * scale == distance * s && c.pos < best->pos ) ) {
                best = &c;
                distance = d;
                scale = s;
            }
        }
        if( best ) {
            loc.city = best->name;
            loc.city_key = project_combine( region, best->pos ).to_string();
        }
    }
    return loc;
}

history::site site_for( const location &loc )
{
    using history::profile;
    history::site place = history::identify( loc.pos, loc.type.terrain, loc.rotation );
    const rule &r = loc.type.attributes;
    place.kind = profile::none;
    if( !loc.type.guard.empty() || loc.pos.z() != 0 ) {
        return place;
    }
    if( r.base == "facility" && ( r.source != "dda" || loc.type.source != "dda" ||
                                  loc.type.method != "explicit" ) ) {
        return place;
    }
    place.kind = r.base == "facility" ? profile::perimeter :
                 r.base == "grocery" ? profile::grocery :
                 r.base == "warehouse" ? profile::warehouse : profile::home;
    place.activity = r.activity;
    place.loot = r.loot;
    place.doors = r.doors;
    place.windows = r.windows;
    place.movement = r.movement;
    return place;
}

void write( JsonOut &out, const tripoint_abs_omt &pos )
{
    const location loc = inspect( pos );
    const match &m = loc.type;
    const rule &r = m.attributes;
    out.member( "region" );
    out.start_object();
    out.member( "pos", pos );
    out.member( "anchor", loc.anchor );
    out.member( "block", loc.block );
    out.member( "sector", loc.region );
    out.member( "city", loc.city );
    out.member( "city_key", loc.city_key );
    out.member( "special", loc.special );
    out.member( "extra", loc.extra );
    out.member( "name", loc.name );
    out.member( "terrain", m.terrain );
    out.member( "source", m.source );
    out.member( "method", m.method );
    out.member( "parent", m.parent );
    out.member( "profile", r.id );
    out.member( "profile_source", r.source );
    out.member( "base", r.base );
    out.member( "guard", m.guard );
    out.member( "anomaly", r.anomaly );
    out.member( "resources", r.resources );
    out.member( "defense", r.defense );
    out.member( "activity", r.activity );
    out.member( "flammability", r.fuel );
    out.member( "recovery", r.recovery );
    out.member( "animals", r.animals );
    out.member( "settlement", r.settlement );
    out.member( "loot", r.loot );
    out.member( "doors", r.doors );
    out.member( "windows", r.windows );
    out.member( "movement", r.movement );
    out.member( "fire", r.fire );
    out.member( "migration", r.migration );
    out.member( "conflict", r.conflict );
    out.member( "perimeter_enabled", get_option<bool>( "OFFSCREEN_PERIMETER" ) );
    out.member( "town_enabled", get_option<bool>( "OFFSCREEN_EVACUATION" ) );
    out.member( "enabled", get_option<bool>( "OFFSCREEN_SIMULATION" ) );
    out.member( "age", to_days<int>( enabled_elapsed( calendar::start_of_cataclysm, calendar::turn ) ) );
    out.member( "generation", generation_turn( pos, 0 ) );
    anomaly::write( out, pos );
    wild::write( out, loc );
    history::write_info( out, pos, loc.city_key );
    out.end_object();
}
} // namespace offscreen::region
