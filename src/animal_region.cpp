#include "animal_region.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <set>
#include <utility>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include "animal_habitat.h"
#include "animal_needs.h"
#include "animal_population.h"
#include "automation_ecology.h"
#include "automation_telemetry.h"
#include "automation_watch.h"
#include "avatar.h"
#include "calendar.h"
#include "character_id.h"
#include "creature_tracker.h"
#include "effect.h"
#include "game.h"
#include "item.h"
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

namespace animal_region
{
namespace
{
using cell = tripoint_abs_sm;
using tile = tripoint_abs_ms;
enum guild : size_t { deer, wolves, rabbits, squirrels, kinds };
using levels = std::array<double, kinds>;
const std::array<mtype_id, kinds> adults = { mtype_id( "mon_deer" ), mtype_id( "mon_wolf" ),
        mtype_id( "mon_wild_rabbit" ), mtype_id( "mon_squirrel" )
};
// Fixed units for saves and comparison across biomes. Local capacity can be
// smaller, larger or zero without changing the meaning of an existing record.
constexpr levels abundance_units = { 4, 3, 5, 4 };
constexpr time_duration memory = 7_days;

// Only abundance, habitat and rounding error survive the long absence.
// No off-map names, locations, death rolls, litters or per-animal timers.
struct habitat {
    levels abundance{};
    levels residual{};
    // These defaults let a pre-capacity record advance without touching the
    // map. The next handoff refreshes the terrain-dependent limits.
    levels slots = abundance_units;
    double forage = 40;
    double danger = 0;
    double vegetation = 1;
    double prey = 1;
    double pressure = 0;
    double threat = 0;
    double quality = 1;
    int through = 0;
    int months = 0;
    bool remote = false;
};
std::map<cell, habitat> records;
std::map<cell, time_point> departures;
// Rebuild these transient indices from the save. Only departures near the
// active overmaps need background handoff. Abstract records stay cold until
// required for a visit or an exchange with a connected habitat.
using expiry = std::pair<time_point, cell>;
std::map<point_abs_om, std::set<expiry>> by_area;
std::map<int, int64_t> through_month;
work_stats work;
unsigned seed = 0;

bool enabled()
{
    return get_option<bool>( "OFFSCREEN_SIMULATION" ) &&
           get_option<bool>( "OFFSCREEN_ANIMAL_NEEDS" );
}

double clip( double value )
{
    return std::clamp( value, 0.0, 1.0 );
}

unsigned draw( const cell &key, int period, unsigned purpose )
{
    uint32_t x = seed ^ ( key.x() * 73856093U ) ^ ( key.y() * 19349663U ) ^
                 ( period * 83492791U ) ^ ( purpose * 2654435761U );
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    return x ^ ( x >> 16 );
}

size_t species( const monster &mon )
{
    const auto &id = mon.type->id.str();
    if( id == "mon_deer_fawn" ) {
        return deer;
    }
    if( id == "mon_wolf_pup" ) {
        return wolves;
    }
    if( id == "mon_wild_rabbit_baby" ) {
        return rabbits;
    }
    return std::find( adults.begin(), adults.end(), mon.type->id ) - adults.begin();
}

bool ordinary( monster &mon )
{
    static const efftype_id leashed( "leashed" );
    static const efftype_id pet( "pet" );
    return species( mon ) < kinds && animal_needs::free_wildlife( mon ) &&
           mon.nickname.empty() && mon.unique_name.empty() && mon.mission_fused.empty() &&
           mon.inv.empty() && mon.dissectable_inv.empty() && !mon.is_nemesis() &&
           !mon.mounted_player && !mon.mounted_player_id.is_valid() && !mon.dragged_foe_id.is_valid() &&
           mon.grabbed_limbs.empty() && !mon.movement_impaired() &&
           !mon.tied_item && !mon.tack_item && !mon.armor_item && !mon.storage_item && !mon.battery_item &&
           mon.get_summon_time() == calendar::turn_zero && !mon.get_summoner() &&
           !mon.has_effect( leashed ) && !mon.has_effect( pet ) &&
           !mon.maybe_get_value( automation::tracking::monster_key );
}

int month( int turn )
{
    return 3LL * turn / to_turns<int>( calendar::season_length() );
}

int boundary( int m )
{
    return ( static_cast<int64_t>( m ) * to_turns<int>( calendar::season_length() ) + 2 ) / 3;
}

void account( const habitat &h, int delta )
{
    const int m = month( h.through );
    work.remote += delta;
    if( ( through_month[m] += delta ) == 0 ) {
        through_month.erase( m );
    }
}

void remember( const cell &key, time_point when )
{
    if( !active( key ) && departures.emplace( key, when ).second ) {
        by_area[project_to<coords::om>( key.xy() )].emplace( when, key );
    }
}

void forget( const cell &key )
{
    const auto found = departures.find( key );
    if( found == departures.end() ) {
        return;
    }
    const auto bucket = by_area.find( project_to<coords::om>( key.xy() ) );
    if( bucket != by_area.end() ) {
        bucket->second.erase( { found->second, key } );
        if( bucket->second.empty() ) {
            by_area.erase( bucket );
        }
    }
    departures.erase( found );
}

levels population( const habitat &h )
{
    levels counts;
    for( size_t k = 0; k < kinds; ++k ) {
        counts[k] = h.abundance[k] * abundance_units[k];
    }
    return counts;
}

// Above twice the budget the local store is already being depleted at
// maximum speed. A vacant patch without resources has no food demand.
double load_ratio( double demand, double budget )
{
    if( demand <= 0 ) {
        return 0;
    }
    return budget > 0 ? std::min( 2.0, demand / budget ) : 2.0;
}

double hunting_supply( const habitat &h )
{
    return clip( 0.80 * h.prey + 0.35 * h.abundance[rabbits] +
                 0.18 * h.abundance[deer] + 0.16 * h.abundance[squirrels] );
}

void update_pressure( habitat &h )
{
    const levels counts = population( h );
    const double grazing = load_ratio( animal_habitat::grazing_load( counts ), h.forage * h.vegetation );
    const double hunting = load_ratio( counts[wolves], h.slots[wolves] * hunting_supply( h ) );
    h.pressure = clip( std::max( grazing, hunting ) );
}

// Adjacent occupied habitats exchange a small fraction of their abundance.
// Read the previous month for every cell before publishing the next one.
struct connected_site {
    const cell *key = nullptr;
    habitat *state = nullptr;
    int since = 0;
    levels reception{};
    std::array<const connected_site *, 4> neighbors{};
};

// A component shares one calendar. Only a new site's first partial month
// may cover a different set of disabled intervals.
struct month_summary {
    int m;
    int from = boundary( m - 1 );
    int at = boundary( m );
    bool enabled = offscreen::enabled_elapsed( time_point( from ), time_point( at ) ) > 0_turns;
    season_type season = season_of_year( time_point( at - 1 ) );
};

habitat evolve( const connected_site &site, const month_summary &period )
{
    const cell &key = *site.key;
    const habitat &old = *site.state;
    habitat next = old;
    const int m = period.m;
    next.through = period.at;
    if( old.through == period.from ? !period.enabled :
        offscreen::enabled_elapsed( time_point( old.through ), time_point( period.at ) ) <= 0_turns ) {
        return next;
    }
    ++next.months;
    const auto season = period.season;
    const bool winter = season == WINTER;
    const double growth = winter ? 0.05 : season == SPRING ? 0.46 : season == SUMMER ? 0.32 : 0.18;
    const levels counts = population( old );
    const double demand = animal_habitat::grazing_load( counts );
    const double grazers = load_ratio( demand, old.forage );
    const double predators = load_ratio( counts[wolves], old.slots[wolves] );
    next.vegetation = clip( old.vegetation + growth * ( old.quality - old.vegetation ) -
                            0.065 * grazers - 0.04 * old.threat );
    next.prey = clip( old.prey + ( winter ? 0.13 : 0.32 ) * ( old.vegetation - old.prey ) -
                      0.075 * predators );
    const double food = hunting_supply( next );
    const double grazing = clip( load_ratio( demand, old.forage * next.vegetation ) );
    const double hunting = clip( load_ratio( counts[wolves], old.slots[wolves] * food ) );
    next.threat = old.threat * 0.92;
    levels net{};
    double hunters = old.abundance[wolves];
    for( const connected_site *other : site.neighbors ) {
        // All sites advance in lockstep after their initial month, even
        // across disabled intervals. Later arrivals cannot exchange yet.
        if( !other || other->since >= m ) {
            continue;
        }
        const habitat &neighbor = *other->state;
        hunters += neighbor.abundance[wolves] * 0.20;
        // Each directed flow depends on the receiving habitat. The neighbor
        // computes the opposite net flow using the same two snapshots.
        for( size_t k = 0; k < kinds; ++k ) {
            net[k] += neighbor.abundance[k] * site.reception[k] -
                      old.abundance[k] * other->reception[k];
        }
    }
    // Large temporary packs should not wipe out all prey in one update.
    hunters = std::min( hunters, 2.0 );
    for( size_t k = 0; k < kinds; ++k ) {
        const bool small = k == rabbits || k == squirrels;
        const double supply = k == wolves ? food : next.vegetation;
        const double load = k == wolves ? hunting : grazing;
        const double target = old.slots[k] * clip( supply - old.threat * 0.25 );
        // Competition reduces recruitment before an overshoot causes losses.
        // No animals disappear merely because the handoff exceeded capacity.
        const double room = target > 0 ? clip( 1.0 - counts[k] / target ) : 0;
        const double excess = counts[k] > 0 ? clip( 1.0 - target / counts[k] ) : 0;
        const double reproduction = winter ? 0.0 : ( small ? 0.27 : 0.18 ) *
                                    room * supply * ( 1.0 - load * load );
        const double mortality = ( small ? 0.055 : 0.015 ) + ( winter ? 0.035 : 0.0 ) +
                                 ( k == wolves ? 0.0 : hunters * ( small ? 0.105 : 0.04 ) ) +
                                 0.22 * std::max( 0.0, 0.38 - supply ) + old.threat * 0.08 + 0.18 * excess;
        double n = old.abundance[k] * ( 1.0 + reproduction - mortality ) +
                   ( small ? 0.025 : 0.012 ) * net[k];
        if( small && n < 0.05 && !winter && supply > 0.55 && grazing < 0.85 &&
            target > n * abundance_units[k] && draw( key, m, k ) % 160 == 0 ) {
            n = std::min( n + 0.09, target / abundance_units[k] );
        }
        next.abundance[k] = std::max( 0.0, n );
    }
    update_pressure( next );
    return next;
}

bool safe( const overmap &om, const cell &key, const submap &sm )
{
    if( !sm.spawns.empty() || sm.field_count || sm.camp || !sm.vehicles.empty() ) {
        return false;
    }
    return std::none_of( om.get_npcs().begin(), om.get_npcs().end(), [&]( const auto &who ) {
        return who && rl_dist( who->pos_abs_sm(), key ) <= 1;
    } );
}

bool absorb( const cell &key, time_point since )
{
    point_abs_om region;
    tripoint_om_sm local;
    std::tie( region, local ) = project_remain<coords::om>( key );
    overmap *om = overmap_buffer.get_existing( region );
    if( !om ) {
        return false;
    }
    const auto clock = om->offscreen_updates.find( local );
    const auto bucket = om->monster_map.equal_range( local );
    // Reject ineligible handoffs using resident overmap data before a
    // lookup can load an entire quad from disk.
    const bool empty = bucket.first == bucket.second;
    if( empty ? !records.count( key ) : clock == om->offscreen_updates.end() ) {
        return false;
    }
    levels counts{};
    int total = 0;
    for( auto it = bucket.first; it != bucket.second; ++it ) {
        monster &mon = it->second;
        if( mon.is_dead() || !ordinary( mon ) ) {
            return false;
        }
        ++counts[species( mon )];
        ++total;
    }
    submap *sm = MAPBUFFER.lookup_submap( key );
    if( !sm || !safe( *om, key, *sm ) ) {
        return false;
    }
    const animal_habitat::scoped_survey survey( true );
    for( auto it = bucket.first; it != bucket.second; ++it ) {
        if( !animal_habitat::suitable_site( it->second.pos_abs(), *sm ) ) {
            return false;
        }
    }
    if( clock != om->offscreen_updates.end() ) {
        if( !offscreen::progress( key, clock->second ).actions.empty() ) {
            return false;
        }
        since = std::max( since, clock->second );
    }
    if( !seed ) {
        seed = g->get_seed() | 1U;
    }
    habitat &h = records[key];
    // Snapshot once at departure. Terrain, water, cover and chronic hazards
    // are already included in the limits. Monthly steps never load submaps.
    const auto profile = animal_habitat::carrying_capacity( key, *sm );
    h.slots = profile.slots;
    h.forage = profile.forage;
    h.danger = profile.danger;
    for( size_t k = 0; k < kinds; ++k ) {
        h.abundance[k] = std::max( 0.0, counts[k] / abundance_units[k] + h.residual[k] );
    }
    h.through = to_turn<int>( since );
    h.remote = true;
    account( h, 1 );
    animal_habitat::regional_resources( key, *sm, since, h.vegetation, h.prey, h.quality );
    update_pressure( h );
    int danger = 0;
    static const species_id zombies( "ZOMBIE" );
    for( const point &d : { point::north, point::east, point::south, point::west } ) {
        const auto nearby = om->monster_map.equal_range( local + d );
        for( auto it = nearby.first; it != nearby.second; ++it ) {
            danger += it->second.in_species( zombies );
        }
    }
    h.threat = clip( 0.15 * danger );
    for( auto it = bucket.first; it != bucket.second; ) {
        automation::ecology::event( it->second, "abstracted" );
        it = om->monster_map.erase( it );
    }
    if( clock != om->offscreen_updates.end() ) {
        automation::telemetry::simulated( key, false, to_turns<int>( calendar::turn - since ),
                                          0, 0, total, false, to_turn<int>( calendar::turn ),
                                          to_turns<int>( offscreen::enabled_elapsed( since, calendar::turn ) ) );
        offscreen::discard( key );
        om->offscreen_updates.erase( clock );
    }
    return true;
}

// A neighboring patch may also have completed its seven-day memory during
// a calendar jump. Include it before evolving either side of the exchange.
void handoff_if_due( const cell &key )
{
    const auto leaving = departures.find( key );
    if( leaving != departures.end() &&
        offscreen::enabled_elapsed( leaving->second, calendar::turn ) >= memory &&
        absorb( key, leaving->second ) ) {
        forget( key );
    }
}

void advance( const std::set<cell> &roots )
{
    if( roots.empty() || ( departures.empty() && work.remote == 0 ) ) {
        return;
    }
    const int last = month( to_turn<int>( calendar::turn ) );
    // Links are cardinal and exchange both ways. Advancing an arbitrary
    // rectangle would consume a neighbor's past without applying its side
    // of the transfer. Discover the due connected components exactly once.
    // Node addresses survive discovery and sorting. Cache both missing
    // neighbors and static habitat weights only for this settlement.
    std::map<cell, connected_site> seen;
    std::vector<connected_site *> sites;
    const auto discover = [&]( const cell &key ) -> const connected_site * {
        ++work.scanned;
        auto [entry, first] = seen.try_emplace( key );
        connected_site &site = entry->second;
        if( !first ) {
            return site.state ? &site : nullptr;
        }
        if( !departures.empty() && !active( key ) ) {
            handoff_if_due( key );
        }
        const auto it = records.find( key );
        if( it == records.end() || !it->second.remote || month( it->second.through ) >= last ) {
            return nullptr;
        }
        site.key = &entry->first;
        site.state = &it->second;
        site.since = month( site.state->through );
        for( size_t k = 0; k < kinds; ++k ) {
            site.reception[k] = clip( site.state->slots[k] / abundance_units[k] );
        }
        sites.push_back( &site );
        return &site;
    };
    for( const cell &key : roots ) {
        discover( key );
    }
    for( size_t i = 0; i < sites.size(); ++i ) {
        connected_site &site = *sites[i];
        size_t n = 0;
        for( const point &d : { point::north, point::south, point::east, point::west } ) {
            site.neighbors[n++] = discover( *site.key + d );
        }
    }
    if( sites.empty() ) {
        return;
    }
    std::sort( sites.begin(), sites.end(), []( const connected_site *a, const connected_site *b ) {
        return a->since < b->since;
    } );
    std::vector<habitat> updates( sites.size() );
    for( const connected_site *site : sites ) {
        account( *site->state, -1 );
    }
    size_t ready = 0;
    for( int m = sites.front()->since + 1; m <= last; ++m ) {
        const month_summary period{ m };
        while( ready < sites.size() && sites[ready]->since < m ) {
            ++ready;
        }
        for( size_t i = 0; i < ready; ++i ) {
            updates[i] = evolve( *sites[i], period );
        }
        for( size_t i = 0; i < ready; ++i ) {
            *sites[i]->state = updates[i];
        }
        work.steps += ready;
    }
    work.processed += sites.size();
    for( const connected_site *site : sites ) {
        account( *site->state, 1 );
    }
}

// Short returns retain identity. Approximate a few minutes of quiet activity
// with a bounded walk through connected natural tiles, never a fresh spawn.
void wander( const cell &key, overmap &om, const tripoint_om_sm &local, const submap &sm,
             time_duration away )
{
    if( away < 1_minutes || away >= memory || !safe( om, key, sm ) ) {
        return;
    }
    const auto bucket = om.monster_map.equal_range( local );
    std::set<tile> occupied;
    for( auto it = bucket.first; it != bucket.second; ++it ) {
        if( !ordinary( it->second ) || it->second.is_dead() ) {
            return;
        }
        occupied.insert( it->second.pos_abs() );
    }
    const std::array<point, 4> dirs = { point::north, point::east, point::south, point::west };
    const int minutes = to_minutes<int>( away );
    for( auto it = bucket.first; it != bucket.second; ++it ) {
        monster &mon = it->second;
        const tile start = mon.pos_abs();
        const unsigned roll = draw( key, to_minutes<int>( calendar::turn - calendar::turn_zero ),
                                    start.x() * 31U + start.y() );
        if( static_cast<int>( roll % 100 ) >= std::min( 90, minutes * 18 ) || !animal_habitat::open_range( mon, sm ) ) {
            continue;
        }
        tile pos = start;
        const int steps = 1 + ( roll >> 8 ) % std::min( 8, minutes );
        std::set<tile> path{ pos };
        for( int i = 0; i < steps; ++i ) {
            const tile prev = pos;
            for( unsigned j = 0; j < 4; ++j ) {
                const tile next = pos + dirs[( ( roll >> ( 2 * i + 10 ) ) + j ) % 4];
                if( project_to<coords::sm>( next ) == key && !path.count( next ) &&
                    !occupied.count( next ) && rl_dist( next, get_avatar().pos_abs() ) > 1 &&
                    animal_habitat::natural_step( next, sm ) ) {
                    pos = next;
                    path.insert( pos );
                    break;
                }
            }
            if( prev == pos ) {
                break;
            }
        }
        if( pos != start ) {
            occupied.erase( start );
            occupied.insert( pos );
            mon.spawn( pos );
        }
    }
}

void realize( const cell &key, habitat &h, overmap &om, const tripoint_om_sm &local, submap &sm )
{
    const animal_habitat::scoped_survey survey( true );
    const auto bucket = om.monster_map.equal_range( local );
    std::set<tile> occupied;
    for( auto it = bucket.first; it != bucket.second; ++it ) {
        occupied.insert( it->second.pos_abs() );
    }
    for( const auto &who : om.get_npcs() ) {
        if( who ) {
            occupied.insert( who->pos_abs() );
        }
    }
    const int period = month( h.through );
    bool present = false;
    for( size_t k = 0; k < kinds; ++k ) {
        const mtype_id &id = adults[k];
        if( !id.is_valid() || MonsterGroupManager::monster_is_blacklisted( id ) ) {
            continue;
        }
        const int target = static_cast<int>( h.abundance[k] * abundance_units[k] +
                                             draw( key, period, 10 + k ) % 10000 / 10000.0 );
        int placed = 0;
        const unsigned offset = draw( key, period, 20 + k );
        for( int n = 0; n < SEEX * SEEY && placed < target; ++n ) {
            const int i = ( offset % ( SEEX * SEEY ) + 37 * n ) % ( SEEX * SEEY );
            const tile pos = project_to<coords::ms>( key ) + point( i % SEEX, i / SEEX );
            if( occupied.count( pos ) || rl_dist( pos, get_avatar().pos_abs() ) < 5 ||
                get_creature_tracker().creature_at<Creature>( pos ) ||
                !animal_habitat::natural_step( pos, sm ) || !animal_habitat::suitable_site( pos, sm ) ) {
                continue;
            }
            monster &mon = om.monster_map.emplace( local, monster( id ) )->second;
            mon.spawn( pos );
            offscreen::identity( mon );
            mon.set_value( "__eco_origin", "regional" );
            automation::ecology::event( mon, "realized" );
            occupied.insert( pos );
            present = true;
            ++placed;
        }
        h.residual[k] = h.abundance[k] - placed / abundance_units[k];
    }
    animal_habitat::settle_region( key, sm, h.vegetation, h.prey );
    animal_population::projected( key, present );
    account( h, -1 );
    h.remote = false;
}
} // namespace

work_stats performance()
{
    work_stats result = work;
    result.records = records.size();
    result.departures = departures.size();
    const int now = month( to_turn<int>( calendar::turn ) );
    result.pending = result.remote;
    // Normally only the current month is excluded. A rewound debug clock
    // must not mark future records as overdue either.
    for( auto it = through_month.lower_bound( now ); it != through_month.end(); ++it ) {
        result.pending -= it->second;
    }
    return result;
}

bool active( const cell &key )
{
    const auto it = records.find( key );
    return it != records.end() && it->second.remote;
}

void depart( const monster &mon )
{
    if( mon.posz() == 0 && species( mon ) < kinds && enabled() && animal_needs::free_wildlife( mon ) ) {
        remember( mon.pos_abs_sm(), calendar::turn );
    }
}

void leave( const cell &key )
{
    if( records.count( key ) && enabled() ) {
        remember( key, calendar::turn );
    }
}

void background()
{
    if( by_area.empty() || !enabled() ) {
        return;
    }
    // The 2,000-tile entity scheduler reaches at most the adjacent
    // overmaps. Do not open distant, unloaded overmaps to retire a timer.
    const auto center = project_to<coords::om>( get_map().get_abs_sub().xy() );
    for( int x = -1; x <= 1; ++x ) {
        for( int y = -1; y <= 1; ++y ) {
            const auto area = center + point( x, y );
            const auto it = by_area.find( area );
            if( it == by_area.end() || !overmap_buffer.loaded_overmaps().count( area ) ) {
                continue;
            }
            // The earliest departure has the longest enabled elapsed time,
            // including across periods with simulation disabled.
            auto &queue = it->second;
            while( !queue.empty() ) {
                ++work.scanned;
                const auto [when, key] = *queue.begin();
                if( offscreen::enabled_elapsed( when, calendar::turn ) < memory ) {
                    break;
                }
                queue.erase( queue.begin() );
                if( !get_map().inbounds( project_to<coords::ms>( key ) ) ) {
                    absorb( key, when );
                    departures.erase( key );
                }
            }
            if( queue.empty() ) {
                by_area.erase( it );
            }
        }
    }
}

void prepare( const cell &origin, int width, point_rel_sm shift )
{
    offscreen::sync_option();
    if( !enabled() ) {
        return;
    }
    std::set<cell> incoming;
    for( int x = 0; x < width; ++x ) {
        for( int y = 0; y < width; ++y ) {
            if( shift != point_rel_sm::zero && x + shift.x() >= 0 && x + shift.x() < width &&
                y + shift.y() >= 0 && y + shift.y() < width ) {
                continue;
            }
            const cell key( origin.xy() + point( x, y ), 0 );
            ++work.scanned;
            if( active( key ) ) {
                incoming.insert( key );
                continue;
            }
            if( !departures.count( key ) ) {
                // A pre-regional save may only have a simulation clock.
                point_abs_om region;
                tripoint_om_sm local;
                std::tie( region, local ) = project_remain<coords::om>( key );
                if( const overmap *om = overmap_buffer.get_existing( region ) ) {
                    const auto clock = om->offscreen_updates.find( local );
                    if( clock != om->offscreen_updates.end() && om->monster_map.count( local ) ) {
                        remember( key, clock->second );
                    }
                }
            }
            if( departures.count( key ) ) {
                incoming.insert( key );
            }
        }
    }
    advance( incoming );
}

void return_to_map( const std::set<cell> &keys )
{
    // An arrival can bypass prepare (e.g. an already loaded map). Settle
    // all returning members before detaching any part of their component.
    if( enabled() ) {
        advance( keys );
    }
    for( const cell &key : keys ) {
        const auto it = departures.find( key );
        const bool remote = active( key );
        if( !remote && it == departures.end() ) {
            continue;
        }
        const time_duration away = remote ? 0_turns :
                                   offscreen::enabled_elapsed( it->second, calendar::turn );
        if( !remote && ( !enabled() || away < 1_minutes || away >= memory ) ) {
            forget( key );
            continue;
        }
        point_abs_om region;
        tripoint_om_sm local;
        std::tie( region, local ) = project_remain<coords::om>( key );
        overmap *om = overmap_buffer.get_existing( region );
        submap *sm = om ? MAPBUFFER.lookup_submap( key ) : nullptr;
        if( sm && remote ) {
            realize( key, records.at( key ), *om, local, *sm );
        } else if( sm ) {
            wander( key, *om, local, *sm, away );
        }
        forget( key );
    }
}

void clear()
{
    records.clear();
    departures.clear();
    by_area.clear();
    through_month.clear();
    work = {};
    seed = 0;
}

void save( JsonOut &out )
{
    out.member( "regional_seed", seed );
    out.member( "regional_departures" );
    out.start_array();
    for( const auto &[key, when] : departures ) {
        out.start_array();
        out.write( key );
        out.write( to_turn<int>( when ) );
        out.end_array();
    }
    out.end_array();
    out.member( "regional_ecology" );
    out.start_array();
    for( const auto &[key, h] : records ) {
        out.start_object();
        out.member( "key", key );
        out.member( "remote", h.remote );
        out.member( "through", h.through );
        out.member( "months", h.months );
        out.member( "abundance", h.abundance );
        out.member( "residual", h.residual );
        out.member( "slots", h.slots );
        out.member( "forage", h.forage );
        out.member( "danger", h.danger );
        out.member( "vegetation", h.vegetation );
        out.member( "prey", h.prey );
        out.member( "pressure", h.pressure );
        out.member( "threat", h.threat );
        out.member( "quality", h.quality );
        out.end_object();
    }
    out.end_array();
}

void load( const JsonObject &obj )
{
    clear();
    if( !obj.has_array( "regional_ecology" ) ) {
        return;
    }
    obj.read( "regional_seed", seed );
    for( JsonArray row : obj.get_array( "regional_departures" ) ) {
        cell key;
        row.read( 0, key );
        remember( key, time_point( row.get_int( 1 ) ) );
    }
    for( JsonObject row : obj.get_array( "regional_ecology" ) ) {
        cell key;
        row.read( "key", key );
        habitat &h = records[key];
        row.read( "remote", h.remote );
        row.read( "through", h.through );
        row.read( "months", h.months );
        row.read( "abundance", h.abundance );
        row.read( "residual", h.residual );
        if( row.has_array( "slots" ) ) {
            row.read( "slots", h.slots );
            row.read( "forage", h.forage );
            row.read( "danger", h.danger );
        }
        row.read( "vegetation", h.vegetation );
        row.read( "prey", h.prey );
        row.read( "pressure", h.pressure );
        row.read( "threat", h.threat );
        row.read( "quality", h.quality );
        if( h.remote ) {
            account( h, 1 );
            // Legacy saves can still have the handoff in both lists.
            forget( key );
        }
    }
}

static void write( JsonOut &out, const cell &center, int radius )
{
    int cells = 0;
    int remote = 0;
    int through = -1;
    int64_t months = 0;
    std::array<double, 8> sum{};
    for( int y = -radius; y <= radius; ++y ) {
        for( int x = -radius; x <= radius; ++x ) {
            const auto it = records.find( center + point( x, y ) );
            if( it == records.end() ) {
                continue;
            }
            const habitat &h = it->second;
            ++cells;
            remote += h.remote;
            through = std::max( through, h.through );
            months += h.months;
            for( size_t i = 0; i < kinds; ++i ) {
                sum[i] += clip( h.abundance[i] );
            }
            sum[4] += h.vegetation;
            sum[5] += h.prey;
            sum[6] += h.pressure;
            sum[7] += std::max( h.threat, h.danger );
        }
    }
    out.member( "region" );
    out.start_object();
    out.member( "cells", cells );
    out.member( "active", remote );
    out.member( "through", through );
    out.member( "months", months );
    const std::array<const char *, 8> labels = { "deer", "wolves", "rabbits", "squirrels",
            "vegetation", "prey", "pressure", "threat"
    };
    for( size_t i = 0; i < sum.size(); ++i ) {
        out.member( labels[i], static_cast<int>( std::round( 100 * sum[i] / std::max( cells, 1 ) ) ) );
    }
    out.end_object();
}
} // namespace animal_region

void animal_population::write_region( JsonOut &out, const tripoint_abs_sm &center, int radius )
{
    animal_region::write( out, center, radius );
}
