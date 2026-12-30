#include "horde_region.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "avatar.h"
#include "basecamp.h"
#include "calendar.h"
#include "city.h"
#include "clzones.h"
#include "creature_tracker.h"
#include "enum_conversions.h"
#include "game.h"
#include "horde_simulation.h"
#include "json.h"
#include "line.h"
#include "map.h"
#include "mapbuffer.h"
#include "map_scale_constants.h"
#include "math_parser_diag_value.h"
#include "mongroup.h"
#include "monster.h"
#include "mtype.h"
#include "offscreen_events.h"
#include "offscreen_region.h"
#include "options.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "point.h"
#include "submap.h"
#include "trap.h"
#include "type_id.h"
#include "vpart_position.h"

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
    layout_changes changes;
    int area = -1;
    int sites = 0;
    int through = 0;
    double credit = 0;
    bool blocked = false;
    std::int64_t recovered = 0;
    std::int64_t revivals = 0;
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
    density_grid density;
};
std::optional<checkpoint> watch;

int cell( const tripoint_abs_ms &key, const tripoint_abs_ms &pos )
{
    return ( pos.x() - key.x() ) / ( 2 * SEEX ) + width_omt * ( ( pos.y() - key.y() ) / ( 2 * SEEY ) );
}

struct census {
    density_grid density = {};
    int indoors = 0;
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
        const int slot = cell( key, mon.pos_abs() );
        if( slot >= 0 && slot < static_cast<int>( density.size() ) ) {
            ++density[slot];
        }
        if( local ) {
            const map &here = get_map();
            if( here.inbounds( mon.pos_abs() ) && !here.is_outside( here.get_bub( mon.pos_abs() ) ) ) {
                ++indoors;
            }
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
        const int slot = cell( key, project_to<coords::ms>( group.abs_pos ) );
        if( slot >= 0 && slot < static_cast<int>( density.size() ) ) {
            density[slot] += size.members;
        }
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

constexpr int day = 86400;
const mtype_id immigrant( "mon_zombie" );

struct habitat {
    const char *name;
    int limit;
    double daily;
};
constexpr habitat habitats[] = {
    { "protected", 0, 0 }, { "forest", 2, 1.0 / 22.5 }, { "field", 3, 1.0 / 15 },
    { "road", 5, 1.0 / 7.5 }, { "rural", 8, 1.0 / 4 }, { "industrial", 20, 1.0 / 2.5 },
    { "residential", 30, 1.0 / 1.5 }, { "commercial", 50, 1.5 }, { "center", 80, 2 }
};

// Classify the entire square once, independently of which side the player enters.
// Each bit also gates placement in mixed regions: a nearby road cannot make
// a lab, a river or a mod's unknown special into a valid arrival site.
int classify_site( const tripoint_abs_omt &at, const overmap &om )
{
    const auto loc = offscreen::region::inspect( at );
    const auto &m = loc.type;
    const std::string &base = m.attributes.base;
    const auto starts = [&]( const std::string &prefix ) {
        return m.source == "dda" && m.terrain.compare( 0, prefix.size(), prefix ) == 0;
    };
    if( !m.attributes.anomaly.empty() || !loc.extra.empty() || base == "facility" ||
        base == "water" || base == "anomaly" || m.guard == "sensitive" ||
        m.guard == "conflict" || m.guard == "override" ) {
        return 0;
    }
    const bool house = starts( "house" ) || starts( "apartments" ) || base == "home";
    const bool shop = starts( "s_" ) || starts( "cs_" ) || base == "grocery";
    const bool works = starts( "warehouse" ) || starts( "factory" ) || base == "warehouse";
    if( m.guard == "special" && !house && !shop && !works && base != "farm" ) {
        return 0;
    }
    if( !loc.city.empty() && ( house || shop || works || base == "settlement" || base == "road" ) ) {
        const auto local = project_remain<coords::om>( at ).remainder_tripoint;
        for( const city &c : om.cities ) {
            if( c.size > 0 && square_dist( local.xy(), c.pos ) <= c.size / 3 ) {
                return 8;
            }
        }
    }
    if( works ) {
        return 5;
    }
    if( shop ) {
        return 7;
    }
    if( house || base == "settlement" ) {
        return loc.city.empty() ? 4 : 6;
    }
    if( base == "farm" ) {
        return 4;
    }
    if( base == "road" ) {
        return 3;
    }
    if( base == "field" ) {
        return 2;
    }
    return base == "forest" ? 1 : 0;
}

void classify( history &e, const tripoint_abs_ms &key )
{
    const auto &loaded = overmap_buffer.loaded_overmaps();
    const auto it = loaded.find( project_to<coords::om>( key.xy() ) );
    if( it == loaded.end() ) {
        return;
    }
    std::array<int, 9> votes = {};
    const auto base = project_to<coords::omt>( key );
    e.sites = 0;
    for( int i = 0; i < width_omt * width_omt; ++i ) {
        const int id = classify_site( base + point( i % width_omt, i / width_omt ), *it->second );
        ++votes[id];
        if( id ) {
            e.sites |= 1 << i;
        }
    }
    // Roads divide urban blocks and often outnumber any one type of building.
    // Use the dominant built use if there are at least three such OMTs.
    auto first = votes.begin();
    if( votes[0] < 8 && votes[5] + votes[6] + votes[7] + votes[8] >= 3 ) {
        first += 5;
    }
    e.area = static_cast<int>( std::max_element( first, votes.end() ) - votes.begin() );
}

// Rate changes are rare. Keep one world timeline instead of updating every
// visited region when the option changes. A zero rate never earns back pay.
std::map<int, int> rates;

int multiplier()
{
    return get_option<bool>( "OFFSCREEN_SIMULATION" ) && get_option<float>( "SPAWN_DENSITY" ) > 0 ?
           static_cast<int>( std::lround( get_option<float>( "ZOMBIE_RECOVERY_RATE" ) * 10 ) ) : 0;
}

double earned_days( int from, int now )
{
    double days = 0;
    auto it = rates.upper_bound( from );
    int rate = it == rates.begin() ? multiplier() : std::prev( it )->second;
    while( from < now ) {
        const int end = it == rates.end() ? now : std::min( now, it->first );
        days += static_cast<double>( end - from ) * rate / ( 10.0 * day );
        from = end;
        if( it != rates.end() ) {
            rate = it++->second;
        }
    }
    return days;
}

struct forecast {
    int count = 0;
    int grace = 0;
    int next = -1;
    double daily = 0;
    double credit = 0;
    const char *reason = "unvisited";
};

double cost( const habitat &h, int population )
{
    return h.limit / ( h.daily * ( h.limit - population ) );
}

forecast predict( const history &e, int total, std::int64_t budget, int now )
{
    forecast f;
    if( e.area < 0 ) {
        return f;
    }
    const habitat &h = habitats[e.area];
    f.grace = std::max( 0, e.through - now );
    const int rate = multiplier();
    if( !h.limit ) {
        f.reason = "protected";
    } else if( !rate || MonsterGroupManager::monster_is_blacklisted( immigrant ) ) {
        f.reason = "disabled";
    } else if( total >= h.limit ) {
        f.reason = "full";
    } else if( budget ) {
        f.reason = "budget";
    } else if( f.grace ) {
        f.reason = "grace";
    } else {
        f.credit = e.credit + earned_days( e.through, now );
        f.daily = rate / ( 10.0 * cost( h, total ) );
        // At most 80 iterations, including after centuries of absence.
        while( total + f.count < h.limit ) {
            const double needed = cost( h, total + f.count );
            if( f.credit + 1e-9 < needed ) {
                f.next = static_cast<int>( std::ceil( ( needed - f.credit ) * day * 10 / rate ) );
                break;
            }
            f.credit -= needed;
            ++f.count;
        }
        f.reason = f.count ? ( e.blocked ? "blocked" : "pending" ) : "growing";
        if( f.count ) {
            f.next = 0;
        }
    }
    return f;
}

bool suitable( map &here, const tripoint_abs_ms &pos )
{
    const auto p = here.get_bub( pos );
    const avatar &u = get_avatar();
    if( rl_dist( pos, u.pos_abs() ) < 30 || !here.passable( p ) ||
        !here.is_outside( p ) || here.veh_at( p ) || !here.tr_at( p ).is_null() ||
        here.dangerous_field_at( p ) || here.has_flag( ter_furn_flag::TFLAG_NO_FLOOR, p ) ||
        here.has_flag( ter_furn_flag::TFLAG_DEEP_WATER, p ) ||
        get_creature_tracker().creature_at<Creature>( p ) ||
        zone_manager::get_manager().get_zone_at( pos ) ||
        u.sees( here, p ) || here.sees( u.pos_bub(), p, MAX_VIEW_DISTANCE ) ) {
        return false;
    }
    const submap *sm = MAPBUFFER.lookup_submap( project_to<coords::sm>( pos ) );
    if( !sm || sm->camp || !sm->partial_constructions.empty() ) {
        return false;
    }
    return true;
}

void settle( const tripoint_abs_ms &key, history &e, int now )
{
    if( e.area <= 0 || now < e.through || !multiplier() ||
        MonsterGroupManager::monster_is_blacklisted( immigrant ) ) {
        return;
    }
    const habitat &h = habitats[e.area];
    if( !e.blocked && e.credit + earned_days( e.through, now ) + 1e-9 < cost( h, 0 ) ) {
        return;
    }
    const census c = inspect( key );
    if( !c.available ) {
        return;
    }
    const forecast f = predict( e, c.total(), c.budget, now );
    if( !f.count ) {
        e.through = now;
        e.credit = std::max( 0.0, f.credit );
        e.blocked = false;
        return;
    }
    map &here = get_map();
    here.build_outside_cache( 0 );
    // No terrain generation. Candidate positions must already be inside the
    // current bubble, after ordinary monsters and returning members have spawned.
    const auto base = project_to<coords::omt>( key );
    int excluded = 0;
    for( int i = 0; i < 16; ++i ) {
        if( !( e.sites & ( 1 << i ) ) ) {
            continue;
        }
        const auto at = base + point( i % 4, i / 4 );
        const auto &loaded = overmap_buffer.loaded_overmaps();
        for( int dx : { -1, 1 } ) {
            for( int dy : { -1, 1 } ) {
                const auto om = loaded.find( project_to<coords::om>( at.xy() + point( dx, dy ) ) );
                if( om == loaded.end() ) {
                    continue;
                }
                for( const basecamp &camp : om->second->camps ) {
                    if( square_dist( camp.camp_omt_pos(), at ) <= 1 ) {
                        excluded |= 1 << i;
                    }
                }
            }
        }
    }
    int placed = 0;
    double credit = e.credit + earned_days( e.through, now );
    // A coprime stride scatters attempts without consuming RNG on failed sites.
    const unsigned start = static_cast<unsigned>( now / day ) * 313U + e.recovered * 97U;
    for( unsigned i = 0; i < 1024 && placed < f.count; ++i ) {
        const unsigned index = ( start + i * 3761U ) % ( width_ms * width_ms );
        const int x = index % width_ms;
        const int y = index / width_ms;
        const int site = x / ( 2 * SEEX ) + width_omt * ( y / ( 2 * SEEY ) );
        const auto pos = key + point( x, y );
        if( !( ( e.sites & ~excluded ) & ( 1 << site ) ) || !here.inbounds( pos ) ||
            !suitable( here, pos ) ) {
            continue;
        }
        if( monster *mon = g->place_critter_at( immigrant, here.get_bub( pos ) ) ) {
            offscreen::identity( *mon );
            credit -= cost( h, c.total() + placed );
            ++placed;
        }
    }
    e.recovered += placed;
    e.blocked = placed < f.count;
    e.credit = c.total() + placed >= h.limit ? 0 : std::max( 0.0, credit );
    e.through = now;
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
    if( local && get_map().inbounds( mon.pos_abs() ) ) {
        out.member( "indoors", !get_map().is_outside( mon.pos_bub() ) );
    }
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

density_grid terrain_weights( const tripoint_abs_ms &key )
{
    density_grid weights = {};
    const auto &loaded = overmap_buffer.loaded_overmaps();
    const auto found = loaded.find( project_to<coords::om>( key.xy() ) );
    if( found == loaded.end() ) {
        return weights;
    }
    // Protected, forest, field, road, rural, industrial, housing, shop, downtown.
    constexpr std::array<int, 9> weight = {{ 0, 3, 5, 12, 7, 11, 10, 15, 13 }};
    const auto base = project_to<coords::omt>( key );
    for( int i = 0; i < 16; ++i ) {
        const auto tile = base + point( i % width_omt, i / width_omt );
        weights[i] = weight[classify_site( tile, *found->second )];
    }
    return weights;
}

void record_layout( const tripoint_abs_ms &key, const layout_changes &changes )
{
    layout_changes &sum = touch( key ).changes;
    sum.scattered += changes.scattered;
    sum.clustered += changes.clustered;
    sum.clusters += changes.clusters;
    sum.crossed += changes.crossed;
    sum.held += changes.held;
}

void sync_rate()
{
    const int now = to_turn<int>( calendar::turn );
    const int rate = multiplier();
    if( !rates.empty() && rates.rbegin()->first > now ) {
        rates.erase( rates.upper_bound( now ), rates.end() );
    }
    if( rates.empty() || rates.rbegin()->second != rate ) {
        rates[now] = rate;
    }
}

void clear()
{
    rates.clear();
    ledger.clear();
    stop();
}

void visit( const tripoint_abs_ms &where )
{
    if( where.z() != 0 || !get_option<bool>( "OFFSCREEN_SIMULATION" ) ) {
        return;
    }
    const auto key = origin( where );
    sync_rate();
    const int now = to_turn<int>( calendar::turn );
    const auto found = ledger.find( key );
    if( found != ledger.end() && found->second.initial_turn >= 0 ) {
        history &e = found->second;
        if( e.area < 0 ) {
            // Upgrading a save must not spend time from before recovery existed.
            classify( e, key );
            e.through = now + day;
        } else {
            settle( key, e, now );
        }
        return;
    }
    // Only a real visit can establish the persistent baseline. UI polling and
    // opening a save must never rebase losses or generate unknown terrain.
    const census c = inspect( where );
    if( !c.available ) {
        return;
    }
    history &e = touch( key );
    classify( e, key );
    e.through = now + day;
    e.initial_turn = e.last;
    e.initial_active = c.active;
    e.initial_stored = c.stored;
    e.initial_members = c.members;
    e.initial_budget = c.budget;
    e.prior_deaths = e.deaths;
    e.prior_arrivals = e.realized + e.incoming + e.revivals;
    e.prior_exits = e.outgoing;
}

void revived( const monster &mon )
{
    if( mon.posz() == 0 && living( mon ) && get_option<bool>( "OFFSCREEN_SIMULATION" ) ) {
        ++touch( origin( mon.pos_abs() ) ).revivals;
    }
}

void death( const monster &mon )
{
    if( mon.posz() == 0 && mon.in_species( zombie ) && !mon.is_hallucination() && !mon.is_nemesis() &&
        get_option<bool>( "OFFSCREEN_SIMULATION" ) ) {
        history &e = touch( origin( mon.pos_abs() ) );
        ++e.deaths;
        e.through = e.last + day;
        e.credit = 0;
        e.blocked = false;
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
    out.member( "horde_rates" );
    out.start_array();
    for( const auto &[at, rate] : rates ) {
        out.start_object();
        out.member( "turn", at );
        out.member( "rate", rate );
        out.end_object();
    }
    out.end_array();
    out.member( "horde_regions" );
    out.start_array();
    for( const auto &[key, e] : ledger ) {
        out.start_object();
        out.member( "origin", key );
        out.member( "first", e.first );
        out.member( "last", e.last );
        out.member( "deaths", e.deaths );
        out.member( "revivals", e.revivals );
        out.member( "moves", e.moves );
        out.member( "scattered", e.changes.scattered );
        out.member( "clustered", e.changes.clustered );
        out.member( "clusters", e.changes.clusters );
        out.member( "crossed", e.changes.crossed );
        out.member( "held", e.changes.held );
        out.member( "incoming", e.incoming );
        out.member( "outgoing", e.outgoing );
        out.member( "realized", e.realized );
        out.member( "spent", e.spent );
        out.member( "budget_in", e.budget_in );
        out.member( "budget_out", e.budget_out );
        if( e.initial_turn >= 0 ) {
            if( e.area >= 0 ) {
                out.member( "area", e.area );
                out.member( "sites", e.sites );
                out.member( "through", e.through );
                out.member( "credit", e.credit );
                out.member( "blocked", e.blocked );
                out.member( "recovered", e.recovered );
            }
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
    if( obj.has_array( "horde_rates" ) ) {
        for( JsonObject row : obj.get_array( "horde_rates" ) ) {
            rates[row.get_int( "turn" )] = std::clamp( row.get_int( "rate" ), 0, 100 );
        }
    }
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
            row.read( "revivals", e.revivals );
            row.read( "moves", e.moves );
            row.read( "scattered", e.changes.scattered );
            row.read( "clustered", e.changes.clustered );
            row.read( "clusters", e.changes.clusters );
            row.read( "crossed", e.changes.crossed );
            row.read( "held", e.changes.held );
            row.read( "incoming", e.incoming );
            row.read( "outgoing", e.outgoing );
            row.read( "realized", e.realized );
            row.read( "spent", e.spent );
            row.read( "budget_in", e.budget_in );
            row.read( "budget_out", e.budget_out );
            if( row.has_member( "initial_turn" ) ) {
                if( row.read( "area", e.area ) ) {
                    if( e.area < 0 || e.area >= static_cast<int>( std::size( habitats ) ) ) {
                        e.area = -1;
                    }
                    row.read( "sites", e.sites );
                    row.read( "through", e.through );
                    row.read( "credit", e.credit );
                    row.read( "blocked", e.blocked );
                    row.read( "recovered", e.recovered );
                }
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
    watch = checkpoint{ where, to_turn<int>( calendar::turn ), c.total(), c.budget, c.events, c.density };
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
    out.member( "density", c.density );
    out.member( "indoors", c.indoors );
    out.member( "scattered", e.changes.scattered );
    out.member( "clustered", e.changes.clustered );
    out.member( "clusters", e.changes.clusters );
    out.member( "crossed", e.changes.crossed );
    out.member( "held", e.changes.held );
    if( locked ) {
        out.member( "baseline_density", watch->density );
        int changed = 0;
        for( size_t i = 0; i < c.density.size(); ++i ) {
            changed += c.density[i] != watch->density[i];
        }
        out.member( "changed_cells", changed );
    }
    const forecast f = predict( e, c.total(), c.budget, now );
    out.member( "recovered", e.recovered );
    out.member( "revivals", e.revivals );
    out.member( "recovery_rate", get_option<float>( "ZOMBIE_RECOVERY_RATE" ) );
    out.member( "recovery_status", std::string( f.reason ) );
    out.member( "recovery_pending", f.count );
    out.member( "recovery_daily", f.daily );
    out.member( "recovery_grace", f.grace );
    out.member( "recovery_next", f.next );
    if( e.area >= 0 ) {
        out.member( "recovery_area", std::string( habitats[e.area].name ) );
        out.member( "recovery_limit", habitats[e.area].limit );
    }
    if( e.initial_turn >= 0 ) {
        const int initial = e.initial_active + e.initial_stored + e.initial_members;
        const auto deaths = e.deaths - e.prior_deaths;
        // A lower bound on known individuals: exits are never counted as kills.
        // Static spawns and revivals can enlarge the observed population.
        const auto known = std::max( initial + e.realized + e.incoming + e.recovered +
                                     e.revivals - e.prior_arrivals,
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
        out.member( "balance", c.total() - watch->total - ( e.recovered - before.recovered ) -
                    ( e.revivals - before.revivals ) - ( e.realized - before.realized ) -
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
