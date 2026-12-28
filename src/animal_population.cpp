#include "animal_population.h"
#include "animal_region.h"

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
#include "simulation_performance.h"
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
    int stocked = -1;
    int through = -1;
    bool refuge = false;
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

void report( monster &mon, const std::string &effect, const tile &from, bool remote, int now )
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
            out.member( "occurred", now );
        } );
    }
}

bool transfer( monster &mon, patch &source, patch &dest, const tile &pos, time_point when )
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
        if( when < calendar::turn ) {
            dest.om->offscreen_updates.emplace( dest.key, when );
        } else if( !get_map().inbounds( pos ) ) {
            overmap_buffer.track_offscreen( project_to<coords::sm>( pos ) );
        }
    }
    mon.unset_dest();
    return true;
}

monster *create( patch &dest, const tile &pos, unsigned choice, time_point when )
{
    const mtype_id id( choice % 3 ? "mon_wild_rabbit" : "mon_squirrel" );
    if( !id.is_valid() || MonsterGroupManager::monster_is_blacklisted( id ) ) {
        return nullptr;
    }
    if( !dest.om ) {
        monster *mon = g->place_critter_at( id, get_map().get_bub( pos ) );
        if( mon ) {
            mon->set_value( "__animal_local", to_turn<int>( when ) );
        }
        return mon;
    }
    monster &mon = dest.om->monster_map.emplace( dest.key, monster( id ) )->second;
    mon.spawn( pos );
    if( when < calendar::turn ) {
        dest.om->offscreen_updates.emplace( dest.key, when );
    } else if( !get_map().inbounds( pos ) ) {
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

bool slow_breeder( const mtype_id &id )
{
    return id.str() == "mon_deer" || id.str() == "mon_wolf";
}

void settle( landscape &land, std::set<tile> &occupied, bool remote, time_point when )
{
    // Transfers change occupancy, not the ground or biome. Keep checking
    // occupants for each candidate, but share terrain across this pass.
    const animal_habitat::scoped_survey survey( true );
    const int now = to_turn<int>( when );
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
            if( !p.unsafe && s.through < now && now - s.checked >= period &&
                ( s.sent < 0 || now - s.sent >= 90 * day ) ) {
                for( monster *mon : p.animals ) {
                    if( donor( *mon ) && animal_habitat::suitable_site( mon->pos_abs(), *p.ground ) ) {
                        sources[key][mon->type->id].push_back( mon );
                    }
                }
            }
        }
    }
    // Keep established pairs intact. Two solitary adults can also reunite.
    for( auto &[key, groups] : sources ) {
        patch &dest = land.at( key );
        for( auto &[id, singles] : groups ) {
            if( !slow_breeder( id ) || singles.size() != 1 || dest.animals.size() != 1 ||
                sites.at( key ).sent == now ||
                now - sites.at( key ).checked < 90 * day ||
                animal_habitat::food_score( key, when, id.str() == "mon_wolf" ) < 56 ) {
                continue;
            }
            for( auto &[from, stock] : sources ) {
                const auto it = stock.find( id );
                const bool solitary = land.at( from ).animals.size() == 1 &&
                                      now - sites.at( from ).checked >= 90 * day;
                if( from == key || distance( from, key ) > 3 || it == stock.end() ||
                    ( !solitary && it->second.size() < 3 ) || sites.at( from ).sent == now ) {
                    continue;
                }
                monster &mate = *it->second.back();
                const tile old = mate.pos_abs();
                for( const point &d : { point::east, point::west, point::north, point::south } ) {
                    const tile pos = singles.front()->pos_abs() + d;
                    if( project_to<coords::sm>( pos ) != key || !unblocked( land, occupied, pos ) ||
                        rl_dist( pos, get_avatar().pos_abs() ) < 5 ||
                        !reachable( land, occupied, old, pos ) ||
                        !transfer( mate, land.at( from ), dest, pos, when ) ) {
                        continue;
                    }
                    occupied.erase( old );
                    occupied.insert( pos );
                    sites.at( from ).sent = now;
                    if( solitary ) {
                        sites.at( from ).empty = sites.at( from ).checked = now;
                    }
                    sites.at( key ).sent = now;
                    report( mate, "animal_arrival", old, remote, now );
                    break;
                }
                if( sites.at( key ).sent == now ) {
                    break;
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
                return group.second.size() >= 3 && !slow_breeder( group.first );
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
        if( s.through >= now || ( last < first && ( s.former || s.through >= s.empty ) ) ) {
            continue;
        }
        s.checked = s.empty + last * period;
        patch &dest = land.at( key );
        const int food = animal_habitat::food_score( key, when, false );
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
                if( slow_breeder( id ) || group.size() < 2 ) {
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
                        animal_habitat::food_score( key, when, true ) < 28 ) {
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
            if( !transfer( *selected, land.at( source ), dest, *target, when ) ) {
                continue;
            }
            sites.at( source ).sent = now;
            occupied.erase( from );
            report( *selected, spread ? "animal_spread" : "animal_arrival", from, remote, now );
        } else {
            // A dispersal route must not create a new permanent immigration
            // source at every stop. Keep original refuges and sparse wild sites.
            if( !s.refuge && draw( key, 0, 1 ) % 64 ) {
                continue;
            }
            // A returning player cannot refresh the same refuge repeatedly.
            const int eligible = s.stocked < 0 ? first :
                                 std::max( first, ( s.stocked - s.empty + 4 * 364 * day + period - 1 ) / period );
            if( !chance( key, eligible, last, s.empty, 90 * day, std::min( 12, food / 10 ), 4 ) ||
                rl_dist( *target, get_avatar().pos_abs() ) < 12 ||
                ( !remote && get_avatar().sees( get_map(), get_map().get_bub( *target ) ) ) ) {
                continue;
            }
            selected = create( dest, *target, draw( key, last, 5 ), when );
            if( !selected ) {
                continue;
            }
            s.stocked = now;
            report( *selected, "animal_restock", *target, remote, now );
        }
        occupied.insert( *target );
        s.empty = -1;
        s.checked = now;
        s.former = true;
    }
    for( const auto &entry : land ) {
        const auto it = sites.find( entry.first );
        if( it != sites.end() ) {
            it->second.through = now;
        }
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
    animal_region::clear();
    sites.clear();
    arrivals.clear();
    salt = 0;
    local_day = remote_day = -1;
}

void observe( const monster &mon )
{
    if( mon.posz() == 0 && enabled() && animal_needs::free_wildlife( mon ) ) {
        site &s = sites[mon.pos_abs_sm()];
        if( !mon.maybe_get_value( "__eco_origin" ) && !mon.maybe_get_value( "__eco_parent" ) ) {
            s.refuge = true;
        }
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
        if( !mon.maybe_get_value( "__eco_origin" ) && !mon.maybe_get_value( "__eco_parent" ) ) {
            s.refuge = true;
        }
        if( at >= s.checked ) {
            s.empty = s.checked = at;
            s.former = true;
        }
    }
}

void tick( map &here )
{
    const simulation_performance::scope timing( simulation_performance::phase::animal );
    const int today = to_turn<int>( calendar::turn ) / day;
    if( local_day == today || !enabled() ) {
        return;
    }
    local_day = today;
    tick_at( here, calendar::turn );
}

void tick_at( map &here, time_point when )
{
    if( !enabled() ) {
        return;
    }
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
    settle( land, occupied, false, when );
}

void projected( const cell &key, bool present )
{
    site &s = sites[key];
    s.through = s.checked = to_turn<int>( calendar::turn );
    s.empty = present ? -1 : s.checked;
    s.former = true;
}

void resumed( const cell &key )
{
    if( key.z() == 0 ) {
        arrivals.insert( key );
    }
}

static void regional_at( const std::set<cell> &keys, time_point when )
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
        if( !om || key.z() != 0 || animal_region::active( key ) ) {
            continue;
        }
        const auto clock = om->offscreen_updates.find( local );
        if( clock != om->offscreen_updates.end() && clock->second != when ) {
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
    settle( land, occupied, true, when );
}

void regional( const std::set<cell> &keys )
{
    regional_at( keys, calendar::turn );
}

std::vector<time_point> checkpoints( time_point first )
{
    std::vector<time_point> result;
    const int64_t year = 4LL * to_turns<int>( calendar::season_length() );
    if( year > 0 && first < calendar::turn ) {
        for( int64_t t = ( to_turn<int>( first ) / year + 1 ) * year;
             t < to_turn<int>( calendar::turn ); t += year ) {
            result.emplace_back( static_cast<int>( t ) );
        }
    }
    return result;
}

void catch_up( const cell &origin, int width, point_rel_sm shift )
{
    const simulation_performance::scope timing( simulation_performance::phase::animal );
    if( sites.empty() || !enabled() ) {
        return;
    }
    std::map<cell, time_point> pending;
    std::vector<cell> candidates;
    time_point first = calendar::turn;
    for( int x = 0; x < width; ++x ) {
        for( int y = 0; y < width; ++y ) {
            if( shift != point_rel_sm::zero && x + shift.x() >= 0 && x + shift.x() < width &&
                y + shift.y() >= 0 && y + shift.y() < width ) {
                continue;
            }
            const cell key( origin.xy() + point( x, y ), 0 );
            if( animal_region::active( key ) ) {
                continue;
            }
            const auto it = sites.find( key );
            if( it == sites.end() ) {
                candidates.push_back( key );
                continue;
            }
            const site &s = it->second;
            const int last = std::max( s.through, s.checked );
            if( last < 0 || last >= to_turn<int>( calendar::turn ) ) {
                continue;
            }
            point_abs_om region;
            tripoint_om_sm local;
            std::tie( region, local ) = project_remain<coords::om>( key );
            const overmap *om = overmap_buffer.get_existing( region );
            if( !om ) {
                continue;
            }
            const auto clock = om->offscreen_updates.find( local );
            // Live occupants without an offscreen clock may belong to a
            // save being loaded. Never replay their time under local AI.
            if( clock == om->offscreen_updates.end() && s.empty < 0 ) {
                continue;
            }
            const time_point start = clock == om->offscreen_updates.end() ? time_point( last ) :
                                     std::max( time_point( last ), clock->second );
            pending.emplace( key, start );
            first = std::min( first, start );
        }
    }
    if( pending.empty() ) {
        return;
    }
    const auto years = checkpoints( first );
    if( years.empty() ) {
        return;
    }
    // Only revisits used to expose vacant neighboring ground to dispersal.
    // Include visited ground in the returning footprint. Never start before
    // the last local handoff or pull a future resident into the past.
    for( const cell &key : candidates ) {
        point_abs_om region;
        tripoint_om_sm local;
        std::tie( region, local ) = project_remain<coords::om>( key );
        const overmap *om = overmap_buffer.get_existing( region );
        if( !om || om->offscreen_updates.count( local ) || om->monster_map.count( local ) ) {
            continue;
        }
        const submap *ground = MAPBUFFER.lookup_submap( key );
        if( !ground || !ground->spawns.empty() || ground->field_count ||
            ground->last_touched <= calendar::turn_zero || ground->last_touched >= years.back() ) {
            continue;
        }
        pending.emplace( key, std::max( first, ground->last_touched ) );
    }
    offscreen::sync_option();
    for( time_point at : years ) {
        std::set<cell> ready;
        for( auto &[key, start] : pending ) {
            if( start < at && offscreen::enabled_elapsed( start, at ) > 0_turns ) {
                advance_site( key, at );
                ready.insert( key );
                start = at;
            }
        }
        regional_at( ready, at );
    }
}

void revisit()
{
    // All returning submaps have finished their own overdue combat and meals.
    // Resolve the region once, before any monster bucket is handed to the AI.
    regional( arrivals );
    const simulation_performance::scope timing( simulation_performance::phase::restore );
    animal_region::return_to_map( arrivals );
    arrivals.clear();
}

void background( const tile &player )
{
    const simulation_performance::scope timing( simulation_performance::phase::animal );
    const int today = to_turn<int>( calendar::turn ) / day;
    if( remote_day == today || !enabled() ) {
        return;
    }
    remote_day = today;
    const cell center = project_to<coords::sm>( player );
    std::set<cell> keys;
    // The ordered key compares x, then y, then z. Seek to the first
    // eligible y in each column instead of visiting every site ever seen.
    constexpr int radius = 48;
    for( int dx = -radius; dx <= radius; ++dx ) {
        const int x = center.x() + dx;
        const int reach = radius - std::abs( dx );
        auto it = sites.lower_bound( cell( x, center.y() - reach, -OVERMAP_DEPTH ) );
        for( ; it != sites.end() && it->first.x() == x && it->first.y() <= center.y() + reach; ++it ) {
            const cell &key = it->first;
            if( get_map().inbounds( project_to<coords::ms>( key ) ) ||
                to_turn<int>( calendar::turn ) - it->second.checked < period ) {
                continue;
            }
            for( int a = -3; a <= 3; ++a ) {
                for( int b = -3; b <= 3; ++b ) {
                    const cell next = key + point( a, b );
                    if( distance( key, next ) <= 3 && !get_map().inbounds( project_to<coords::ms>( next ) ) ) {
                        keys.insert( next );
                    }
                }
            }
        }
    }
    regional( keys );
}

void save( JsonOut &out )
{
    animal_region::save( out );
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
        out.write( s.stocked );
        out.write( s.through );
        out.write( s.refuge );
        out.end_array();
    }
    out.end_array();
}

void load( const JsonObject &obj )
{
    animal_region::load( obj );
    obj.read( "wildlife_seed", salt );
    for( JsonArray row : obj.get_array( "wildlife_sites" ) ) {
        cell key;
        row.read( 0, key );
        bool former = false;
        row.read( 4, former );
        bool refuge = former;
        if( row.size() > 7 ) {
            row.read( 7, refuge );
        }
        sites[key] = { row.get_int( 1 ), row.get_int( 2 ), row.get_int( 3 ), former,
                       row.size() > 5 ? row.get_int( 5 ) : -1, row.size() > 6 ? row.get_int( 6 ) : -1, refuge };
    }
}
} // namespace animal_population
