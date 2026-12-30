#include "offscreen_events.h"
#include "animal_habitat.h"
#include "automation_ecology.h"
#include "animal_population.h"
#include "offscreen_history.h"
#include "offscreen_settlement.h"

#include <algorithm>
#include <array>
#include <set>
#include <utility>
#include <vector>

#include "creature.h"
#include "horde_region.h"
#include "item.h"
#include "json.h"
#include "monster.h"
#include "options.h"

namespace offscreen
{
namespace
{
// Owned by the world's overmap-buffer save section. Never serialize creature pointers.
struct timeline {
    std::map<tripoint_abs_sm, clock> clocks;
    std::set<tripoint_abs_sm> local;
    std::map<tripoint_abs_omt, std::array<int, 4>> generation;
    std::vector<std::pair<time_point, time_point>> pauses;
    int serial = 0;
    int paused_at = -1;
};
timeline world;
const std::string death_key = "__offscreen_death_turn";
} // namespace

void record_death( Creature &who, time_point when )
{
    if( const monster *mon = who.as_monster() ) {
        if( !who.maybe_get_value( death_key ) ) {
            automation::ecology::event( *mon, "death" );
            horde_region::death( *mon );
        }
        animal_population::loss( *mon, when );
    }
    who.set_value( death_key, std::to_string( to_turn<int>( when ) ) );
}

time_point death_time( const Creature &who )
{
    const diag_value *v = who.maybe_get_value( death_key );
    if( v && v->is_str() ) {
        const std::string &s = v->str();
        if( !s.empty() && s.size() <= 10 && s.find_first_not_of( "0123456789" ) == std::string::npos ) {
            const long long when = std::stoll( s );
            if( when <= to_turn<int>( calendar::turn ) ) {
                return time_point( static_cast<int>( when ) );
            }
        }
    }
    return calendar::turn;
}

void date_corpse( const Creature &who, item &corpse )
{
    const time_point died = death_time( who );
    if( died < calendar::turn ) {
        // Use the regular temperature / rot processor exactly once, including
        // the interval that elapsed before the real map became available.
        corpse.set_birthday( died );
        corpse.set_last_temp_check( died );
    }
}

void clear()
{
    world = timeline();
    history::clear();
    settlement::clear();
    animal_habitat::clear();
    animal_population::clear();
    horde_region::clear();
}

std::string identity( monster &mon )
{
    static const std::string key = "__offscreen_identity";
    const diag_value *stored = mon.maybe_get_value( key );
    if( stored && stored->is_str() && !stored->str().empty() ) {
        return stored->str();
    }
    const std::string id = "m" + std::to_string( ++world.serial ) + "@" + mon.pos_abs().to_string();
    mon.set_value( key, id );
    return id;
}

void sync_option()
{
    horde_region::sync_rate();
    const int now = to_turn<int>( calendar::turn );
    if( !get_option<bool>( "OFFSCREEN_SIMULATION" ) ) {
        if( world.paused_at < 0 ) {
            world.paused_at = now;
        }
    } else if( world.paused_at >= 0 ) {
        if( now > world.paused_at ) {
            world.pauses.emplace_back( time_point( world.paused_at ), calendar::turn );
        }
        world.paused_at = -1;
    }
    // A zero-turn reload can immediately unload again. Once local time advances,
    // the real AI owns those actions and old combat intentions must not be replayed.
    for( auto it = world.local.begin(); it != world.local.end(); ) {
        const auto found = world.clocks.find( *it );
        if( found == world.clocks.end() || found->second.through != calendar::turn ) {
            world.clocks.erase( *it );
            it = world.local.erase( it );
        } else {
            ++it;
        }
    }
}

time_duration enabled_elapsed( time_point from, time_point to )
{
    time_duration result = to - from;
    for( auto it = world.pauses.rbegin(); it != world.pauses.rend() && it->second > from; ++it ) {
        result -= std::max( 0_turns, std::min( to, it->second ) - std::max( from, it->first ) );
    }
    if( world.paused_at >= 0 ) {
        result -= std::max( 0_turns, to - std::max( from, time_point( world.paused_at ) ) );
    }
    return std::max( 0_turns, result );
}

clock &progress( const tripoint_abs_sm &pos, time_point from )
{
    world.local.erase( pos );
    clock &c = world.clocks[pos];
    if( c.through != from ) {
        c = clock();
        c.through = from;
    }
    return c;
}

bool responding_to( const tripoint_abs_sm &pos, const tripoint_abs_ms &source )
{
    const auto found = world.clocks.find( pos );
    if( found == world.clocks.end() ) {
        return false;
    }
    const auto &actions = found->second.actions;
    return std::any_of( actions.begin(), actions.end(), [&]( const auto &entry ) {
        return entry.second.kind == tactic::investigate && entry.second.target_pos == source;
    } );
}

bool engaged( const tripoint_abs_sm &pos, const std::string &id )
{
    const auto it = world.clocks.find( pos );
    if( it == world.clocks.end() ) {
        return false;
    }
    const auto &actions = it->second.actions;
    return actions.count( id ) || std::any_of( actions.begin(), actions.end(),
    [&]( const auto &entry ) {
        return entry.second.target == id;
    } );
}

void release( const tripoint_abs_sm &pos )
{
    if( world.clocks.count( pos ) ) {
        world.local.insert( pos );
    }
}

void discard( const tripoint_abs_sm &pos )
{
    world.local.erase( pos );
    world.clocks.erase( pos );
}

void generated( const tripoint_abs_omt &pos, time_point when, unsigned mask )
{
    auto &stamps = world.generation.try_emplace( pos, std::array<int, 4>{ -1, -1, -1, -1 } ).first->second;
    for( unsigned i = 0; i < stamps.size(); ++i ) {
        if( ( mask & ( 1U << i ) ) && stamps[i] == -1 ) {
            stamps[i] = to_turn<int>( when );
        }
    }
}

int generation_turn( const tripoint_abs_omt &pos, unsigned quadrant )
{
    const auto it = world.generation.find( pos );
    return it == world.generation.end() || quadrant >= 4 ? -1 : it->second[quadrant];
}

void save( JsonOut &out )
{
    out.start_object();
    out.member( "version", 3 );
    out.member( "serial", world.serial );
    out.member( "paused", world.paused_at );
    out.member( "pauses" );
    out.start_array();
    for( const auto &p : world.pauses ) {
        out.write( std::array<int, 2>{ to_turn<int>( p.first ), to_turn<int>( p.second ) } );
    }
    out.end_array();
    out.member( "generated" );
    out.start_array();
    for( const auto &[pos, t] : world.generation ) {
        out.write( std::array<int, 7>{pos.x(), pos.y(), pos.z(), t[0], t[1], t[2], t[3]} );
    }
    out.end_array();
    out.member( "history" );
    history::save( out );
    settlement::save( out );
    animal_habitat::save( out );
    animal_population::save( out );
    horde_region::save( out );
    out.member( "clocks" );
    out.start_array();
    for( const auto &[pos, c] : world.clocks ) {
        out.start_object();
        out.member( "pos", pos );
        out.member( "through", to_turn<int>( c.through ) );
        out.member( "fire", c.fire_seconds );
        out.member( "walk", c.walk_seconds );
        out.member( "local", world.local.count( pos ) != 0 );
        out.member( "actions" );
        out.start_array();
        for( const auto &[id, a] : c.actions ) {
            out.start_array();
            out.write( id );
            out.write( a.target );
            out.write( a.seconds );
            out.write( a.round );
            out.write( static_cast<int>( a.kind ) );
            out.write( a.began );
            out.write( a.attacker_pos );
            out.write( a.target_pos );
            out.write( a.duration );
            out.write( a.weapon );
            if( a.kind >= tactic::forage ) {
                out.write( a.route );
                out.write( a.water );
            }
            out.end_array();
        }
        out.end_array();
        out.end_object();
    }
    out.end_array();
    out.end_object();
}

void load( const JsonObject &obj )
{
    clear();
    const int version = obj.get_int( "version", 0 );
    if( version < 1 || version > 3 ) {
        obj.allow_omitted_members();
        return;
    }
    if( obj.has_object( "history" ) ) {
        history::load( obj.get_object( "history" ) );
    }
    settlement::load( obj );
    horde_region::load( obj );
    if( obj.has_array( "animal_ranges" ) ) {
        animal_habitat::load( obj );
    }
    if( obj.has_array( "wildlife_sites" ) ) {
        animal_population::load( obj );
    }
    world.serial = obj.get_int( "serial" );
    world.paused_at = obj.get_int( "paused" );
    for( JsonArray pair : obj.get_array( "pauses" ) ) {
        world.pauses.emplace_back( time_point( pair.get_int( 0 ) ), time_point( pair.get_int( 1 ) ) );
    }
    for( JsonArray row : obj.get_array( "generated" ) ) {
        world.generation[tripoint_abs_omt( row.get_int( 0 ), row.get_int( 1 ), row.get_int( 2 ) )] =
        { row.get_int( 3 ), row.get_int( 4 ), row.get_int( 5 ), row.get_int( 6 ) };
    }
    for( JsonObject row : obj.get_array( "clocks" ) ) {
        tripoint_abs_sm pos;
        row.read( "pos", pos );
        clock &c = world.clocks[pos];
        c.through = time_point( row.get_int( "through" ) );
        c.fire_seconds = std::clamp( row.get_int( "fire" ), 0, 29 );
        c.walk_seconds = std::clamp( row.get_int( "walk" ), 0, 299 );
        if( row.get_bool( "local" ) ) {
            world.local.insert( pos );
        }
        for( JsonArray a : row.get_array( "actions" ) ) {
            if( a.size() < 8 ) {
                continue; // An older record without positions cannot establish continued contact.
            }
            const int kind = a.get_int( 4 );
            if( kind < 0 || kind > static_cast<int>( tactic::retrieve ) ) {
                continue;
            }
            auto &state = c.actions[a.get_string( 0 )];
            if( version >= 2 && a.size() >= 10 ) {
                const tactic mode = static_cast<tactic>( kind );
                const int maximum = mode == tactic::survey ? 1800 :
                                    mode == tactic::search || mode >= tactic::forage ? 600 : 30;
                if( mode >= tactic::forage ) {
                    if( version < 3 || a.size() < 12 ) {
                        c.actions.erase( a.get_string( 0 ) );
                        continue;
                    }
                    state.route = a.get_string( 10 );
                    a.read( 11, state.water );
                    if( state.route.size() > 48 || state.route.find_first_not_of( "0123" ) != std::string::npos ||
                        ( mode == tactic::trek ) == state.route.empty() ) {
                        c.actions.erase( a.get_string( 0 ) );
                        continue;
                    }
                }
                state.duration = std::clamp( a.get_int( 8 ), 1, maximum );
                state.weapon = a.get_string( 9 );
            }
            state.target = a.get_string( 1 );
            state.seconds = std::clamp( a.get_int( 2 ), 0, state.duration - 1 );
            state.round = a.get_int( 3 );
            state.kind = static_cast<tactic>( kind );
            state.began = a.get_int( 5 );
            a.read( 6, state.attacker_pos );
            a.read( 7, state.target_pos );
        }
    }
}
} // namespace offscreen
