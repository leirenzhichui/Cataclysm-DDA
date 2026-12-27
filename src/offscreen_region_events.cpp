#include "offscreen_region_events.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <tuple>
#include <utility>

#include "city.h"
#include "json.h"
#include "offscreen_anomaly.h"
#include "offscreen_region.h"
#include "omdata.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "point.h"
#include "type_id.h"

namespace offscreen::evacuation
{
namespace
{
constexpr int range = 6;
constexpr int opportunities = 4;
constexpr int deadline = 80;
constexpr int travel = 10;
constexpr int search = 5;
constexpr int carry = 8;
const std::array<point, 4> dirs = { point::north, point::east, point::south, point::west };
std::map<tile, wave> plans;

int distance( const tile &a, const tile &b )
{
    return std::abs( a.x() - b.x() ) + std::abs( a.y() - b.y() );
}

int section( const std::string &id, int &count )
{
    count = 1;
    if( id == "house_44_0_0" || id == "house_44_0_1" ) {
        count = 2;
        return id.back() - '0';
    }
    if( id.size() == 15 && id.compare( 0, 10, "megastore_" ) == 0 ) {
        count = 9;
        return ( id[12] - '0' ) * 3 + id[10] - '0';
    }
    if( id == "s_gas_0_0" || id == "s_gas_1_0" || id == "s_gas_0_1" || id == "s_gas_1_1" ) {
        count = 4;
        return ( id.back() - '0' ) * 2 + id[6] - '0';
    }
    return 0;
}

// The caller has already restricted the search to existing overmaps.
const overmap *owner( const tile &pos, tripoint_om_omt &p )
{
    point_abs_om key;
    std::tie( key, p ) = project_remain<coords::om>( pos );
    const auto &loaded = overmap_buffer.loaded_overmaps();
    const auto it = loaded.find( key );
    return it == loaded.end() ? nullptr : it->second.get();
}

struct road {
    int mask = 0;
    bool surprise = false;
};

road connections( const tile &pos )
{
    tripoint_om_omt p;
    const overmap *om = owner( pos, p );
    if( !om ) {
        return {};
    }
    const oter_id ot = om->ter( p );
    const std::string id = ot->get_type_id().str();
    const std::string extra = om->extra( p ).str();
    // Confirmed gates use the observation interval, not a timeless roadblock.
    const bool timed = ( extra == "mx_portal" || extra == "mx_portal_in" ||
                         extra == "mx_fungal_zone" ) && anomaly::protected_core( pos );
    if( !extra.empty() && !timed ) {
        return { 0, extra == "mx_roadblock" || extra == "mx_roadblock_mil" };
    }
    if( id == "bridge" || id == "bridgehead_ground" ) {
        const oter_id deck = om->ter( p + tripoint( 0, 0, 1 ) );
        if( deck->get_type_id().str() != ( id == "bridge" ? "bridge_road" : "bridgehead_ramp" ) ||
            deck->get_rotation() % 2 != ot->get_rotation() % 2 ) {
            return {};
        }
        return { ot->get_rotation() % 2 ? 10 : 5, false };
    }
    if( id != "road" && id != "road_nesw_manhole" && id != "rural_road" &&
        id != "rural_road_forest" ) {
        return {};
    }
    int mask = 0;
    for( int i = 0; i < 4; ++i ) {
        if( ot->has_connection( om_direction::all[i] ) ) {
            mask |= 1 << i;
        }
    }
    return { mask, false };
}

bool connected( const tile &a, const tile &b )
{
    for( int i = 0; i < 4; ++i ) {
        if( a + dirs[i] == b ) {
            return ( connections( a ).mask & ( 1 << i ) ) &&
                   ( connections( b ).mask & ( 1 << ( ( i + 2 ) % 4 ) ) );
        }
    }
    return false;
}

bool complete( const region::location &loc )
{
    int count;
    section( loc.type.terrain, count );
    if( count == 1 ) {
        return true;
    }
    const int width = count == 9 ? 3 : 2;
    for( int i = 0; i < count; ++i ) {
        point offset( i % width, i / width );
        for( int j = 0; j < loc.rotation; ++j ) {
            offset = point( -offset.y, offset.x );
        }
        const auto part = region::inspect( loc.anchor + offset );
        int total;
        if( part.anchor != loc.anchor || part.rotation != loc.rotation ||
            !part.type.guard.empty() || part.special != loc.special ||
            section( part.type.terrain, total ) != i || total != count ) {
            return false;
        }
    }
    return true;
}

lane trace( const tile &origin, int dir, int minute )
{
    lane result;
    std::vector<tile> path;
    tile here = origin;
    std::set<tile> seen{ origin };
    for( int step = 1; step <= range; ++step ) {
        // At a bend or junction, prefer the existing outward road, then turn.
        // Never cross an unconnected road or walk through missing terrain.
        bool advanced = false;
        int obstruction = 0;
        for( const int turn : { 0, 1, 3 } ) {
            if( step == 1 && turn != 0 ) {
                break;
            }
            const int d = ( dir + turn ) % 4;
            const tile next = here + dirs[d];
            if( seen.count( next ) || !( connections( here ).mask & ( 1 << d ) ) ) {
                continue;
            }
            if( anomaly::avoids( next, minute + step * travel ) ) {
                continue;
            }
            if( !connected( here, next ) ) {
                obstruction = connections( next ).surprise ? step : obstruction;
                continue;
            }
            here = next;
            dir = d;
            path.push_back( here );
            seen.insert( here );
            advanced = true;
            break;
        }
        if( !advanced ) {
            result.blocked = true;
            result.surprise = obstruction;
            break;
        }
        for( int i = 0; i < 4; ++i ) {
            const auto loc = region::inspect( here + dirs[i] );
            if( anomaly::avoids( loc.pos, minute + step * travel + search ) ||
                !loc.type.guard.empty() || loc.rotation != ( i + 2 ) % 4 ||
                loc.type.attributes.base == "facility" || !loc.type.attributes.loot || !complete( loc ) ) {
                continue;
            }
            result.targets.push_back( { loc.anchor, loc.pos, loc.type.terrain, path } );
        }
    }
    return result;
}

bool still_connected( const wave &w, const stop &s )
{
    tile prev = w.origin;
    int minute = w.day * 1440 + s.delay;
    for( const tile &p : s.path ) {
        minute += travel;
        if( anomaly::avoids( p, minute ) || !connected( prev, p ) ) {
            return false;
        }
        prev = p;
    }
    const auto loc = region::inspect( s.entrance );
    return !anomaly::avoids( s.entrance, w.day * 1440 + s.minutes ) &&
           loc.type.guard.empty() && loc.type.terrain == s.terrain && loc.anchor == s.anchor &&
           s.entrance + dirs[loc.rotation] == prev && complete( loc );
}

int departure( const tile &origin, unsigned seed )
{
    const unsigned key = seed ^ static_cast<unsigned>( origin.x() ) * 7919U ^
                         static_cast<unsigned>( origin.y() ) * 4051U;
    return 3 + static_cast<int>( ( key ^ ( key >> 16 ) ) % 4 );
}
} // namespace

int share( const std::string &terrain, const std::string &entrance )
{
    int count;
    const int part = section( terrain, count );
    int other;
    const int start = entrance.empty() ? 0 : section( entrance, other );
    if( !entrance.empty() && count != other ) {
        return 0;
    }
    const int rank = ( part + count - start ) % count;
    return carry / count + ( rank < carry % count ? 1 : 0 );
}

wave allocate( const tile &origin, int day, const std::array<lane, 4> &roads )
{
    wave w;
    w.origin = origin;
    w.day = day;
    std::array<size_t, 4> next{};
    std::array<int, 4> spent{};
    std::set<tile> assigned;
    std::vector<int> exits;
    for( int d = 0; d < 4; ++d ) {
        const lane &r = roads[d];
        if( r.blocked ) {
            w.blocked |= 1 << d;
        }
        if( r.surprise ) {
            w.late |= 1 << d;
        }
        if( !r.targets.empty() || r.surprise ) {
            exits.push_back( d );
        }
    }
    if( exits.empty() ) {
        return w;
    }
    // Reserve direct approaches first. A delayed party cannot displace a
    // direct search and thereby let that search reach a more distant farm.
    const auto reserve = [&]( int d, int delay ) {
        const lane &r = roads[d];
        while( next[d] < r.targets.size() && assigned.count( r.targets[next[d]].anchor ) ) {
            ++next[d];
        }
        if( next[d] == r.targets.size() ) {
            return false;
        }
        stop s = r.targets[next[d]];
        s.delay = delay;
        s.minutes = travel * static_cast<int>( s.path.size() ) + spent[d] + search + delay;
        if( s.minutes > deadline ) {
            return false;
        }
        ++next[d];
        spent[d] += search;
        assigned.insert( s.anchor );
        w.stops.push_back( std::move( s ) );
        return true;
    };
    std::vector<std::pair<int, size_t>> redirected;
    for( int slot = 0; slot < opportunities; ++slot ) {
        const size_t first = slot % exits.size();
        const int d = exits[first];
        if( !reserve( d, 0 ) ) {
            const int delay = roads[d].surprise ? 2 * travel * roads[d].surprise + spent[d] : 0;
            redirected.emplace_back( delay, first );
        }
    }
    std::sort( redirected.begin(), redirected.end() );
    for( const auto &[delay, first] : redirected ) {
        for( size_t k = 1; k < exits.size(); ++k ) {
            if( reserve( exits[( first + k ) % exits.size()], delay ) ) {
                break;
            }
        }
    }
    return w;
}

static std::set<tile> sources_near( const tile &pos )
{
    // Include all possible entrances of a rotated 3x3 building. Look up at
    // most four existing overmaps, never generate an overmap or a submap.
    constexpr int radius = range + 1 + 4;
    std::set<point_abs_om> nearby;
    for( int x : { -radius, radius } ) {
        for( int y : { -radius, radius } ) {
            nearby.insert( project_to<coords::om>( pos.xy() + point( x, y ) ) );
        }
    }
    std::set<tile> sources;
    for( const auto &key : nearby ) {
        const overmap *om = overmap_buffer.get_existing( key );
        if( !om ) {
            continue;
        }
        for( const city &c : om->cities ) {
            const tile center( project_combine( key, c.pos ), 0 );
            if( c.size > 0 && distance( center, pos ) <= radius ) {
                sources.insert( center );
            }
        }
    }
    return sources;
}

static const wave &plan_for( const tile &center, unsigned seed )
{
    // Freeze the whole distribution, even when this site got no slot.
    // No later load, intervention or empty shelf can re-roll a city.
    if( !plans.count( center ) ) {
        std::array<lane, 4> roads;
        const int mask = connections( center ).mask;
        for( int i = 0; i < 4; ++i ) {
            if( mask & ( 1 << i ) ) {
                roads[i] = trace( center, i, departure( center, seed ) * 1440 );
            }
        }
        plans.emplace( center, allocate( center, departure( center, seed ), roads ) );
    }
    return plans.at( center );
}

// Follow an existing evacuation only as far as the passing road. A blocked
// segment invalidates downstream tracks, not the part already travelled.
passage passing( const tile &pos, unsigned seed, int elapsed )
{
    passage best;
    if( elapsed < 3 * 1440 || elapsed >= 14 * 1440 || pos.z() != 0 ) {
        return best;
    }
    for( const tile &center : sources_near( pos ) ) {
        if( distance( center, pos ) > range + 1 || departure( center, seed ) * 1440 > elapsed ) {
            continue;
        }
        const wave &w = plan_for( center, seed );
        for( const stop &s : w.stops ) {
            tile prev = center;
            int minute = w.day * 1440 + s.delay;
            for( const tile &p : s.path ) {
                minute += travel;
                if( !connected( prev, p ) || minute > elapsed || anomaly::avoids( p, minute ) ) {
                    break;
                }
                if( distance( p, pos ) == 1 && elapsed - minute < 7 * 1440 &&
                    ( best.minute < 0 || minute < best.minute ) ) {
                    best = { center, p, minute };
                }
                prev = p;
            }
        }
    }
    return best;
}

std::vector<visit> arrivals( const tile &pos, unsigned seed, int elapsed )
{
    std::vector<visit> result;
    if( elapsed < 3 * 1440 || pos.z() != 0 ) {
        return result;
    }
    const auto here = region::inspect( pos );
    if( !here.type.guard.empty() ) {
        return result;
    }
    for( const tile &center : sources_near( pos ) ) {
        const int day = departure( center, seed );
        if( day * 1440 > elapsed ) {
            continue;
        }
        const wave &w = plan_for( center, seed );
        for( const stop &s : w.stops ) {
            if( s.anchor != here.anchor ) {
                continue;
            }
            visit v;
            v.origin = center;
            v.minute = w.day * 1440 + s.minutes;
            v.side = here.rotation;
            v.limit = share( here.type.terrain, s.terrain );
            if( v.minute > elapsed ) {
                v.status = "early";
            } else if( !still_connected( w, s ) ) {
                v.status = "interrupted";
            } else if( !v.limit ) {
                v.status = "quota";
            } else {
                v.status = "scheduled";
            }
            result.push_back( v );
        }
    }
    std::sort( result.begin(), result.end(), []( const visit &a, const visit &b ) {
        return std::tie( a.minute, a.origin ) < std::tie( b.minute, b.origin );
    } );
    return result;
}

void write_info( JsonOut &out, const std::vector<visit> &visits )
{
    out.member( "evacuations" );
    out.start_array();
    for( const visit &v : visits ) {
        out.start_object();
        out.member( "origin", v.origin );
        out.member( "minute", v.minute );
        out.member( "limit", v.limit );
        out.member( "removed", v.removed );
        out.member( "status", v.status );
        const auto it = plans.find( v.origin );
        if( it != plans.end() ) {
            const wave &w = it->second;
            out.member( "blocked", w.blocked );
            out.member( "late", w.late );
            out.member( "expired", opportunities - static_cast<int>( w.stops.size() ) );
            out.member( "stops" );
            out.start_array();
            for( const stop &s : w.stops ) {
                out.start_object();
                out.member( "path", s.path );
                out.member( "entrance", s.entrance );
                out.member( "anchor", s.anchor );
                out.member( "minutes", s.minutes );
                out.member( "delay", s.delay );
                out.end_object();
            }
            out.end_array();
        }
        out.end_object();
    }
    out.end_array();
}

void clear()
{
    plans.clear();
}

void save( JsonOut &out )
{
    out.member( "waves" );
    out.start_array();
    for( const auto &pair : plans ) {
        const wave &w = pair.second;
        out.start_object();
        out.member( "origin", w.origin );
        out.member( "day", w.day );
        out.member( "blocked", w.blocked );
        out.member( "late", w.late );
        out.member( "stops" );
        out.start_array();
        for( const stop &s : w.stops ) {
            out.start_array();
            out.write( s.anchor );
            out.write( s.entrance );
            out.write( s.terrain );
            out.write( s.path );
            out.write( s.minutes );
            out.write( s.delay );
            out.end_array();
        }
        out.end_array();
        out.end_object();
    }
    out.end_array();
}

void load( const JsonObject &obj )
{
    for( JsonObject data : obj.get_array( "waves" ) ) {
        wave w;
        data.read( "origin", w.origin );
        data.read( "day", w.day );
        data.read( "blocked", w.blocked );
        data.read( "late", w.late );
        std::set<tile> seen;
        for( JsonArray a : data.get_array( "stops" ) ) {
            stop s;
            a.read( 0, s.anchor );
            a.read( 1, s.entrance );
            a.read( 2, s.terrain );
            a.read( 3, s.path );
            a.read( 4, s.minutes );
            a.read( 5, s.delay );
            if( w.stops.size() < opportunities && w.day >= 3 && w.day <= 6 &&
                s.minutes >= travel + search && s.minutes <= deadline && !s.path.empty() &&
                s.path.size() <= range && seen.insert( s.anchor ).second ) {
                w.stops.push_back( std::move( s ) );
            }
        }
        plans.emplace( w.origin, std::move( w ) );
    }
}
} // namespace offscreen::evacuation
