#include "horde_region.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "avatar.h"
#include "calendar.h"
#include "creature_tracker.h"
#include "enum_conversions.h"
#include "game.h"
#include "horde_simulation.h"
#include "json.h"
#include "map_scale_constants.h"
#include "math_parser_diag_value.h"
#include "mongroup.h"
#include "monster.h"
#include "mtype.h"
#include "offscreen_region.h"
#include "options.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "point.h"
#include "type_id.h"

namespace horde_region
{
namespace
{
constexpr int width_omt = 4;
constexpr int width_sm = 2 * width_omt;
constexpr int width_ms = width_sm * SEEX;
static_assert( OMAPX % width_omt == 0 && OMAPY % width_omt == 0,
               "Each census must belong to exactly one overmap" );
const species_id zombie( "ZOMBIE" );
const mongroup_id zombie_group( "GROUP_ZOMBIE" );

// Never save another copy of a monster or mirror a count that can go stale.
// Only actual events survive reload. The census reads the three current owners.
struct history {
    int first = 0;
    int last = 0;
    std::int64_t deaths = 0;
    std::int64_t moves = 0;
    std::int64_t incoming = 0;
    std::int64_t outgoing = 0;
    std::int64_t realized = 0;
    std::int64_t spent = 0;
    std::int64_t budget_in = 0;
    std::int64_t budget_out = 0;
    int initial_turn = -1;
    int initial_active = 0;
    int initial_stored = 0;
    int initial_members = 0;
    std::int64_t initial_budget = 0;
    std::int64_t prior_deaths = 0;
    std::int64_t prior_arrivals = 0;
    std::int64_t prior_exits = 0;
};

std::map<tripoint_abs_ms, history> ledger;
history &touch( const tripoint_abs_ms &key )
{
    const int now = to_turn<int>( calendar::turn );
    auto entry = ledger.try_emplace( key );
    if( entry.second ) {
        entry.first->second.first = now;
    }
    entry.first->second.last = now;
    return entry.first->second;
}

bool living( const monster &mon )
{
    return !mon.is_dead() && !mon.is_hallucination() &&
           mon.in_species( zombie ) && !mon.is_nemesis();
}

const std::string *identity( const monster &mon )
{
    // A census never assigns identities or changes the world serial.
    const diag_value *id = mon.maybe_get_value( "__offscreen_identity" );
    return id && id->is_str() && !id->str().empty() ? &id->str() : nullptr;
}

bool ordinary( const mongroup &group )
{
    return group.horde && group.type == zombie_group && group.abs_pos.z() == 0 &&
           group.behaviour != mongroup::horde_behaviour::nemesis;
}

struct group_size {
    int members;
    unsigned int budget;
};

group_size size_of( const mongroup &group )
{
    // A member list supersedes the population field in old mixed-format records.
    return { static_cast<int>( std::count_if( group.monsters.begin(), group.monsters.end(), living ) ),
             group.monsters.empty() ? group.population : 0U };
}

struct checkpoint {
    tripoint_abs_ms pos;
    int when;
    int total;
    std::int64_t budget;
    history events;
};
std::optional<checkpoint> watch;

struct census {
    tripoint_abs_ms key;
    bool available = false;
    int active = 0;
    int stored = 0;
    int members = 0;
    int groups = 0;
    std::int64_t budget = 0;
    int pursuing = 0;
    int searching = 0;
    int eligible = 0;
    int duplicates = 0;
    std::set<std::string> ids;
    std::vector<const mongroup *> hordes;
    std::vector<std::pair<const monster *, bool>> individuals;
    history events;

    int total() const {
        return active + stored + members;
    }

    void identify( const monster &mon ) {
        const std::string *id = identity( mon );
        if( id && !ids.insert( *id ).second ) {
            ++duplicates;
        }
    }

    void add( const monster &mon, bool local ) {
        if( !living( mon ) ) {
            return;
        }
        identify( mon );
        if( local ) {
            ++active;
        } else {
            ++stored;
            const int age = horde_simulation::age_seconds( mon );
            pursuing += age >= 0 && age < 300;
            searching += age >= 300 && age < 1800;
            eligible += age >= 1800;
        }
        if( individuals.size() < 64 ) {
            individuals.emplace_back( &mon, local );
        }
    }

    void add( const mongroup &group ) {
        if( !ordinary( group ) ) {
            return;
        }
        const group_size size = size_of( group );
        if( !size.members && !size.budget ) {
            return;
        }
        ++groups;
        members += size.members;
        budget += size.budget;
        for( const monster &mon : group.monsters ) {
            if( living( mon ) ) {
                identify( mon );
            }
        }
        if( hordes.size() < 8 ) {
            hordes.push_back( &group );
        }
    }
};

census inspect( const tripoint_abs_ms &where )
{
    census c;
    c.key = origin( where );
    const auto old = ledger.find( c.key );
    if( old != ledger.end() ) {
        c.events = old->second;
    }
    const auto &loaded = overmap_buffer.loaded_overmaps();
    const auto found = loaded.find( project_to<coords::om>( c.key.xy() ) );
    if( found == loaded.end() ) {
        // Do not call get_existing(), instantiate terrain or report an unloaded area as empty.
        return c;
    }
    c.available = true;
    for( const monster &mon : g->all_monsters() ) {
        if( mon.posz() == 0 && origin( mon.pos_abs() ) == c.key ) {
            c.add( mon, true );
        }
    }
    const tripoint_abs_sm base = project_to<coords::sm>( c.key );
    const overmap &om = *found->second;
    for( int y = 0; y < width_sm; ++y ) {
        for( int x = 0; x < width_sm; ++x ) {
            const tripoint_abs_sm sm = base + point( x, y );
            const tripoint_om_sm local = project_remain<coords::om>( sm ).remainder_tripoint;
            const auto bounds = om.monster_map.equal_range( local );
            for( auto it = bounds.first; it != bounds.second; ++it ) {
                c.add( it->second, false );
            }
            // groups_at is safe only after the owning overmap passed the loaded check above.
            for( const mongroup *group : overmap_buffer.groups_at( sm ) ) {
                c.add( *group );
            }
        }
    }
    return c;
}

void write_individual( JsonOut &out, const monster &mon, bool local )
{
    out.start_object();
    out.member( "id", mon.type->id.str() );
    out.member( "name", mon.get_name() );
    if( const std::string *uid = identity( mon ) ) {
        out.member( "uid", *uid );
    }
    out.member( "pos", mon.pos_abs() );
    out.member( "state", local ? "active" : "stored" );
    out.member( "age", local ? -1 : horde_simulation::age_seconds( mon ) );
    out.member( "hp", mon.get_hp() );
    if( mon.has_dest() ) {
        out.member( "target", mon.get_dest() );
    } else if( mon.wandf > 0 ) {
        out.member( "target", mon.wander_pos );
    }
    out.end_object();
}
} // namespace

tripoint_abs_ms origin( const tripoint_abs_ms &where )
{
    const auto cell = offscreen::region::partition( project_to<coords::omt>( where.xy() ), width_omt );
    return tripoint_abs_ms( cell.x() * width_ms, cell.y() * width_ms, 0 );
}

void clear()
{
    ledger.clear();
    stop();
}

void visit( const tripoint_abs_ms &where )
{
    if( where.z() != 0 || !get_option<bool>( "OFFSCREEN_SIMULATION" ) ) {
        return;
    }
    const auto key = origin( where );
    const auto found = ledger.find( key );
    if( found != ledger.end() && found->second.initial_turn >= 0 ) {
        return;
    }
    // Only a real visit can establish the persistent baseline. UI polling and
    // opening a save must never rebase losses or generate unknown terrain.
    const census c = inspect( where );
    if( !c.available ) {
        return;
    }
    history &e = touch( key );
    e.initial_turn = e.last;
    e.initial_active = c.active;
    e.initial_stored = c.stored;
    e.initial_members = c.members;
    e.initial_budget = c.budget;
    e.prior_deaths = e.deaths;
    e.prior_arrivals = e.realized + e.incoming;
    e.prior_exits = e.outgoing;
}

void death( const monster &mon )
{
    if( mon.posz() == 0 && mon.in_species( zombie ) && !mon.is_hallucination() && !mon.is_nemesis() &&
        get_option<bool>( "OFFSCREEN_SIMULATION" ) ) {
        ++touch( origin( mon.pos_abs() ) ).deaths;
    }
}

void moved( const monster &mon, const tripoint_abs_ms &from, bool offscreen )
{
    const auto &to = mon.pos_abs();
    if( from == to || ( from.z() && to.z() ) || !living( mon ) ) {
        return;
    }
    const auto a = origin( from );
    const auto b = origin( to );
    const bool crossing = a != b || from.z() != to.z();
    if( ( !offscreen && !crossing ) || !get_option<bool>( "OFFSCREEN_SIMULATION" ) ) {
        return;
    }
    if( offscreen && from.z() == 0 ) {
        ++touch( a ).moves;
    }
    if( crossing ) {
        if( from.z() == 0 ) {
            ++touch( a ).outgoing;
        }
        if( to.z() == 0 ) {
            ++touch( b ).incoming;
        }
    }
}

void moved( const mongroup &group, const tripoint_abs_sm &from )
{
    if( !ordinary( group ) || from.z() != 0 ) {
        return;
    }
    const auto a = origin( project_to<coords::ms>( from ) );
    const auto b = origin( project_to<coords::ms>( group.abs_pos ) );
    if( a == b || !get_option<bool>( "OFFSCREEN_SIMULATION" ) ) {
        return;
    }
    const group_size size = size_of( group );
    history &source = touch( a );
    history &dest = touch( b );
    source.outgoing += size.members;
    dest.incoming += size.members;
    source.budget_out += size.budget;
    dest.budget_in += size.budget;
}

void converted( const mongroup &group, int budget, int zombies )
{
    if( ordinary( group ) && budget > 0 && get_option<bool>( "OFFSCREEN_SIMULATION" ) ) {
        history &e = touch( origin( project_to<coords::ms>( group.abs_pos ) ) );
        e.spent += budget;
        e.realized += zombies;
    }
}

void save( JsonOut &out )
{
    out.member( "horde_regions" );
    out.start_array();
    for( const auto &[key, e] : ledger ) {
        out.start_object();
        out.member( "origin", key );
        out.member( "first", e.first );
        out.member( "last", e.last );
        out.member( "deaths", e.deaths );
        out.member( "moves", e.moves );
        out.member( "incoming", e.incoming );
        out.member( "outgoing", e.outgoing );
        out.member( "realized", e.realized );
        out.member( "spent", e.spent );
        out.member( "budget_in", e.budget_in );
        out.member( "budget_out", e.budget_out );
        if( e.initial_turn >= 0 ) {
            out.member( "initial_turn", e.initial_turn );
            out.member( "initial_active", e.initial_active );
            out.member( "initial_stored", e.initial_stored );
            out.member( "initial_members", e.initial_members );
            out.member( "initial_budget", e.initial_budget );
            out.member( "prior_deaths", e.prior_deaths );
            out.member( "prior_arrivals", e.prior_arrivals );
            out.member( "prior_exits", e.prior_exits );
        }
        out.end_object();
    }
    out.end_array();
}

void load( const JsonObject &obj )
{
    clear();
    if( !obj.has_array( "horde_regions" ) ) {
        return;
    }
    for( JsonObject row : obj.get_array( "horde_regions" ) ) {
        tripoint_abs_ms key;
        history e;
        if( row.read( "origin", key ) && key.z() == 0 && key.x() % width_ms == 0 &&
            key.y() % width_ms == 0 ) {
            row.read( "first", e.first );
            row.read( "last", e.last );
            row.read( "deaths", e.deaths );
            row.read( "moves", e.moves );
            row.read( "incoming", e.incoming );
            row.read( "outgoing", e.outgoing );
            row.read( "realized", e.realized );
            row.read( "spent", e.spent );
            row.read( "budget_in", e.budget_in );
            row.read( "budget_out", e.budget_out );
            if( row.has_member( "initial_turn" ) ) {
                row.read( "initial_turn", e.initial_turn );
                row.read( "initial_active", e.initial_active );
                row.read( "initial_stored", e.initial_stored );
                row.read( "initial_members", e.initial_members );
                row.read( "initial_budget", e.initial_budget );
                row.read( "prior_deaths", e.prior_deaths );
                row.read( "prior_arrivals", e.prior_arrivals );
                row.read( "prior_exits", e.prior_exits );
            }
            ledger[key] = e;
        }
    }
}

bool start( const tripoint_abs_ms &where )
{
    const census c = inspect( where );
    if( !c.available ) {
        return false;
    }
    watch = checkpoint{ where, to_turn<int>( calendar::turn ), c.total(), c.budget, c.events };
    return true;
}

void stop()
{
    watch.reset();
}

void write( JsonOut &out, std::optional<tripoint_abs_ms> where, bool detailed )
{
    const tripoint_abs_ms focus = where.value_or( watch ? watch->pos : get_avatar().pos_abs() );
    const census c = inspect( focus );
    const history &e = c.events;
    const bool locked = watch && origin( watch->pos ) == c.key;
    const int now = to_turn<int>( calendar::turn );
    out.member( "horde" );
    out.start_object();
    out.member( "origin", c.key );
    out.member( "width", width_ms );
    out.member( "locked", locked );
    out.member( "available", c.available );
    out.member( "turn", now );
    out.member( "deaths", e.deaths );
    out.member( "moves", e.moves );
    out.member( "incoming", e.incoming );
    out.member( "outgoing", e.outgoing );
    out.member( "realized", e.realized );
    out.member( "spent", e.spent );
    out.member( "budget_in", e.budget_in );
    out.member( "budget_out", e.budget_out );
    out.member( "first", e.first );
    out.member( "last", e.last );
    if( !c.available ) {
        out.end_object();
        return;
    }
    const auto loc = offscreen::region::inspect( project_to<coords::omt>( tripoint_abs_ms(
                         focus.xy(), 0 ) ) );
    out.member( "city", loc.city );
    out.member( "terrain", loc.name );
    out.member( "profile", loc.type.attributes.id );
    out.member( "active", c.active );
    out.member( "stored", c.stored );
    out.member( "groups", c.groups );
    out.member( "members", c.members );
    out.member( "budget", c.budget );
    out.member( "total", c.total() );
    if( e.initial_turn >= 0 ) {
        const int initial = e.initial_active + e.initial_stored + e.initial_members;
        const auto deaths = e.deaths - e.prior_deaths;
        // A lower bound on known individuals: exits are never counted as kills.
        // Static spawns and revivals can enlarge the observed population.
        const auto known = std::max( initial + e.realized + e.incoming - e.prior_arrivals,
                                     c.total() + deaths + e.outgoing - e.prior_exits );
        out.member( "initial_turn", e.initial_turn );
        out.member( "initial_active", e.initial_active );
        out.member( "initial_stored", e.initial_stored );
        out.member( "initial_members", e.initial_members );
        out.member( "initial_total", initial );
        out.member( "initial_budget", e.initial_budget );
        if( known > 0 ) {
            out.member( "clearance", 100.0 * deaths / known );
        }
    }
    out.member( "identified", c.ids.size() );
    out.member( "duplicates", c.duplicates );
    out.member( "departed", c.pursuing + c.searching + c.eligible );
    out.member( "pursuing", c.pursuing );
    out.member( "searching", c.searching );
    out.member( "eligible", c.eligible );
    if( locked ) {
        const history &before = watch->events;
        out.member( "baseline", watch->total );
        out.member( "baseline_budget", watch->budget );
        out.member( "elapsed", now - watch->when );
        out.member( "delta", c.total() - watch->total );
        // Residuals are diagnostics, not assertions. Other original game paths
        // (e.g. revival or mapgen spawns) can legitimately add new individuals.
        out.member( "balance", c.total() - watch->total - ( e.realized - before.realized ) -
                    ( e.incoming - before.incoming ) + ( e.outgoing - before.outgoing ) +
                    ( e.deaths - before.deaths ) );
        out.member( "budget_balance", c.budget - watch->budget + ( e.spent - before.spent ) -
                    ( e.budget_in - before.budget_in ) + ( e.budget_out - before.budget_out ) );
    }
    out.member( "list" );
    out.start_array();
    for( const mongroup *group : c.hordes ) {
        const group_size size = size_of( *group );
        out.start_object();
        out.member( "pos", group->abs_pos );
        out.member( "target", group->target );
        out.member( "behavior", io::enum_to_string( group->behaviour ) );
        out.member( "interest", group->interest );
        out.member( "members", size.members );
        out.member( "budget", size.budget );
        // Membership, not an artificial position-based group ID, survives
        // movement and merges. Leave unknown identities out of the sample.
        out.member( "uids" );
        out.start_array();
        int shown_ids = 0;
        for( const monster &mon : group->monsters ) {
            if( living( mon ) ) {
                if( const std::string *uid = identity( mon ) ) {
                    out.write( *uid );
                    if( ++shown_ids == 8 ) {
                        break;
                    }
                }
            }
        }
        out.end_array();
        out.end_object();
    }
    out.end_array();
    out.member( "individuals" );
    out.start_array();
    size_t shown = 0;
    for( const auto &entry : c.individuals ) {
        if( !detailed && shown++ == 8 ) {
            break;
        }
        write_individual( out, *entry.first, entry.second );
    }
    out.end_array();
    out.end_object();
}
} // namespace horde_region
