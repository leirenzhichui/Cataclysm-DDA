#include "offscreen_anomaly.h"

#include <algorithm>
#include <array>
#include <map>
#include <queue>
#include <string>
#include <vector>

#include "automation_telemetry.h"
#include "calendar.h"
#include "field.h"
#include "field_type.h"
#include "json.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "mapdata.h"
#include "npc.h"
#include "offscreen_events.h"
#include "offscreen_region.h"
#include "options.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "point.h"
#include "submap.h"
#include "trap.h"
#include "type_id.h"

namespace offscreen::anomaly
{
namespace
{
constexpr int width = 2 * SEEX;
constexpr int day = 1440;
constexpr int latency = 30 * day;
const std::array<point, 4> dirs = { point::north, point::east, point::south, point::west };
const ter_str_id fungus( "t_fungus" );
const ter_str_id grass( "t_grass" );
const ter_str_id tall( "t_grass_tall" );
const ter_str_id long_grass( "t_grass_long" );
const trap_str_id portal( "tr_portal" );

struct source {
    std::string kind;
    int since = 0;
    int until = -1;

    bool active( int at ) const {
        return since <= at && ( until < 0 || at < until );
    }
};

struct edge {
    tile origin;
    int minute = 0;
    std::string result;
    std::vector<int> marks;
};

std::map<tile, source> sources;
std::map<tile, edge> edges;

int now()
{
    return to_minutes<int>( enabled_elapsed( calendar::start_of_cataclysm, calendar::turn ) );
}

bool enabled()
{
    return get_option<bool>( "OFFSCREEN_SIMULATION" ) && get_option<bool>( "OFFSCREEN_ANOMALIES" );
}

bool spread()
{
    return enabled() && get_option<bool>( "OFFSCREEN_FUNGAL" );
}

void notify( const tile &pos, const std::string &effect, const tile &origin, int count )
{
    if( automation::telemetry::recording() ) {
        automation::telemetry::emit( "hazard", pos.to_string() + " " + effect, [&]( JsonOut &out ) {
            out.member( "pos", pos );
            out.member( "origin", origin );
            out.member( "effect", effect );
            out.member( "minute", now() );
            out.member( "count", count );
        } );
    }
}

const submap &part( const footprint &parts, int i )
{
    return *parts[i % width / SEEX + 2 * ( i / width / SEEY )];
}

point_sm_ms local( int i )
{
    return point_sm_ms( i % SEEX, i / width % SEEY );
}

bool plain( const submap &sm, const point_sm_ms &p )
{
    const ter_id t = sm.get_ter( p );
    return ( t == grass.id() || t == tall.id() || t == long_grass.id() ) &&
           !sm.camp && sm.vehicles.empty() && sm.partial_constructions.empty() &&
           sm.get_furn( p ) == furn_str_id::NULL_ID().id() && sm.get_trap( p ) == tr_null &&
           !sm.has_graffiti( p ) && sm.get_radiation( p ) == 0 && sm.get_items( p ).empty() &&
           sm.get_field( p ).field_count() == 0 &&
           std::none_of( sm.spawns.begin(), sm.spawns.end(), [&]( const spawn_point &sp ) {
        return sp.pos == p;
    } );
}

bool infected( const submap &sm, const point_sm_ms &p )
{
    return sm.get_ter( p ).obj().has_flag( ter_furn_flag::TFLAG_FUNGUS );
}

bool complete( const footprint &parts )
{
    return std::find( parts.begin(), parts.end(), nullptr ) == parts.end();
}

footprint lookup( const tile &pos )
{
    footprint parts{};
    const auto base = project_to<coords::sm>( pos );
    for( int q = 0; q < 4; ++q ) {
        parts[q] = MAPBUFFER.lookup_submap( base + point( q % 2, q / 2 ) );
    }
    return parts;
}

// Only map generation or an explicit test fixture can establish a source.
// An edge created on return is never reconsidered as a new origin.
std::string evidence( const region::location &loc, const footprint &parts )
{
    bool bed = false;
    bool gate = false;
    bool rift = false;
    for( int i = 0; i < width * width; ++i ) {
        const auto &sm = part( parts, i );
        const auto p = local( i );
        bed = bed || infected( sm, p );
        gate = gate || sm.get_trap( p ) == portal.id();
        rift = rift || ( sm.field_count && sm.get_field( p ).find_field( fd_fatigue ) );
    }
    const std::string &kind = loc.type.attributes.anomaly;
    const bool marked_fungus = loc.type.attributes.id == "protected_fungal";
    if( ( marked_fungus && ( gate || rift || ( !loc.extra.empty() && loc.extra != "mx_fungal_zone" ) ) ) ||
        ( bed && ( gate || rift || ( !kind.empty() && kind != "fungal" ) ) ) ||
        ( ( gate || rift ) && !kind.empty() && kind != "portal" ) ||
        ( loc.extra == "mx_fungal_zone" && ( gate || rift ) ) ) {
        return "conflict";
    }
    if( gate || rift ) {
        return gate ? "portal" : "rift";
    }
    if( bed && ( kind == "fungal" || target( loc ) ) &&
        ( loc.extra.empty() || loc.extra == "mx_fungal_zone" ) ) {
        return "fungal";
    }
    if( loc.extra == "mx_fungal_zone" ) {
        // This extra may only have placed spawns. No ground expansion without a bed.
        return "fungal_zone";
    }
    if( kind == "triffid" || kind == "mi-go" || kind == "ants" || kind == "nether" ||
        kind == "crater" ) {
        return kind;
    }
    return {};
}

// Flood only the existing source tile. Do not cross water, buildings or gaps.
// Each receiving tile can acquire a single strip along its shared edge.
std::array<bool, width * width> reachable( const footprint &parts )
{
    std::array<bool, width * width> seen{};
    std::queue<int> open;
    for( int i = 0; i < width * width; ++i ) {
        const submap &sm = part( parts, i );
        const auto p = local( i );
        if( infected( sm, p ) && sm.get_ter( p ).obj().movecost > 0 ) {
            seen[i] = true;
            open.push( i );
        }
    }
    while( !open.empty() ) {
        const int i = open.front();
        open.pop();
        for( const point &d : dirs ) {
            const point p = point( i % width, i / width ) + d;
            if( p.x < 0 || p.x >= width || p.y < 0 || p.y >= width ) {
                continue;
            }
            const int j = p.y * width + p.x;
            if( !seen[j] && plain( part( parts, j ), local( j ) ) ) {
                open.push( j );
                seen[j] = true;
            }
        }
    }
    return seen;
}

int border( const point &direction, int index )
{
    return direction == point::north ? index :
           direction == point::south ? width * ( width - 1 ) + index :
           direction == point::west ? width * index : width * index + width - 1;
}

void close( const tile &pos, source &s )
{
    s.until = now();
    notify( pos, "源头已失效", pos, 0 );
}

} // namespace

bool target( const region::location &loc )
{
    const auto &m = loc.type;
    return loc.pos.z() == 0 && m.source == "dda" && m.attributes.source == "dda" &&
           loc.extra.empty() && loc.special.empty() && m.guard == "readonly" &&
           m.attributes.anomaly.empty() && ( m.terrain == "field" || m.terrain == "forest" ||
                   m.terrain == "forest_thick" );
}

void observe( const region::location &loc, const footprint &parts )
{
    if( loc.pos.z() != 0 || loc.type.source != "dda" || loc.type.attributes.source != "dda" ||
        !complete( parts ) || sources.count( loc.pos ) || edges.count( loc.pos ) || !enabled() ) {
        return;
    }
    const std::string kind = evidence( loc, parts );
    if( !kind.empty() ) {
        const int minute = now();
        sources[loc.pos] = { kind, minute, ( kind == "rift" || kind == "fungal_zone" ) ? minute + day : -1 };
        notify( loc.pos, kind == "conflict" ? "异常重叠，保留原状" : "确认异常源", loc.pos, 0 );
    }
}

bool protected_core( const tile &pos )
{
    return sources.count( pos ) != 0;
}

bool avoids( const tile &pos, int minute )
{
    if( sources.empty() || pos.z() != 0 || !enabled() ) {
        return false;
    }
    const auto active = [minute]( const tile &p ) {
        const auto it = sources.find( p );
        return it != sources.end() && it->second.active( minute );
    };
    return active( pos ) || std::any_of( dirs.begin(), dirs.end(), [&]( const point &dir ) {
        return active( pos + dir );
    } );
}

void refresh( const tile &pos )
{
    auto it = sources.find( pos );
    if( it == sources.end() || !it->second.active( now() ) ) {
        return;
    }
    auto &s = it->second;
    if( s.kind != "portal" && s.kind != "rift" && s.kind != "fungal" ) {
        return;
    }
    const auto parts = lookup( pos );
    const auto loc = region::inspect( pos );
    if( complete( parts ) && loc.type.guard != "unloaded" ) {
        const std::string actual = evidence( loc, parts );
        if( actual == "conflict" ) {
            s.kind = actual;
            notify( pos, "异常重叠，保留原状", pos, 0 );
        } else if( actual != s.kind ) {
            close( pos, s );
        }
    }
}

void resume( const tripoint_abs_sm &pos, submap &sm )
{
    if( pos.z() != 0 || sources.empty() || !enabled() ) {
        return;
    }
    const tile here = project_to<coords::omt>( pos );
    if( protected_core( here ) ) {
        refresh( here );
        return;
    }
    if( edges.count( here ) || history::is_start( here ) ) {
        return;
    }
    const int at = now();
    int risks = 0;
    tile origin;
    bool found = false;
    for( const point &d : dirs ) {
        const auto it = sources.find( here + d );
        if( it != sources.end() && it->second.active( at ) ) {
            refresh( it->first );
            const auto &s = it->second;
            if( !s.active( at ) ) {
                continue;
            }
            ++risks;
            if( s.kind == "fungal" && at - s.since >= latency ) {
                origin = it->first;
                found = true;
            }
        }
    }
    if( !found || !target( region::inspect( here ) ) ) {
        return;
    }
    const auto om = overmap_buffer.get_existing( project_to<coords::om>( here.xy() ) );
    if( !om || std::any_of( om->get_npcs().begin(), om->get_npcs().end(), [&]( const auto &who ) {
        return who && who->pos_abs_omt().xy() == here.xy();
    } ) ) {
        return;
    }
    if( risks > 1 || !spread() ) {
        const std::string reason = risks > 1 ? "重叠影响，保留原状" : "仅观察外围";
        edges[here] = { origin, at, reason, {} };
        notify( here, reason, origin, 0 );
        return;
    }
    const auto loc = region::inspect( origin );
    if( loc.type.guard == "unloaded" || loc.type.source != "dda" ||
        loc.type.attributes.source != "dda" ) {
        return;
    }
    const point dir = ( origin - here ).xy().raw();
    const point offset = ( pos - project_to<coords::sm>( here ) ).xy().raw();
    if( ( dir.x && offset.x != ( dir.x > 0 ) ) || ( dir.y && offset.y != ( dir.y > 0 ) ) ) {
        return;
    }
    const auto parts = lookup( origin );
    if( !complete( parts ) ) {
        return;
    }
    const auto seen = reachable( parts );
    // Choose the same contact regardless of the order of the four loads.
    const auto adjacent = [&]( int i ) {
        return seen[border( point( -dir.x, -dir.y ), i )];
    };
    const int start = ( dir.x ? offset.y : offset.x ) * SEEX;
    int first = 0;
    while( first < width && !adjacent( first ) ) {
        ++first;
    }
    if( first < width && ( first < start || first >= start + SEEX ) ) {
        return;
    }
    edge &e = edges[here];
    e.origin = origin;
    e.minute = at;
    for( int i = first; i < start + SEEX && e.marks.size() < 3 && adjacent( i ); ++i ) {
        const int index = border( dir, i );
        const auto p = local( index );
        if( !plain( sm, p ) ) {
            break;
        }
        sm.set_ter( p, fungus.id() );
        e.marks.push_back( index );
    }
    e.result = e.marks.empty() ? "地表阻断" : "真菌边缘";
    notify( here, e.result, origin, static_cast<int>( e.marks.size() ) );
}

static void write_source( JsonOut &out, const tile &pos, const source &s )
{
    out.start_object();
    out.member( "pos", pos );
    out.member( "kind", s.kind );
    out.member( "since", s.since );
    out.member( "until", s.until );
    out.end_object();
}

static void write_edge( JsonOut &out, const tile &pos, const edge &e )
{
    out.start_object();
    out.member( "pos", pos );
    out.member( "origin", e.origin );
    out.member( "minute", e.minute );
    out.member( "result", e.result );
    out.member( "marks", e.marks );
    out.end_object();
}

void write( JsonOut &out, const tile &pos )
{
    if( pos.z() != 0 ) {
        return;
    }
    out.member( "hazard_now", now() );
    out.member( "hazard_enabled", enabled() );
    out.member( "fungal_enabled", spread() );
    out.member( "hazards" );
    out.start_array();
    const auto append = [&]( const tile &p ) {
        const auto it = sources.find( p );
        if( it != sources.end() ) {
            write_source( out, p, it->second );
        }
    };
    append( pos );
    for( const point &d : dirs ) {
        append( pos + d );
    }
    out.end_array();
    const auto it = edges.find( pos );
    if( it != edges.end() ) {
        out.member( "hazard_edge" );
        write_edge( out, pos, it->second );
    }
}

void clear()
{
    sources.clear();
    edges.clear();
}

void save( JsonOut &out )
{
    out.member( "hazards" );
    out.start_array();
    for( const auto &[p, s] : sources ) {
        write_source( out, p, s );
    }
    out.end_array();
    out.member( "hazard_edges" );
    out.start_array();
    for( const auto &[p, e] : edges ) {
        write_edge( out, p, e );
    }
    out.end_array();
}

void load( const JsonObject &obj )
{
    for( JsonObject row : obj.get_array( "hazards" ) ) {
        tile p;
        source s;
        if( row.read( "pos", p ) && p.z() == 0 && row.read( "kind", s.kind ) &&
            row.read( "since", s.since ) && s.since >= 0 && row.read( "until", s.until ) ) {
            sources.emplace( p, s );
        }
    }
    for( JsonObject row : obj.get_array( "hazard_edges" ) ) {
        tile p;
        edge e;
        if( row.read( "pos", p ) && p.z() == 0 && row.read( "origin", e.origin ) &&
            row.read( "minute", e.minute ) && row.read( "result", e.result ) &&
            row.read( "marks", e.marks ) && e.marks.size() <= 3 ) {
            edges.emplace( p, e );
        }
    }
}
} // namespace offscreen::anomaly
