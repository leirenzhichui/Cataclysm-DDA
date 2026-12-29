#include "horde_simulation.h"

#include <algorithm>
#include <string>

#include "calendar.h"
#include "flag.h"
#include "math_parser_diag_value.h"
#include "monster.h"
#include "mtype.h"
#include "offscreen_events.h"
#include "options.h"
#include "type_id.h"

namespace horde_simulation
{
namespace
{
const std::string departed = "__horde_departed";
const std::string open_exit = "__horde_open";
const flag_id json_flag_CANNOT_MOVE( "CANNOT_MOVE" );
const species_id zombie( "ZOMBIE" );
constexpr int pursuit = 300;
constexpr int search = 1800;

bool eligible( const monster &mon )
{
    return mon.pos_abs().z() == 0 && mon.in_species( zombie ) && !mon.is_dead() &&
           !mon.is_hallucination() && !mon.is_nemesis() && !mon.friendly && !mon.is_pet() &&
           mon.mission_ids.empty() && !mon.has_flag( mon_flag_QUEEN ) &&
           !mon.has_flag( mon_flag_IMMOBILE ) && !mon.has_flag( mon_flag_NEVER_WANDER ) &&
           !mon.has_flag( json_flag_CANNOT_MOVE );
}
} // namespace

void depart( monster &mon )
{
    if( !get_option<bool>( "OFFSCREEN_SIMULATION" ) || !eligible( mon ) ) {
        return;
    }
    mon.set_value( departed, static_cast<double>( to_turn<int>( calendar::turn ) ) );
    mon.remove_value( open_exit );
    offscreen::identity( mon );
    // Snapshot only what the monster already knew. Never look up the player's
    // new position. A visual goal takes precedence over the last heard noise.
    if( !mon.has_dest() && mon.wandf > 0 && mon.wander_pos.z() == mon.pos_abs().z() &&
        mon.wander_pos != mon.pos_abs() ) {
        mon.set_dest( mon.wander_pos );
    }
}

int age_at( const monster &mon, time_point when )
{
    const diag_value *value = mon.maybe_get_value( departed );
    if( !value || !value->is_dbl() || !( value->dbl() >= 0 && value->dbl() <= 2147483647 ) ) {
        return -1;
    }
    const time_point start( static_cast<int>( value->dbl() ) );
    return to_turns<int>( offscreen::enabled_elapsed( start, when ) );
}

int age_seconds( const monster &mon )
{
    return age_at( mon, calendar::turn );
}

// Only the first half hour needs extra deadlines. Use time since departure,
// independent of the submap's phase and how often the player revisits it.
int next_step( int age )
{
    if( age >= search ) {
        return 0;
    }
    const int interval = age < pursuit ? 30 : 150;
    return interval - age % interval;
}

void expire_target( monster &mon, int age )
{
    if( age >= pursuit ) {
        mon.unset_dest();
        mon.wandf = 0;
        mon.provocative_sound = false;
    }
}

void mark_open( monster &mon, bool open )
{
    if( open ) {
        mon.set_value( open_exit, 1.0 );
    } else {
        mon.remove_value( open_exit );
    }
}

bool can_rejoin( const monster &mon )
{
    if( !get_option<bool>( "OFFSCREEN_SIMULATION" ) ) {
        return true;
    }
    if( !eligible( mon ) || mon.has_effect( efftype_id( "tied" ) ) ||
        mon.has_effect( efftype_id( "ridden" ) ) ) {
        return false;
    }
    const int age = age_seconds( mon );
    if( age < 0 ) {
        return true; // Unmarked members from legacy saves use vanilla rules.
    }
    if( age < search || !mon.maybe_get_value( open_exit ) ) {
        return false;
    }
    // Stagger eligibility from 30 minutes to six hours, using a saved identity.
    // A recheck or a save/load must not reroll this delay or consume game RNG.
    unsigned seed = 2166136261U;
    const diag_value *id = mon.maybe_get_value( "__offscreen_identity" );
    if( id && id->is_str() ) {
        for( unsigned char c : id->str() ) {
            seed = ( seed ^ c ) * 16777619U;
        }
    }
    return age >= search + static_cast<int>( seed % ( 21600 - search + 1 ) );
}

void arrive( monster &mon )
{
    const int age = age_seconds( mon );
    if( age >= 0 ) {
        expire_target( mon, age );
        mon.remove_value( departed );
        mon.remove_value( open_exit );
    }
}
} // namespace horde_simulation
