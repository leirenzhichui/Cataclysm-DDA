#include "offscreen_wilderness.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <queue>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

#include "automation_telemetry.h"
#include "field.h"
#include "field_type.h"
#include "json.h"
#include "map_scale_constants.h"
#include "mapdata.h"
#include "offscreen_events.h"
#include "offscreen_anomaly.h"
#include "offscreen_region.h"
#include "offscreen_region_events.h"
#include "omdata.h"
#include "options.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "point.h"
#include "submap.h"
#include "trap.h"
#include "type_id.h"

namespace offscreen::wild
{
namespace
{
constexpr int width = SEEX * 2;
constexpr int cells = width * width;
constexpr int trace_life = 7 * 1440;
const std::array<point, 4> dirs = { point::north, point::east, point::south, point::west };
const ter_str_id grass( "t_grass" );
const ter_str_id tall( "t_grass_tall" );
const ter_str_id long_grass( "t_grass_long" );
const ter_str_id grazed( "t_grass_grazed" );
const ter_str_id dead( "t_grass_dead" );
const ter_str_id shrub( "t_shrub" );
const ter_str_id brush( "t_underbrush" );

struct patch {
    std::string restore;
    int minute = 0;
    bool burned = false;
};

struct site {
    std::string terrain;
    std::string baseline;
    std::string source;
    tile origin;
    tile road;
    int minute = -1;
    int tracks = 0;
    int burned = 0;
    int recovered = 0;
    int cancelled = 0;
    int animals = 0;
    std::map<int, patch> patches;
};

// No timer per tile. Only pending first contacts and observed changes survive.
std::map<tile, site> sites;
std::map<tripoint_abs_ms, int> fronts;

int minutes( time_point t )
{
    return to_minutes<int>( enabled_elapsed( calendar::start_of_cataclysm, t ) );
}

bool enabled()
{
    return get_option<bool>( "OFFSCREEN_SIMULATION" ) &&
           get_option<bool>( "OFFSCREEN_WILDERNESS" );
}

bool burn_extra( const std::string &id )
{
    return id == "mx_burned_ground" || id == "mx_point_burned_ground";
}

bool vegetation( const ter_id &t )
{
    return t == grass.id() || t == long_grass.id() || t == tall.id() ||
           t == shrub.id() || t == brush.id();
}

bool bare( const submap &sm, point_sm_ms p )
{
    return !sm.camp && sm.vehicles.empty() && sm.partial_constructions.empty() &&
           sm.get_furn( p ) == furn_str_id::NULL_ID().id() && sm.get_trap( p ) == tr_null &&
           sm.get_items( p ).empty() && !sm.has_graffiti( p ) && sm.get_radiation( p ) == 0;
}

point_sm_ms local( int i )
{
    return point_sm_ms( i % SEEX, i / width % SEEY );
}

int quadrant( int i )
{
    return i % width / SEEX + i / width / SEEY * 2;
}

bool safe( const submap &sm, point_sm_ms p )
{
    return bare( sm, p ) && sm.get_field( p ).field_count() == 0;
}

bool walkable( const submap &sm, point_sm_ms p )
{
    const auto &t = sm.get_ter( p ).obj();
    return safe( sm, p ) && t.movecost > 0 &&
           !t.has_flag( ter_furn_flag::TFLAG_SWIMMABLE ) &&
           !t.has_flag( ter_furn_flag::TFLAG_DEEP_WATER ) &&
           !t.has_flag( ter_furn_flag::TFLAG_NO_FLOOR ) &&
           !t.has_flag( ter_furn_flag::TFLAG_WALL );
}

void emit( const tile &pos, const std::string &effect, int count, int minute )
{
    if( !count || !automation::telemetry::recording() ) {
        return;
    }
    const std::string label = effect == "tracks" ? "踩踏" : effect == "animal" ? "动物生成点避让" :
                              effect == "burned" ? "草灌烧损" : effect == "original" ? "原版烧迹" :
                              effect == "cancelled" ? "取消恢复" : "植被恢复";
    automation::telemetry::emit( "wilderness", pos.to_string() + " " + label + " " +
    std::to_string( count ) + " 格", [&]( JsonOut &out ) {
        out.member( "pos", pos );
        out.member( "effect", effect );
        out.member( "count", count );
        out.member( "minute", minute );
    } );
}

// Stay on a single dry connected component, starting on the side where
// people actually passed. A narrow detour around a rock is allowed.
std::vector<int> approach( const history::footprint &parts, int side )
{
    std::vector<int> result;
    std::queue<std::pair<int, int>> open;
    std::array<bool, cells> seen{};
    const auto enter = [&]( int i, int depth ) {
        if( !seen[i] && walkable( *parts[quadrant( i )], local( i ) ) ) {
            seen[i] = true;
            open.emplace( i, depth );
        }
    };
    for( int dx : { 0, -1, 1, -2, 2 } ) {
        const int mid = width / 2 + dx;
        enter( side == 0 ? mid : side == 1 ? mid * width + width - 1 :
               side == 2 ? cells - width + mid : mid * width, 0 );
        if( !open.empty() ) {
            break;
        }
    }
    while( !open.empty() && result.size() < 3 ) {
        const auto [i, depth] = open.front();
        open.pop();
        if( vegetation( parts[quadrant( i )]->get_ter( local( i ) ) ) ) {
            result.push_back( i );
        }
        if( depth >= 7 ) {
            continue;
        }
        for( int turn : { 2, 1, 3, 0 } ) {
            const point n = point( i % width, i / width ) + dirs[( side + turn ) % 4];
            if( n.x >= 0 && n.y >= 0 && n.x < width && n.y < width ) {
                enter( n.x + n.y * width, depth + 1 );
            }
        }
    }
    return result;
}

bool avoid( submap &sm, point_sm_ms p )
{
    static const std::set<std::string> ordinary = {
        "mon_deer", "mon_squirrel", "mon_rabbit", "mon_hare", "mon_fox"
    };
    for( spawn_point &sp : sm.spawns ) {
        if( !ordinary.count( sp.type.str() ) || sp.name || sp.friendly || sp.mission_id != -1 ||
            sp.faction_id != -1 || sp.count != 1 ||
            std::abs( sp.pos.x() - p.x() ) + std::abs( sp.pos.y() - p.y() ) > 1 ) {
            continue;
        }
        for( const point &d : dirs ) {
            const auto n = sp.pos + d;
            if( n.x() < 0 || n.x() >= SEEX || n.y() < 0 || n.y() >= SEEY ||
                !walkable( sm, n ) || !vegetation( sm.get_ter( n ) ) ||
                std::abs( n.x() - p.x() ) + std::abs( n.y() - p.y() ) <=
                std::abs( sp.pos.x() - p.x() ) + std::abs( sp.pos.y() - p.y() ) ) {
                continue;
            }
            if( std::none_of( sm.spawns.begin(), sm.spawns.end(), [&]( const spawn_point &other ) {
                return other.pos == n;
            } ) ) {
                sp.pos = n;
                return true;
            }
        }
    }
    return false;
}

bool corridor( const tile &pos )
{
    const auto loc = region::inspect( pos );
    const auto &id = loc.type.terrain;
    return loc.type.source == "dda" && loc.extra.empty() && loc.type.guard == "readonly" &&
           ( id == "road" || id == "road_nesw_manhole" || id == "rural_road" ||
             id == "rural_road_forest" || id == "forest_trail" || id == "bridgehead_ground" );
}

int trail_mask( const tile &pos )
{
    point_abs_om key;
    tripoint_om_omt local_pos;
    std::tie( key, local_pos ) = project_remain<coords::om>( pos );
    const auto &loaded = overmap_buffer.loaded_overmaps();
    const auto it = loaded.find( key );
    if( it == loaded.end() ) {
        return 0;
    }
    const oter_id t = it->second->ter( local_pos );
    int mask = 0;
    if( t->get_type_id().str() == "forest_trail" && corridor( pos ) ) {
        for( int i = 0; i < 4; ++i ) {
            if( t->has_connection( om_direction::all[i] ) ) {
                mask |= 1 << i;
            }
        }
    }
    return mask;
}

// A side trip can follow up to four existing trail segments from a used
// road. Do not walk through marsh, deep forest or across administrative edges
// without the actual connecting trail.
evacuation::passage traffic( const tile &pos, unsigned seed, int now )
{
    auto best = evacuation::passing( pos, seed, now );
    std::set<tile> seen{ pos };
    std::queue<std::tuple<tile, tile, int>> open;
    for( const point &dir : dirs ) {
        if( trail_mask( pos + dir ) ) {
            open.emplace( pos + dir, pos + dir, 1 );
            seen.insert( pos + dir );
        }
    }
    while( !open.empty() ) {
        const auto [p, first, depth] = open.front();
        open.pop();
        auto via = evacuation::passing( p, seed, now );
        if( via.minute >= 0 && via.minute + depth * 10 <= now &&
            ( best.minute < 0 || via.minute + depth * 10 < best.minute ) ) {
            via.minute += depth * 10;
            via.road = first;
            best = via;
        }
        if( depth < 4 ) {
            const int mask = trail_mask( p );
            for( int i = 0; i < 4; ++i ) {
                const tile n = p + dirs[i];
                if( !seen.count( n ) && ( mask & ( 1 << i ) ) &&
                    ( trail_mask( n ) & ( 1 << ( ( i + 2 ) % 4 ) ) ) ) {
                    seen.insert( n );
                    open.emplace( n, first, depth + 1 );
                }
            }
        }
    }
    return best;
}
} // namespace

std::string habitat( const region::location &loc )
{
    const auto &m = loc.type;
    if( loc.pos.z() != 0 || m.source != "dda" || m.attributes.source != "dda" ||
        ( m.guard != "readonly" && m.guard != "unknown" && m.guard != "special" &&
          !( m.guard == "extra" && burn_extra( loc.extra ) ) ) ||
        ( !loc.extra.empty() && !burn_extra( loc.extra ) ) ) {
        return {};
    }
    const std::string &id = m.terrain;
    static const std::set<std::string> fields = {
        "farm_1", "farm_4", "farm_5", "farm_6", "farm_7", "farm_8", "farm_9",
        "farmland_straight", "farmland_turn", "farmland_turn_inside", "farmland_U",
        "hayfield_straight", "hayfield_turnL", "hayfield_turnR", "hayfield_end"
    };
    if( fields.count( id ) && ( loc.special.empty() || loc.special == "Farm Mutable" ) ) {
        return "farm";
    }
    if( !loc.special.empty() && loc.special != id ) {
        return {};
    }
    if( id == "field" || id == "forest" || id == "forest_thick" || id == "forest_trail" ) {
        return id;
    }
    if( id == "forest_water" ) {
        return "wetland";
    }
    static const std::set<std::string> shores = {
        "river", "river_ne", "river_nw", "river_se", "river_sw", "river_c_not_ne",
        "river_c_not_nw", "river_c_not_se", "river_c_not_sw", "lake_shore", "ocean_shore"
    };
    if( shores.count( id ) ) {
        return "shore";
    }
    return id == "ravine_edge" ? "cliff" : "";
}

bool candidate( const region::location &loc )
{
    if( habitat( loc ).empty() || sites.count( loc.pos ) ) {
        return false;
    }
    if( burn_extra( loc.extra ) ) {
        return true;
    }
    return minutes( calendar::turn ) < 14 * 1440 &&
           std::any_of( dirs.begin(), dirs.end(), [&]( const point &d ) {
        return corridor( loc.pos + d );
    } );
}

void remember( const region::location &loc, const std::string &baseline )
{
    if( !baseline.empty() && !sites.count( loc.pos ) ) {
        site &s = sites[loc.pos];
        s.terrain = loc.type.terrain;
        s.baseline = baseline;
        s.source = loc.extra;
        s.minute = minutes( calendar::turn );
    }
}

bool pending( const tile &pos )
{
    const auto it = sites.find( pos );
    return it != sites.end() && !it->second.baseline.empty();
}

void cancel( const tile &pos )
{
    if( pending( pos ) ) {
        sites.erase( pos );
    }
}

void arrive( const region::location &loc, const history::footprint &parts,
             const std::string &baseline, unsigned seed )
{
    if( !pending( loc.pos ) ) {
        return;
    }
    site &s = sites.at( loc.pos );
    if( !enabled() || habitat( loc ).empty() || s.terrain != loc.type.terrain ||
        s.source != loc.extra || s.baseline != baseline ||
        std::find( parts.begin(), parts.end(), nullptr ) != parts.end() ) {
        sites.erase( loc.pos );
        return;
    }
    s.baseline.clear();
    if( burn_extra( loc.extra ) ) {
        // Only the original generator's dead grass is evidence. No backdated
        // ignition, no inference from dirt, ash, dead trees or nearby fires.
        for( int i = 0; i < cells; ++i ) {
            const auto &sm = *parts[quadrant( i )];
            if( sm.get_ter( local( i ) ) == dead.id() && safe( sm, local( i ) ) ) {
                s.patches[i] = { grass.str(), s.minute, true };
                ++s.burned;
            }
        }
        emit( loc.pos, "original", s.burned, s.minute );
    } else if( get_option<bool>( "OFFSCREEN_EVACUATION" ) ) {
        const auto route = traffic( loc.pos, seed, minutes( calendar::turn ) );
        if( route.minute >= 0 && !anomaly::avoids( loc.pos, route.minute ) ) {
            s.source = "traffic";
            s.minute = route.minute;
            s.origin = route.origin;
            s.road = route.road;
            for( int side = 0; side < 4; ++side ) {
                if( loc.pos + dirs[side] != s.road ) {
                    continue;
                }
                for( int i : approach( parts, side ) ) {
                    auto &sm = *parts[quadrant( i )];
                    const auto p = local( i );
                    s.patches[i] = { sm.get_ter( p ).id().str(), s.minute, false };
                    sm.set_ter( p, grazed.id() );
                    ++s.tracks;
                }
                for( const auto &entry : s.patches ) {
                    const int i = entry.first;
                    if( avoid( *parts[quadrant( i )], local( i ) ) ) {
                        ++s.animals;
                        break;
                    }
                }
            }
            emit( loc.pos, "tracks", s.tracks, s.minute );
            emit( loc.pos, "animal", s.animals, s.minute );
        }
    }
    if( s.patches.empty() ) {
        sites.erase( loc.pos );
    }
}

bool fuel( const tripoint_abs_ms &pos, const submap &sm, point_sm_ms p )
{
    if( pos.z() != 0 || !vegetation( sm.get_ter( p ) ) || !bare( sm, p ) || !enabled() ) {
        return false;
    }
    const auto loc = region::inspect( project_to<coords::omt>( pos ) );
    const std::string kind = habitat( loc );
    return !anomaly::protected_core( loc.pos ) && !kind.empty() && kind != "wetland" && kind != "shore" && loc.extra.empty();
}

int remaining( const tripoint_abs_ms &pos )
{
    const auto it = fronts.find( pos );
    return it == fronts.end() ? 3 : it->second;
}

void spread( const tripoint_abs_ms &pos, int left )
{
    fronts[pos] = left;
}

void exhausted( const tripoint_abs_ms &pos, submap &sm, point_sm_ms p, time_point when )
{
    fronts.erase( pos );
    if( !fuel( pos, sm, p ) ) {
        return;
    }
    const tile omt = project_to<coords::omt>( pos );
    const auto offset = pos - project_to<coords::ms>( omt );
    site &s = sites[omt];
    s.baseline.clear();
    s.terrain = region::inspect( omt ).type.terrain;
    s.source = "fire";
    s.minute = minutes( when );
    const int i = offset.x() + offset.y() * width;
    s.patches[i] = { grass.str(), s.minute, true };
    sm.set_ter( p, dead.id() );
    ++s.burned;
    if( !s.animals && avoid( sm, p ) ) {
        ++s.animals;
        emit( omt, "animal", 1, s.minute );
    }
    emit( omt, "burned", 1, s.minute );
}

void resume( const tripoint_abs_sm &pos, submap &sm )
{
    if( pos.z() != 0 ) {
        return;
    }
    // Live fields now belong to the bubble. Metadata cannot restart a fire.
    if( !fronts.empty() ) {
        const auto base = project_to<coords::ms>( pos );
        for( int x = 0; x < SEEX; ++x ) {
            for( int y = 0; y < SEEY; ++y ) {
                fronts.erase( base + point( x, y ) );
            }
        }
    }
    const tile omt = project_to<coords::omt>( pos );
    auto found = sites.find( omt );
    if( found == sites.end() || found->second.patches.empty() || !enabled() ) {
        return;
    }
    site &s = found->second;
    const auto loc = region::inspect( omt );
    const bool valid = loc.type.terrain == s.terrain && !habitat( loc ).empty() &&
                       ( burn_extra( s.source ) ? loc.extra == s.source : loc.extra.empty() );
    const auto offset = pos - project_to<coords::sm>( omt );
    const int q = offset.x() + offset.y() * 2;
    const int now = minutes( calendar::turn );
    int recovered = 0;
    int cancelled = 0;
    for( auto it = s.patches.begin(); it != s.patches.end(); ) {
        const int i = it->first;
        if( quadrant( i ) != q ) {
            ++it;
            continue;
        }
        const patch &old = it->second;
        const point_sm_ms p = local( i );
        const ter_str_id target( old.restore );
        const bool changed = !valid || !safe( sm, p ) || !target.is_valid() ||
                             !vegetation( target.id() ) ||
                             sm.get_ter( p ) != ( old.burned ? dead.id() : grazed.id() );
        if( changed ) {
            ++cancelled;
        } else if( now - old.minute >= ( old.burned ? 90 * 1440 : trace_life ) &&
                   ( !old.burned || season_of_year( calendar::turn ) != WINTER ) ) {
            sm.set_ter( p, target.id() );
            ++recovered;
        } else {
            ++it;
            continue;
        }
        it = s.patches.erase( it );
    }
    s.recovered += recovered;
    s.cancelled += cancelled;
    emit( omt, "recovered", recovered, now );
    emit( omt, "cancelled", cancelled, now );
}

void clear()
{
    sites.clear();
    fronts.clear();
}

static void describe( JsonOut &out, const site &s )
{
    out.member( "source", s.source );
    out.member( "origin", s.origin );
    out.member( "road", s.road );
    out.member( "minute", s.minute );
    out.member( "tracks", s.tracks );
    out.member( "burned", s.burned );
    out.member( "recovered", s.recovered );
    out.member( "cancelled", s.cancelled );
    out.member( "animals", s.animals );
}

void write( JsonOut &out, const region::location &loc )
{
    const auto found = sites.find( loc.pos );
    const std::string kind = habitat( loc );
    if( kind.empty() && found == sites.end() ) {
        return;
    }
    out.member( "wild" );
    out.start_object();
    out.member( "habitat", kind );
    out.member( "enabled", enabled() );
    if( found != sites.end() ) {
        const site &s = found->second;
        describe( out, s );
        out.member( "pending", !s.baseline.empty() );
        out.member( "remaining", s.patches.size() );
        out.member( "marks" );
        out.start_array();
        for( const auto &[i, mark] : s.patches ) {
            out.write( std::array<int, 4>{ i % width, i / width, mark.minute, mark.burned ? 1 : 0 } );
        }
        out.end_array();
    }
    out.end_object();
}

void save( JsonOut &out )
{
    out.member( "fronts" );
    out.start_array();
    for( const auto &[p, left] : fronts ) {
        out.start_array();
        out.write( p );
        out.write( left );
        out.end_array();
    }
    out.end_array();
    out.member( "wilderness" );
    out.start_array();
    for( const auto &[pos, s] : sites ) {
        out.start_object();
        out.member( "pos", pos );
        out.member( "terrain", s.terrain );
        out.member( "baseline", s.baseline );
        describe( out, s );
        out.member( "patches" );
        out.start_array();
        for( const auto &[i, mark] : s.patches ) {
            out.start_array();
            out.write( i );
            out.write( mark.restore );
            out.write( mark.minute );
            out.write( mark.burned );
            out.end_array();
        }
        out.end_array();
        out.end_object();
    }
    out.end_array();
}

void load( const JsonObject &obj )
{
    for( JsonArray a : obj.get_array( "fronts" ) ) {
        tripoint_abs_ms pos;
        a.read( 0, pos );
        const int left = a.get_int( 1 );
        if( pos.z() == 0 && left >= 0 && left <= 2 ) {
            fronts[pos] = left;
        }
    }
    for( JsonObject entry : obj.get_array( "wilderness" ) ) {
        tile pos;
        entry.read( "pos", pos );
        site s;
        entry.read( "terrain", s.terrain );
        entry.read( "baseline", s.baseline );
        entry.read( "source", s.source );
        entry.read( "origin", s.origin );
        entry.read( "road", s.road );
        entry.read( "minute", s.minute );
        entry.read( "tracks", s.tracks );
        entry.read( "burned", s.burned );
        entry.read( "recovered", s.recovered );
        entry.read( "cancelled", s.cancelled );
        entry.read( "animals", s.animals );
        for( JsonArray a : entry.get_array( "patches" ) ) {
            const int i = a.get_int( 0 );
            if( i >= 0 && i < cells && a.get_int( 2 ) >= 0 ) {
                patch &mark = s.patches[i];
                a.read( 1, mark.restore );
                a.read( 2, mark.minute );
                a.read( 3, mark.burned );
            }
        }
        if( pos.z() == 0 ) {
            sites.emplace( pos, std::move( s ) );
        }
    }
}
} // namespace offscreen::wild
