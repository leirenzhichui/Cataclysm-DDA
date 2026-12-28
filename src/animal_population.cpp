#include "animal_population.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <queue>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "animal_habitat.h"
#include "animal_needs.h"
#include "automation_ecology.h"
#include "automation_telemetry.h"
#include "avatar.h"
#include "creature_tracker.h"
#include "game.h"
#include "json.h"
#include "line.h"
#include "map.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "mongroup.h"
#include "monster.h"
#include "mtype.h"
#include "npc.h"
#include "offscreen_events.h"
#include "options.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "point.h"
#include "submap.h"
#include "type_id.h"

namespace animal_population
{
namespace
{
using cell = tripoint_abs_sm;
using tile = tripoint_abs_ms;
constexpr int day = 86400;
constexpr int period = 14 * day;
struct site {
    int empty = -1;
    int checked = -1;
    int sent = -1;
    bool former = false;
};
std::map<cell, site> sites;
std::set<cell> arrivals;
unsigned salt = 0;
int local_day = -1;
int remote_day = -1;

bool enabled()
{
    return get_option<bool>( "OFFSCREEN_ANIMAL_NEEDS" ) &&
           get_option<bool>( "OFFSCREEN_SIMULATION" );
}

// One reproducible draw per place, period and purpose. Repeated visits
// and a reload in the middle of a period do not grant another roll.
unsigned draw( const cell &key, int epoch, unsigned stream )
{
    uint32_t v = salt ^ ( static_cast<uint32_t>( key.x() ) * 73856093U ) ^
                 ( static_cast<uint32_t>( key.y() ) * 19349663U ) ^
                 ( static_cast<uint32_t>( epoch ) * 83492791U ) ^ ( stream * 2654435761U );
    v ^= v >> 16;
    v *= 0x7feb352dU;
    v ^= v >> 15;
    v *= 0x846ca68bU;
    return v ^ ( v >> 16 );
}

struct patch {
    submap *ground = nullptr;
    overmap *om = nullptr;
    tripoint_om_sm key;
    std::vector<monster *> animals;
    bool unsafe = false;
};
using landscape = std::map<cell, patch>;

bool donor( monster &mon )
{
    const auto state = animal_needs::inspect( mon );
    return animal_needs::free_wildlife( mon ) && mon.type->age_grow <= 0 &&
           !mon.movement_impaired() && !mon.in_sleep_state() && !mon.is_dead() &&
           mon.get_hp() * 2 >= mon.get_hp_max() && state.fullness >= 50 && state.reserve >= 75 &&
           !animal_needs::juvenile( mon );
}

int distance( const cell &a, const cell &b )
{
    return std::abs( a.x() - b.x() ) + std::abs( a.y() - b.y() );
}

bool unblocked( const landscape &land, const std::set<tile> &occupied, const tile &at )
{
    const auto it = land.find( project_to<coords::sm>( at ) );
    return it != land.end() && !it->second.unsafe && !occupied.count( at ) &&
           animal_habitat::natural_step( at, *it->second.ground );
}

// This is an elapsed-time transfer. Validate a real route through known
// ground; never let a submap boundary, closed pen or missing map be a shortcut.
bool reachable( const landscape &land, const std::set<tile> &occupied,
                const tile &start, const tile &finish )
{
    std::queue<std::pair<tile, int>> open;
    std::set<tile> seen{ start };
    open.emplace( start, 0 );
    while( !open.empty() ) {
        const auto [p, steps] = open.front();
        open.pop();
        for( const point &d : { point::east, point::west, point::north, point::south } ) {
            const tile next = p + d;
            if( steps + 1 + std::abs( next.x() - finish.x() ) +
                std::abs( next.y() - finish.y() ) > 48 ||
                !seen.insert( next ).second || !unblocked( land, occupied, next ) ) {
                continue;
            }
            if( next == finish ) {
                return true;
            }
            open.emplace( next, steps + 1 );
        }
    }
    return false;
}

void report( monster &mon, const std::string &effect, const tile &from, bool remote )
{
    const std::string id = offscreen::identity( mon );
    if( remote && effect != "animal_restock" ) {
        automation::ecology::moved( mon, from );
    }
    automation::ecology::event( mon, effect );
    mon.set_value( "__eco_origin", effect );
    if( automation::telemetry::recording() ) {
        const bool fresh = effect == "animal_restock";
        const std::string title = fresh ? "随机补充" : effect == "animal_spread" ? "自然扩散" : "区域迁入";
        automation::telemetry::emit( "linked", title + " · " + mon.get_name() + " " +
                                     ( fresh ? "" : from.to_string() + " → " ) + mon.pos_abs().to_string(),
        [&]( JsonOut &out ) {
            out.member( "effect", effect );
            out.member( "actor", id );
            out.member( "from", from );
            out.member( "to", mon.pos_abs() );
            out.member( "species", mon.type->id.str() );
            out.member( "remote", remote );
            out.member( "occurred", to_turn<int>( calendar::turn ) );
        } );
    }
}

bool transfer( monster &mon, patch &source, patch &dest, const tile &pos )
{
    if( !dest.om ) {
        if( !mon.will_move_to( get_map().get_bub( pos ) ) ) {
            return false;
        }
        mon.setpos( pos );
    } else {
        auto &bucket = source.om->monster_map;
        const auto range = bucket.equal_range( source.key );
        const auto it = std::find_if( range.first, range.second, [&]( const auto &entry ) {
            return &entry.second == &mon;
        } );
        if( it == range.second ) {
            return false;
        }
        auto node = bucket.extract( it );
        node.key() = dest.key;
        node.mapped().spawn( pos );
        dest.om->monster_map.insert( std::move( node ) );
        if( !get_map().inbounds( pos ) ) {
            overmap_buffer.track_offscreen( project_to<coords::sm>( pos ) );
        }
    }
    mon.unset_dest();
    return true;
}

monster *create( patch &dest, const tile &pos, unsigned choice )
{
    const mtype_id id( choice % 3 ? "mon_wild_rabbit" : "mon_squirrel" );
    if( !id.is_valid() || MonsterGroupManager::monster_is_blacklisted( id ) ) {
        return nullptr;
    }
    if( !dest.om ) {
        monster *mon = g->place_critter_at( id, get_map().get_bub( pos ) );
        if( mon ) {
            animal_needs::arrive( *mon );
        }
        return mon;
    }
    monster &mon = dest.om->monster_map.emplace( dest.key, monster( id ) )->second;
    mon.spawn( pos );
    if( !get_map().inbounds( pos ) ) {
        overmap_buffer.track_offscreen( project_to<coords::sm>( pos ) );
    }
    return &mon;
}

bool chance( const cell &key, int first, int last, int since, int delay, int base,
             unsigned stream )
{
    for( int n = std::max( first, last - 25 ); n <= last; ++n ) {
        const int at = since + n * period;
        if( at - since < delay ) {
            continue;
        }
        const auto season = season_of_year( time_point( at ) );
        const int odds = season == WINTER ? base / 4 : season == AUTUMN ? base / 2 : base;
        if( static_cast<int>( draw( key, at / day, stream ) % 100 ) < odds ) {
            return true;
        }
    }
    return false;
}

void settle( landscape &land, std::set<tile> &occupied, bool remote )
{
    const int now = to_turn<int>( calendar::turn );
    if( !salt ) {
        salt = g->get_seed() | 1U;
    }
    std::vector<cell> targets;
    std::map<cell, std::map<mtype_id, std::vector<monster *>>> sources;
    for( auto &[key, p] : land ) {
        if( !p.animals.empty() ) {
            site &s = sites[key];
            if( s.empty >= 0 || s.checked < 0 ) {
                s.empty = -1;
                s.checked = now;
            }
            s.former = true;
            if( !p.unsafe && now - s.checked >= period && ( s.sent < 0 || now - s.sent >= 90 * day ) ) {
                for( monster *mon : p.animals ) {
                    if( donor( *mon ) && animal_habitat::suitable_site( mon->pos_abs(), *p.ground ) ) {
                        sources[key][mon->type->id].push_back( mon );
                    }
                }
            }
        }
    }
    for( auto &[key, p] : land ) {
        if( !p.animals.empty() || p.unsafe ) {
            continue;
        }
        const bool neighbor = std::any_of( sources.begin(), sources.end(), [&]( const auto &entry ) {
            return distance( key, entry.first ) == 1 && std::any_of( entry.second.begin(),
            entry.second.end(), []( const auto &group ) {
                return group.second.size() >= 3;
            } );
        } );
        if( !neighbor && !sites.count( key ) && draw( key, 0, 1 ) % 64 ) {
            continue;
        }
        site &s = sites[key];
        if( s.empty < 0 ) {
            s.empty = now;
            s.checked = now;
        }
        if( neighbor || now - s.checked >= period ) {
            targets.push_back( key );
        }
    }
    std::stable_sort( targets.begin(), targets.end(), []( const cell &a, const cell &b ) {
        return sites.at( a ).former > sites.at( b ).former;
    } );
    for( const cell &key : targets ) {
        site &s = sites.at( key );
        const int first = ( s.checked - s.empty ) / period + 1;
        const int last = ( now - s.empty ) / period;
        if( last < first && s.former ) {
            continue;
        }
        s.checked = s.empty + last * period;
        patch &dest = land.at( key );
        const int food = animal_habitat::food_score( key, calendar::turn, false );
        if( food < 28 ) {
            continue;
        }
        const tile origin = project_to<coords::ms>( key );
        std::optional<tile> target;
        for( int i = 0; i < 36; ++i ) {
            const unsigned index = ( draw( key, last, 2 ) + i * 37 ) % ( SEEX * SEEY );
            const tile pos = origin + point( index % SEEX, index / SEEX );
            if( unblocked( land, occupied, pos ) && animal_habitat::suitable_site( pos, *dest.ground ) &&
                rl_dist( pos, get_avatar().pos_abs() ) >= 5 ) {
                target = pos;
                break;
            }
        }
        if( !target ) {
            continue;
        }
        monster *selected = nullptr;
        int best = 0;
        bool spread = false;
        for( auto &[from, groups] : sources ) {
            const int dist = distance( key, from );
            const int sent = sites.at( from ).sent;
            if( dist > 3 || ( sent >= 0 && now - sent < 90 * day ) ) {
                continue;
            }
            for( auto &[id, group] : groups ) {
                // Do not export the last potential mate of a slow-breeding pack.
                const bool pair = id.str() == "mon_wolf" || id.str() == "mon_deer";
                if( group.size() < ( pair ? 3U : 2U ) ) {
                    continue;
                }
                const bool adjacent = dist == 1 && group.size() >= 3;
                const int score = ( adjacent ? 100 : 0 ) + static_cast<int>( group.size() ) * 5 - dist;
                if( score <= best || ( !adjacent && !chance( key, first, last, s.empty, 28 * day,
                        std::min( 75, food / 2 ) / dist, 3 ) ) ) {
                    continue;
                }
                std::sort( group.begin(), group.end(), []( const monster *a, const monster *b ) {
                    return a->pos_abs() < b->pos_abs();
                } );
                for( monster *mon : group ) {
                    if( animal_needs::inspect( *mon ).kind == animal_needs::diet::carnivore &&
                        animal_habitat::food_score( key, calendar::turn, true ) < 28 ) {
                        continue;
                    }
                    if( reachable( land, occupied, mon->pos_abs(), *target ) ) {
                        selected = mon;
                        spread = adjacent;
                        best = score;
                        break;
                    }
                }
            }
        }
        if( selected ) {
            const tile from = selected->pos_abs();
            const cell source = selected->pos_abs_sm();
            offscreen::identity( *selected );
            if( !transfer( *selected, land.at( source ), dest, *target ) ) {
                continue;
            }
            sites.at( source ).sent = now;
            occupied.erase( from );
            report( *selected, spread ? "animal_spread" : "animal_arrival", from, remote );
        } else {
            if( !chance( key, first, last, s.empty, 90 * day, std::min( 12, food / 10 ), 4 ) ||
                rl_dist( *target, get_avatar().pos_abs() ) < 12 ||
                ( !remote && get_avatar().sees( get_map(), get_map().get_bub( *target ) ) ) ) {
                continue;
            }
            selected = create( dest, *target, draw( key, last, 5 ) );
            if( !selected ) {
                continue;
            }
            report( *selected, "animal_restock", *target, remote );
        }
        occupied.insert( *target );
        s.empty = -1;
        s.checked = now;
        s.former = true;
    }
}

void add( patch &p, monster &mon, std::set<tile> &occupied )
{
    occupied.insert( mon.pos_abs() );
    if( mon.is_dead() ) {
        return;
    }
    if( animal_needs::free_wildlife( mon ) ) {
        p.animals.push_back( &mon );
    } else {
        p.unsafe = true;
    }
}
} // namespace

void clear()
{
    sites.clear();
    arrivals.clear();
    salt = 0;
    local_day = remote_day = -1;
}

void observe( const monster &mon )
{
    if( mon.posz() == 0 && enabled() && animal_needs::free_wildlife( mon ) ) {
        site &s = sites[mon.pos_abs_sm()];
        if( s.empty >= 0 || s.checked < 0 ) {
            s.checked = to_turn<int>( calendar::turn );
            s.empty = -1;
        }
        s.former = true;
    }
}

void loss( const monster &mon, time_point when )
{
    if( mon.posz() == 0 && enabled() && animal_needs::free_wildlife( mon ) ) {
        const int at = to_turn<int>( when );
        site &s = sites[mon.pos_abs_sm()];
        if( at >= s.checked ) {
            s.empty = s.checked = at;
            s.former = true;
        }
    }
}

void tick( map &here )
{
    const int today = to_turn<int>( calendar::turn ) / day;
    if( local_day == today || !enabled() ) {
        return;
    }
    local_day = today;
    landscape land;
    std::set<tile> occupied{ get_avatar().pos_abs() };
    for( int x = 0; x < MAPSIZE; ++x ) {
        for( int y = 0; y < MAPSIZE; ++y ) {
            const cell key( here.get_abs_sub().xy() + point( x, y ), 0 );
            if( here.inbounds( project_to<coords::ms>( key ) ) ) {
                if( submap *sm = MAPBUFFER.lookup_submap( key ) ) {
                    land[key].ground = sm;
                }
            }
        }
    }
    for( monster &mon : g->all_monsters() ) {
        auto it = land.find( mon.pos_abs_sm() );
        if( it != land.end() ) {
            add( it->second, mon, occupied );
        }
    }
    for( const npc &who : g->all_npcs() ) {
        occupied.insert( who.pos_abs() );
    }
    settle( land, occupied, false );
}

void resumed( const cell &key )
{
    if( key.z() == 0 ) {
        arrivals.insert( key );
    }
}

void regional( const std::set<cell> &keys )
{
    if( keys.empty() || !enabled() ) {
        return;
    }
    landscape land;
    std::set<tile> occupied{ get_avatar().pos_abs() };
    std::set<overmap *> maps;
    for( const cell &key : keys ) {
        point_abs_om region;
        tripoint_om_sm local;
        std::tie( region, local ) = project_remain<coords::om>( key );
        overmap *om = overmap_buffer.get_existing( region );
        if( !om || key.z() != 0 ) {
            continue;
        }
        const auto clock = om->offscreen_updates.find( local );
        if( clock != om->offscreen_updates.end() && clock->second != calendar::turn ) {
            continue;
        }
        submap *sm = MAPBUFFER.lookup_submap( key );
        if( !sm || !sm->spawns.empty() ) {
            continue;
        }
        patch &p = land[key];
        p.ground = sm;
        p.om = om;
        p.key = local;
        maps.insert( om );
        const auto range = om->monster_map.equal_range( local );
        for( auto it = range.first; it != range.second; ++it ) {
            add( p, it->second, occupied );
        }
    }
    for( const overmap *om : maps ) {
        for( const auto &person : om->get_npcs() ) {
            if( person ) {
                occupied.insert( person->pos_abs() );
            }
        }
    }
    for( const monster &mon : g->all_monsters() ) {
        const auto it = land.find( mon.pos_abs_sm() );
        if( it != land.end() ) {
            it->second.unsafe = true;
        }
    }
    settle( land, occupied, true );
}

void revisit()
{
    // All returning submaps have finished their own overdue combat and meals.
    // Resolve the region once, before any monster bucket is handed to the AI.
    regional( arrivals );
    arrivals.clear();
}

void background( const tile &player )
{
    const int today = to_turn<int>( calendar::turn ) / day;
    if( remote_day == today || !enabled() ) {
        return;
    }
    remote_day = today;
    const cell center = project_to<coords::sm>( player );
    std::set<cell> keys;
    for( const auto &[key, s] : sites ) {
        if( distance( key, center ) > 48 || get_map().inbounds( project_to<coords::ms>( key ) ) ||
            to_turn<int>( calendar::turn ) - s.checked < period ) {
            continue;
        }
        for( int x = -3; x <= 3; ++x ) {
            for( int y = -3; y <= 3; ++y ) {
                const cell next = key + point( x, y );
                if( distance( key, next ) <= 3 && !get_map().inbounds( project_to<coords::ms>( next ) ) ) {
                    keys.insert( next );
                }
            }
        }
    }
    regional( keys );
}

void save( JsonOut &out )
{
    out.member( "wildlife_seed", salt );
    out.member( "wildlife_sites" );
    out.start_array();
    for( const auto &[key, s] : sites ) {
        out.start_array();
        out.write( key );
        out.write( s.empty );
        out.write( s.checked );
        out.write( s.sent );
        out.write( s.former );
        out.end_array();
    }
    out.end_array();
}

void load( const JsonObject &obj )
{
    obj.read( "wildlife_seed", salt );
    for( JsonArray row : obj.get_array( "wildlife_sites" ) ) {
        cell key;
        row.read( 0, key );
        bool former = false;
        row.read( 4, former );
        sites[key] = { row.get_int( 1 ), row.get_int( 2 ), row.get_int( 3 ), former };
    }
}
} // namespace animal_population
