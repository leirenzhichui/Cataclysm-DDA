#include "offscreen_history.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <queue>
#include <set>
#include <utility>

#include "automation_telemetry.h"
#include "calendar.h"
#include "field.h"
#include "field_type.h"
#include "flag.h"
#include "game.h"
#include "item.h"
#include "json.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "mapdata.h"
#include "npc.h"
#include "offscreen_events.h"
#include "offscreen_wilderness.h"
#include "offscreen_anomaly.h"
#include "offscreen_region.h"
#include "offscreen_region_events.h"
#include "omdata.h"
#include "options.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "point.h"
#include "submap.h"
#include "type_id.h"

namespace offscreen::history
{
namespace
{
constexpr int width = 2 * SEEX;
constexpr int height = 2 * SEEY;
constexpr int size = width * height;
constexpr int version = 1; // Stable RNG stream. Independent of the storage format.
constexpr int storage_version = 5;
const std::array<point, 4> directions = { point::north, point::east, point::south, point::west };
const ter_str_id door( "t_door_c" );
const ter_str_id open_door( "t_door_o" );
const ter_str_id frame( "t_window_frame" );
const mtype_id zombie( "mon_zombie" );

struct record {
    site place;
    int generated = 0;
    int through = -1;
    std::string baseline;
    std::string status = "pending";
    result outcome;
    std::string profile_id;
    std::string source;
    std::string city;
    std::string policy;
    bool regional = false;
    std::vector<evacuation::visit> waves;
};

std::map<tripoint_abs_omt, record> archive;
std::map<point_abs_omt, int> block_counts;
std::map<point_abs_omt, int> region_counts;
std::map<std::string, int> city_counts;
std::map<tripoint_abs_omt, int> building_counts;
std::set<tripoint_abs_omt> starts;

void index_site( const tripoint_abs_omt &pos, const record &row )
{
    ++block_counts[region::partition( pos.xy(), 8 )];
    ++region_counts[region::partition( pos.xy(), 32 )];
    ++building_counts[row.place.anchor];
    if( !row.city.empty() ) {
        ++city_counts[row.city];
    }
}

std::string policy_key( const region::location &loc, const site &s )
{
    return loc.type.attributes.source + "/" + std::to_string( s.activity ) + "/" +
           ( s.loot ? "L" : "-" ) + ( s.doors ? "D" : "-" ) +
           ( s.windows ? "W" : "-" ) + ( s.movement ? "M" : "-" );
}

// All random choices use stable site and event keys. Never consume the game's
// RNG or seed a draw from arrival time, map iteration order or a test marker.
unsigned mix( unsigned value )
{
    value ^= value >> 16;
    value *= 0x7feb352dU;
    value ^= value >> 15;
    value *= 0x846ca68bU;
    return value ^ ( value >> 16 );
}

unsigned location_key( const tripoint_abs_omt &pos, unsigned seed )
{
    return mix( seed ^ mix( static_cast<unsigned>( pos.x() ) ) ^
                mix( static_cast<unsigned>( pos.y() ) + 7919U ) );
}

unsigned site_key( const site &place, unsigned seed )
{
    return location_key( place.anchor, seed ^ ( version * 1009U ) ^
                         ( static_cast<unsigned>( place.kind ) * 257U ) ^ place.rotation );
}

bool numeric( const std::string &s )
{
    return !s.empty() && s.find_first_not_of( "0123456789" ) == std::string::npos;
}

footprint lookup( const tripoint_abs_omt &pos )
{
    footprint parts{};
    const auto origin = project_to<coords::sm>( pos );
    for( int q = 0; q < 4; ++q ) {
        parts[q] = MAPBUFFER.lookup_submap( origin + point( q % 2, q / 2 ) );
    }
    return parts;
}

point xy( int i )
{
    return point( i % width, i / width );
}

point_sm_ms local( int i )
{
    return point_sm_ms( i % SEEX, i / width % SEEY );
}

submap &part( const footprint &parts, int i )
{
    return *parts[i % width / SEEX + 2 * ( i / width / SEEY )];
}

template<class Fn>
void neighbors( int i, Fn fn )
{
    for( const point &dir : directions ) {
        const point p = xy( i ) + dir;
        if( p.x >= 0 && p.x < width && p.y >= 0 && p.y < height ) {
            fn( p.x + p.y * width );
        }
    }
}

bool protected_item( const item &it )
{
    return it.mission_id >= 0 || it.is_favorite || it.is_relic() || it.is_corpse() ||
           it.has_flag( flag_MISSION_ITEM ) || it.has_flag( flag_NO_DROP ) ||
           !it.get_owner().is_null() || !it.get_old_owner().is_null() ||
           it.has_var( "item_label" ) || it.has_var( "name" );
}

bool supplies( const item &it )
{
    if( protected_item( it ) ) {
        return false;
    }
    if( it.is_comestible() ) {
        return it.all_items_ptr().empty() && !it.is_seed();
    }
    if( !it.is_container() || it.is_armor() || it.is_tool() ) {
        return false;
    }
    const auto contents = it.all_items_ptr();
    return !contents.empty() && std::all_of( contents.begin(), contents.end(), []( const item *child ) {
        return child->is_comestible() && !child->is_seed() && !protected_item( *child );
    } );
}

// Check the original post-mapgen layout before modifying a pre-generated site.
// A missing quadrant, new contents or a different layout must not be guessed.
std::string signature( const footprint &parts )
{
    for( const submap *sm : parts ) {
        if( !sm || sm->is_uniform() || sm->camp || !sm->partial_constructions.empty() ) {
            return {};
        }
    }
    uint64_t value = 14695981039346656037ULL;
    const auto add = [&]( const std::string &s ) {
        for( unsigned char c : s ) {
            value = ( value ^ c ) * 1099511628211ULL;
        }
        value = ( value ^ 255U ) * 1099511628211ULL;
    };
    const auto include = [&]( const item &it ) {
        add( it.typeId().str() );
        add( std::to_string( it.charges ) );
        add( std::to_string( to_turn<int>( it.birthday() ) ) );
        add( protected_item( it ) ? "protected" : "ordinary" );
    };
    for( int i = 0; i < size; ++i ) {
        const submap &sm = part( parts, i );
        const auto p = local( i );
        add( sm.get_ter( p ).id().str() );
        add( sm.get_furn( p ).id().str() );
        for( const item &it : sm.get_items( p ) ) {
            include( it );
            for( const item *child : it.all_items_ptr() ) {
                include( *child );
            }
        }
    }
    return std::to_string( value );
}

bool usable( const submap &sm, point_sm_ms p )
{
    const auto &ter = sm.get_ter( p ).obj();
    const auto &furn = sm.get_furn( p ).obj();
    return ( ter.movecost > 0 || sm.get_ter( p ) == door.id() ) && furn.movecost >= 0 &&
           !ter.has_flag( ter_furn_flag::TFLAG_NO_FLOOR ) &&
           !ter.has_flag( ter_furn_flag::TFLAG_DEEP_WATER ) &&
           !ter.has_flag( ter_furn_flag::TFLAG_WALL ) &&
           !sm.get_field( p ).find_field( fd_fire );
}

struct access {
    std::array<int, size> distance{};
    std::vector<int> doors;
    std::vector<int> windows;
};

// Flood from outside, never through a wall, boarded window or locked door.
// Shelves can be reached from a passable neighbor, not from inside a wall.
access routes( const footprint &parts, int side = -1 )
{
    access paths;
    paths.distance.fill( -1 );
    std::queue<int> open;
    const auto visit = [&]( int i, int depth ) {
        if( paths.distance[i] < 0 && usable( part( parts, i ), local( i ) ) ) {
            paths.distance[i] = depth;
            open.push( i );
        }
    };
    for( int i = 0; i < size; ++i ) {
        const point p = xy( i );
        if( ( p.y == 0 && ( side == -1 || side == 0 ) ) ||
            ( p.x == width - 1 && ( side == -1 || side == 1 ) ) ||
            ( p.y == height - 1 && ( side == -1 || side == 2 ) ) ||
            ( p.x == 0 && ( side == -1 || side == 3 ) ) ) {
            visit( i, 0 );
        }
    }
    while( !open.empty() ) {
        const int i = open.front();
        open.pop();
        const auto terrain = part( parts, i ).get_ter( local( i ) );
        if( terrain == door.id() ) {
            paths.doors.push_back( i );
        }
        neighbors( i, [&]( int j ) {
            visit( j, paths.distance[i] + 1 );
        } );
    }
    for( int i = 0; i < size; ++i ) {
        const std::string name = part( parts, i ).get_ter( local( i ) ).id().str();
        if( name == "t_window" || name == "t_window_domestic" || name == "t_window_no_curtains" ) {
            bool outside = false;
            neighbors( i, [&]( int j ) {
                outside |= paths.distance[j] >= 0 && paths.distance[j] <= 6;
            } );
            if( outside ) {
                paths.windows.push_back( i );
            }
        }
    }
    return paths;
}

void count_cargo( result &out, const item &it )
{
    out.cargo[it.typeId().str()] += it.count_by_charges() ? std::max( 1, it.charges ) : 1;
}

struct candidate {
    item *object;
    int tile;
    int depth;
    unsigned key;
};

std::vector<candidate> inventory( const footprint &parts, const access &paths, unsigned key )
{
    std::vector<candidate> goods;
    for( int i = 0; i < size; ++i ) {
        submap &sm = part( parts, i );
        const auto p = local( i );
        const auto &ter = sm.get_ter( p ).obj();
        const auto &furn = sm.get_furn( p ).obj();
        if( sm.get_items( p ).empty() || ter.has_flag( ter_furn_flag::TFLAG_SEALED ) ||
            furn.has_flag( ter_furn_flag::TFLAG_SEALED ) || furn.has_flag( ter_furn_flag::TFLAG_PLANT ) ||
            ter.has_flag( ter_furn_flag::TFLAG_WALL ) || sm.get_field( p ).find_field( fd_fire ) ) {
            continue;
        }
        int depth = paths.distance[i];
        if( depth < 0 && ter.movecost > 0 && furn.movecost < 0 ) {
            neighbors( i, [&]( int j ) {
                const int d = paths.distance[j];
                if( d >= 0 && ( depth < 0 || d < depth ) ) {
                    depth = d;
                }
            } );
        }
        if( depth < 0 ) {
            continue;
        }
        unsigned number = 0;
        for( item &it : sm.get_items( p ) ) {
            if( supplies( it ) ) {
                goods.push_back( { &it, i, depth, mix( key ^ ( i * 4051U + ++number ) ) } );
            }
        }
    }
    return goods;
}

// Relocate at most one ordinary spawn within its own connected component.
// Preserve its count and data. Named, friendly and mission spawns stay put.
bool relocate( const footprint &parts, const access &paths, unsigned key )
{
    for( int q = 0; q < 4; ++q ) {
        submap &sm = *parts[q];
        for( spawn_point &sp : sm.spawns ) {
            if( sp.type != zombie || sp.friendly || sp.mission_id != -1 || sp.name ||
                sp.faction_id != -1 || sp.count != 1 || sp.pos.x() < 0 || sp.pos.x() >= SEEX ||
                sp.pos.y() < 0 || sp.pos.y() >= SEEY ) {
                continue;
            }
            const int i = q % 2 * SEEX + sp.pos.x() + ( q / 2 * SEEY + sp.pos.y() ) * width;
            if( paths.distance[i] <= 0 ) {
                continue;
            }
            std::vector<int> choices;
            neighbors( i, [&]( int j ) {
                if( &part( parts, j ) == &sm && paths.distance[j] >= 0 &&
                    paths.distance[j] < paths.distance[i] && sm.get_ter( local( j ) ) != door.id() &&
                    std::none_of( sm.spawns.begin(), sm.spawns.end(), [&]( const spawn_point &other ) {
                        return other.pos == local( j );
                    } ) ) {
                    choices.push_back( j );
                }
            } );
            if( !choices.empty() ) {
                sp.pos = local( choices[key % choices.size()] );
                return true;
            }
        }
    }
    return false;
}
} // namespace


site identify( const tripoint_abs_omt &pos, const std::string &terrain, int rotation )
{
    site place{ pos, profile::none, rotation, terrain };
    if( pos.z() != 0 || rotation < 0 || rotation > 3 ) {
        return place;
    }
    point offset = point::zero;
    if( terrain == "s_grocery" || terrain == "s_grocery_1" ) {
        place.kind = profile::grocery;
    } else if( terrain.size() == 15 && terrain.compare( 0, 10, "megastore_" ) == 0 &&
               terrain[11] == '_' && terrain.substr( 13 ) == "_0" &&
               terrain[10] >= '0' && terrain[10] <= '2' && terrain[12] >= '0' && terrain[12] <= '2' ) {
        place.kind = profile::grocery;
        offset = point( terrain[10] - '0', terrain[12] - '0' );
    } else if( terrain == "s_gas_0_0" || terrain == "s_gas_1_0" ||
               terrain == "s_gas_0_1" || terrain == "s_gas_1_1" ) {
        offset = point( terrain[6] - '0', terrain.back() - '0' );
    } else if( terrain == "house_44_0_0" || terrain == "house_44_0_1" ) {
        place.kind = profile::home;
        offset.x = terrain.back() - '0';
    } else if( ( terrain.compare( 0, 6, "house_" ) == 0 && numeric( terrain.substr( 6 ) ) ) ||
               ( terrain.compare( 0, 8, "house_w_" ) == 0 && numeric( terrain.substr( 8 ) ) ) ||
               terrain == "house_45_0" ) {
        place.kind = profile::home;
    } else if( terrain == "warehouse" || terrain == "abandonedwarehouse" ||
               ( terrain.compare( 0, 19, "abandonedwarehouse_" ) == 0 && numeric( terrain.substr( 19 ) ) ) ) {
        place.kind = profile::warehouse;
    }
    for( int i = 0; i < rotation; ++i ) {
        offset = point( -offset.y, offset.x );
    }
    place.anchor -= offset;
    return place;
}

std::vector<int> visit_days( const site &place, unsigned seed, int days )
{
    // Sparse, bounded opportunities. Late arrival only extends an existing prefix.
    static constexpr int dates[] = { 2, 14, 31, 66, 101, 145, 181, 271, 366, 550, 731, 1096, 1461, 1826 };
    std::vector<int> visits;
    if( place.kind == profile::none ) {
        return visits;
    }
    const unsigned chance = place.activity >= 0 ? place.activity :
                            place.kind == profile::grocery ? 80 : place.kind == profile::home ? 53 : 17;
    const unsigned key = site_key( place, seed );
    for( size_t i = 1; i < std::size( dates ) && dates[i - 1] <= days; ++i ) {
        const unsigned event = mix( key + i );
        const int day = dates[i - 1] + static_cast<int>( event % ( dates[i] - dates[i - 1] ) );
        if( day <= days && mix( event ) % 100 < chance ) {
            visits.push_back( day );
        }
    }
    return visits;
}

static bool existed( const item &it, int minute )
{
    const auto present = [minute]( const item &obj ) {
        const time_point born = obj.birthday();
        return born <= calendar::turn &&
               enabled_elapsed( calendar::start_of_cataclysm, born ) <= minute * 1_minutes;
    };
    const auto contents = it.all_items_ptr();
    return present( it ) && std::all_of( contents.begin(), contents.end(), [&]( const item *child ) {
        return present( *child );
    } );
}

static result execute( const site &place, const tripoint_abs_omt &pos, const footprint &parts,
                       unsigned seed, int days, std::vector<evacuation::visit> &waves, bool regional )
{
    result out;
    out.days = std::max( 0, days );
    if( place.kind == profile::none || std::find( parts.begin(), parts.end(), nullptr ) != parts.end() ) {
        return out;
    }
    const unsigned key = location_key( pos, mix( site_key( place, seed ) ) );
    std::vector<candidate> goods = inventory( parts, routes( parts ), key );
    out.eligible = goods.size();
    const int appeal = place.kind == profile::grocery ? 34 : place.kind == profile::home ? 23 : 14;
    // Independent visits at midnight and arrivals on the road share the same
    // physical inventory. Never rescan deleted items or replace missing stock.
    std::vector<std::pair<int, evacuation::visit *>> queue;
    for( int day : visit_days( place, seed, out.days ) ) {
        queue.emplace_back( day * 1440, nullptr );
    }
    for( auto &wave : waves ) {
        if( wave.status == "scheduled" ) {
            queue.emplace_back( wave.minute, &wave );
        }
    }
    std::stable_sort( queue.begin(), queue.end(), []( const auto &a, const auto &b ) {
        return a.first < b.first;
    } );
    for( const auto &[minute, wave] : queue ) {
        const int day = minute / 1440;
        const unsigned event = wave ? location_key( wave->origin, mix( key + minute ) ) : mix( key + day );
        const int limit = wave ? wave->limit : regional ? evacuation::share( place.terrain, "" ) : 8;
        if( !limit ) {
            continue;
        }
        const access paths = routes( parts, wave ? wave->side : -1 );
        const int before = out.removed;
        // Only use the original reachable stock. Never invent a route through
        // a damaged window or replace a missing stack with unrelated loot.
        for( candidate &entry : goods ) {
            if( wave && entry.object ) {
                int depth = paths.distance[entry.tile];
                if( depth < 0 && part( parts, entry.tile ).get_furn( local( entry.tile ) )->movecost < 0 ) {
                    neighbors( entry.tile, [&]( int j ) {
                        depth = std::max( depth, paths.distance[j] );
                    } );
                }
                if( depth < 0 || !existed( *entry.object, minute ) ) {
                    continue;
                }
            }
            const int chance = std::max( 4, appeal - entry.depth );
            if( !place.loot || !entry.object || static_cast<int>( mix( entry.key ^ event ) % 100 ) >= chance ) {
                continue;
            }
            submap &sm = part( parts, entry.tile );
            const auto p = local( entry.tile );
            auto &stack = sm.get_items( p );
            count_cargo( out, *entry.object );
            for( const item *child : entry.object->all_items_ptr() ) {
                count_cargo( out, *child );
            }
            sm.update_lum_rem( p, *entry.object );
            stack.erase( stack.get_iterator_from_pointer( entry.object ) );
            entry.object = nullptr;
            if( ++out.removed - before >= limit ) {
                break;
            }
        }
        int broken = 0;
        int opened = 0;
        int moved = 0;
        if( place.doors && !out.opened && !paths.doors.empty() && event % 100 < 28 ) {
            const int i = paths.doors[mix( event ) % paths.doors.size()];
            part( parts, i ).set_ter( local( i ), open_door.id() );
            opened = ++out.opened;
        }
        if( place.windows && !out.broken && !paths.windows.empty() && mix( event + 1 ) % 100 < 15 ) {
            const int i = paths.windows[mix( event + 2 ) % paths.windows.size()];
            part( parts, i ).set_ter( local( i ), frame.id() );
            broken = ++out.broken;
        }
        if( place.movement && !out.moved && mix( event + 3 ) % 100 < 22 && relocate( parts, paths, event ) ) {
            moved = ++out.moved;
        }
        if( wave ) {
            wave->removed = out.removed - before;
            wave->status = "applied";
        }
        out.visits.push_back( { day, out.removed - before, broken, opened, moved } );
    }
    return out;
}

result resolve( const site &place, const tripoint_abs_omt &pos, const footprint &parts,
                unsigned seed, int days )
{
    std::vector<evacuation::visit> waves;
    return execute( place, pos, parts, seed, days, waves, true );
}

void write_info( JsonOut &out, const tripoint_abs_omt &pos, const std::string &city )
{
    const auto count = []( const auto &index, const auto &key ) {
        const auto found = index.find( key );
        return found == index.end() ? 0 : found->second;
    };
    const auto found = archive.find( pos );
    out.member( "block_sites", count( block_counts, region::partition( pos.xy(), 8 ) ) );
    out.member( "sector_sites", count( region_counts, region::partition( pos.xy(), 32 ) ) );
    out.member( "city_sites", count( city_counts, city ) );
    if( found != archive.end() ) {
        const record &row = found->second;
        out.member( "building_sites", count( building_counts, row.place.anchor ) );
        out.member( "status", row.status );
        out.member( "days", row.outcome.days );
        out.member( "visits", row.outcome.visits.size() );
        out.member( "removed", row.outcome.removed );
        out.member( "eligible", row.outcome.eligible );
        out.member( "through", row.through );
        out.member( "legacy", !row.regional );
        evacuation::write_info( out, row.waves );
    }
}

void remember( const tripoint_abs_omt &pos )
{
    if( pos.z() != 0 || archive.count( pos ) ) {
        return;
    }
    record row;
    const region::location loc = region::inspect( pos );
    if( !loc.type.attributes.anomaly.empty() || !loc.extra.empty() || anomaly::target( loc ) ) {
        anomaly::observe( loc, lookup( pos ) );
        if( anomaly::protected_core( pos ) ) {
            return;
        }
    }
    row.place = region::site_for( loc );
    row.regional = true;
    row.profile_id = loc.type.attributes.id;
    row.source = loc.type.source;
    row.city = loc.city_key;
    row.policy = policy_key( loc, row.place );
    if( row.place.kind == profile::none ) {
        if( !starts.count( pos ) && wild::candidate( loc ) ) {
            wild::remember( loc, signature( lookup( pos ) ) );
        }
        return;
    }
    row.generated = to_turn<int>( calendar::turn );
    row.baseline = signature( lookup( pos ) );
    if( !row.baseline.empty() ) {
        index_site( pos, row );
        archive.emplace( pos, std::move( row ) );
    }
}

bool is_start( const tripoint_abs_omt &pos )
{
    return starts.count( pos ) != 0;
}

void protect_start( const tripoint_abs_omt &pos )
{
    const tripoint_abs_omt surface( pos.xy(), 0 );
    const auto loc = region::inspect( surface );
    starts.insert( loc.anchor );
    wild::cancel( surface );
    auto found = archive.find( surface );
    if( found != archive.end() && found->second.status == "pending" ) {
        found->second.status = "start";
        found->second.through = to_turn<int>( calendar::turn );
        found->second.baseline.clear();
    }
}


static void describe( JsonOut &out, const tripoint_abs_omt &pos, const record &row )
{
    out.member( "pos", pos );
    out.member( "anchor", row.place.anchor );
    out.member( "terrain", row.place.terrain );
    out.member( "generated", row.generated );
    out.member( "through", row.through );
    out.member( "status", row.status );
    out.member( "days", row.outcome.days );
    out.member( "eligible", row.outcome.eligible );
    out.member( "removed", row.outcome.removed );
    out.member( "broken", row.outcome.broken );
    out.member( "opened", row.outcome.opened );
    out.member( "moved", row.outcome.moved );
}

void arrive( const tripoint_abs_omt &pos )
{
    if( anomaly::protected_core( pos ) ) {
        wild::cancel( pos );
        return;
    }
    if( wild::pending( pos ) ) {
        const overmap *map = overmap_buffer.get_existing( project_to<coords::om>( pos.xy() ) );
        if( !map || starts.count( pos ) ||
            std::any_of( map->get_npcs().begin(), map->get_npcs().end(), [&]( const auto &who ) {
            return who && who->pos_abs_omt().xy() == pos.xy();
        } ) ) {
            wild::cancel( pos );
        } else {
            const auto parts = lookup( pos );
            wild::arrive( region::inspect( pos ), parts, signature( parts ), g->get_seed() );
        }
        return;
    }
    auto found = archive.find( pos );
    if( found == archive.end() || found->second.status != "pending" ) {
        return;
    }
    record &row = found->second;
    const region::location loc = region::inspect( pos );
    const site now = region::site_for( loc );
    const int days = to_days<int>( enabled_elapsed( calendar::start_of_cataclysm, calendar::turn ) );
    row.outcome.days = days;
    overmap *om = overmap_buffer.get_existing( project_to<coords::om>( pos.xy() ) );
    if( !get_option<bool>( "OFFSCREEN_SIMULATION" ) ) {
        row.status = "disabled";
    } else if( starts.count( row.place.anchor ) ) {
        row.status = "start";
    } else if( now.kind == profile::none || now.kind != row.place.kind ||
               now.anchor != row.place.anchor || ( !row.profile_id.empty() &&
                       ( row.profile_id != loc.type.attributes.id || row.source != loc.type.source ||
                         row.policy != policy_key( loc, now ) ) ) ) {
        row.status = "protected";
    } else if( !om || now.terrain != row.place.terrain || now.rotation != row.place.rotation ||
               row.baseline.empty() || row.generated > to_turn<int>( calendar::turn ) ) {
        row.status = "unknown";
    } else if( std::any_of( om->get_npcs().begin(), om->get_npcs().end(), [&]( const auto &who ) {
        return who && who->pos_abs_omt().xy() == pos.xy();
    } ) ) {
        row.status = "occupied";
    } else {
        const footprint parts = lookup( pos );
        if( signature( parts ) != row.baseline ) {
            row.status = "changed";
        } else {
            row.status = "applied";
            if( row.regional && get_option<bool>( "OFFSCREEN_EVACUATION" ) ) {
                const auto elapsed = enabled_elapsed( calendar::start_of_cataclysm, calendar::turn );
                row.waves = evacuation::arrivals( pos, g->get_seed(), to_minutes<int>( elapsed ) );
            }
            row.outcome = execute( row.profile_id.empty() ? row.place : now, pos, parts,
                                   g->get_seed(), days, row.waves, row.regional );
        }
    }
    row.through = to_turn<int>( calendar::turn );
    row.baseline.clear();
    if( automation::telemetry::recording() ) {
        const std::string name = row.place.kind == profile::grocery ? "超市" :
                                 row.place.kind == profile::home ? "住宅" : "仓库";
        const result &r = row.outcome;
        const std::string info = row.status == "applied" ?
                                 "来访 " + std::to_string( r.visits.size() ) + " 次，带走 " +
                                 std::to_string( r.removed ) + "/" + std::to_string( r.eligible ) +
                                 " 堆，破窗 " + std::to_string( r.broken ) + "，开门 " +
                                 std::to_string( r.opened ) + "，丧尸移位 " + std::to_string( r.moved ) :
                                 "保留原状（" + row.status + "）";
        automation::telemetry::emit( "history", name + pos.to_string() + "，累计 " +
        std::to_string( days ) + " 天，" + info, [&]( JsonOut &out ) {
            describe( out, pos, row );
            out.member( "visits", r.visits.size() );
            out.member( "events", r.visits );
            out.member( "cargo", r.cargo );
            evacuation::write_info( out, row.waves );
        } );
    }
}

void clear()
{
    archive.clear();
    evacuation::clear();
    wild::clear();
    anomaly::clear();
    starts.clear();
    block_counts.clear();
    region_counts.clear();
    city_counts.clear();
    building_counts.clear();
}

void save( JsonOut &out )
{
    out.start_object();
    out.member( "version", storage_version );
    out.member( "starts", starts );
    evacuation::save( out );
    wild::save( out );
    anomaly::save( out );
    out.member( "sites" );
    out.start_array();
    for( const auto &entry : archive ) {
        const record &row = entry.second;
        out.start_object();
        describe( out, entry.first, row );
        if( !row.profile_id.empty() ) {
            out.member( "profile", row.profile_id );
            out.member( "source", row.source );
            out.member( "city", row.city );
            out.member( "policy", row.policy );
        }
        if( row.regional ) {
            out.member( "evacuations" );
            out.start_array();
            for( const auto &v : row.waves ) {
                out.start_array();
                out.write( v.origin );
                out.write( v.minute );
                out.write( v.limit );
                out.write( v.removed );
                out.write( v.status );
                out.end_array();
            }
            out.end_array();
        }
        out.member( "kind", static_cast<int>( row.place.kind ) );
        out.member( "rotation", row.place.rotation );
        out.member( "baseline", row.baseline );
        out.member( "visits", row.outcome.visits );
        out.member( "cargo", row.outcome.cargo );
        out.end_object();
    }
    out.end_array();
    out.end_object();
}

void load( const JsonObject &obj )
{
    clear();
    const int format = obj.get_int( "version", 0 );
    if( format < 1 || format > storage_version ) {
        obj.allow_omitted_members();
        return;
    }
    if( format >= 5 ) {
        anomaly::load( obj );
    }
    if( format >= 4 ) {
        wild::load( obj );
    }
    if( format >= 3 ) {
        evacuation::load( obj );
    }
    if( format >= 2 ) {
        obj.read( "starts", starts );
    }
    for( JsonObject data : obj.get_array( "sites" ) ) {
        record row;
        tripoint_abs_omt pos;
        data.read( "pos", pos );
        if( format >= 2 && data.has_string( "profile" ) ) {
            data.read( "profile", row.profile_id );
            data.read( "source", row.source );
            data.read( "city", row.city );
            data.read( "policy", row.policy );
        }
        if( format >= 3 && data.has_array( "evacuations" ) ) {
            row.regional = true;
            for( JsonArray a : data.get_array( "evacuations" ) ) {
                evacuation::visit v;
                a.read( 0, v.origin );
                a.read( 1, v.minute );
                a.read( 2, v.limit );
                a.read( 3, v.removed );
                a.read( 4, v.status );
                row.waves.push_back( std::move( v ) );
            }
        }
        data.read( "anchor", row.place.anchor );
        data.read( "terrain", row.place.terrain );
        row.place.kind = static_cast<profile>( data.get_int( "kind" ) );
        data.read( "rotation", row.place.rotation );
        data.read( "generated", row.generated );
        data.read( "through", row.through );
        data.read( "status", row.status );
        data.read( "baseline", row.baseline );
        data.read( "days", row.outcome.days );
        data.read( "eligible", row.outcome.eligible );
        data.read( "removed", row.outcome.removed );
        data.read( "broken", row.outcome.broken );
        data.read( "opened", row.outcome.opened );
        data.read( "moved", row.outcome.moved );
        data.read( "visits", row.outcome.visits );
        data.read( "cargo", row.outcome.cargo );
        const site verified = identify( pos, row.place.terrain, row.place.rotation );
        const bool valid_kind = row.place.kind >= profile::grocery && row.place.kind <= profile::warehouse;
        if( !archive.count( pos ) && pos.z() == 0 && valid_kind &&
            ( !row.profile_id.empty() || verified.kind == row.place.kind ) &&
            verified.anchor == row.place.anchor && ( row.status != "pending" || row.through == -1 ) ) {
            index_site( pos, row );
            archive.emplace( pos, std::move( row ) );
        }
    }
}
} // namespace offscreen::history
