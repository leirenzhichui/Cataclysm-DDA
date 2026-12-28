#include "animal_habitat.h"
#include "animal_needs.h"
#include "animal_region.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <tuple>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "field.h"
#include "field_type.h"
#include "json.h"
#include "map.h"
#include "mapbuffer.h"
#include "map_scale_constants.h"
#include "mapdata.h"
#include "monster.h"
#include "mtype.h"
#include "offscreen_region.h"
#include "offscreen_wilderness.h"
#include "options.h"
#include "point.h"
#include "simulation_performance.h"
#include "submap.h"
#include "trap.h"
#include "type_id.h"
#include "vehicle.h"

namespace animal_habitat
{
struct biome_summary {
    int rate = 0;
    int prey = 0;
    bool forest = false;
    bool wet = false;
    bool farm = false;
    bool urban = false;
    bool urban_open = false;
};

// Owned by the current synchronous catch-up only. Never persist map pointers,
// stock, animal positions or random choices across calls.
struct terrain_cache {
    std::map<std::pair<tripoint_abs_ms, bool>, bool> open;
    std::map<std::tuple<tripoint_abs_ms, bool, int>, std::vector<tripoint_abs_sm>> neighbors;
    std::map<std::pair<tripoint_abs_sm, bool>, capacity_profile> profiles;
    std::map<const submap *, bool> loose_items;
    std::map<tripoint_abs_omt, biome_summary> biomes;
    std::map<tripoint_abs_sm, int> plant_rates;
};
static thread_local terrain_cache *cache = nullptr;

scoped_survey::scoped_survey( bool stable ) : previous( cache )
{
    if( stable ) {
        active = std::make_unique<terrain_cache>();
    }
    cache = active.get();
}

scoped_survey::~scoped_survey()
{
    cache = previous;
}

namespace
{
// Stock is stored in tenths of a summer second. Split at season boundaries,
// not player visits, so short steps and a long catch-up earn the same credit.
constexpr int portion = 86400 * 10;
constexpr int stage = 7 * portion;
const std::array<ter_str_id, 4> grasses = { ter_str_id( "t_grass_grazed" ),
          ter_str_id( "t_grass" ), ter_str_id( "t_grass_long" ), ter_str_id( "t_grass_tall" )
};
struct patch {
    int level;
    int original;
    int since;
    int credit;
};
struct range {
    int stock = 0;
    int prey = 0;
    int prey_last = -1;
    int rate = 0;
    int last = -1;
    int meals = 0;
    int restored = 0;
    std::map<int, patch> patches;
    // The profile is read from the loaded overmap, never generated for this query.
    int checked = -1;
};
std::map<tripoint_abs_sm, range> ranges;
int last_tick = -1;

int index( const tripoint_abs_ms &at )
{
    const point_sm_ms p = project_remain<coords::sm>( at.xy() ).remainder;
    return p.y() * SEEX + p.x();
}

int64_t growth( int start, int end, bool prey = false )
{
    const int length = to_turns<int>( calendar::season_length() );
    int64_t total = 0;
    while( start < end ) {
        const int step = std::min( end - start, length - start % length );
        const season_type season = season_of_year( time_point( start ) );
        // Small prey can overwinter in refuges even when grass lies dormant.
        const int rate = season == SPRING ? 15 : season == SUMMER ? 10 :
                         season == AUTUMN ? ( prey ? 9 : 6 ) : ( prey ? 5 : 1 );
        total += static_cast<int64_t>( step ) * rate;
        start += step;
    }
    return total;
}

int base_rate( const offscreen::region::location &loc, const std::string &name )
{
    if( !loc.type.attributes.anomaly.empty() || loc.type.source != "dda" ) {
        return 0;
    }
    // A few grave pits do not sterilise the rest of a field. Only count
    // reachable natural ground, and retain the exclusion for anomalies.
    if( loc.extra == "mx_mass_grave" && loc.type.terrain == "field" && loc.special.empty() ) {
        return 3;
    }
    if( !loc.extra.empty() ) {
        return 0;
    }
    if( ( loc.type.terrain == "meadow_core" || loc.type.terrain == "meadow_end" ) &&
        ( loc.special.empty() || loc.special == "meadow_mutable" ) ) {
        return 4;
    }
    if( name == "field" || name == "farm" || name == "forest" || name == "forest_thick" ||
        name == "forest_trail" ) {
        return 4;
    }
    return name == "wetland" || name == "shore" ? 3 : 0;
}

// Four submaps share the same overmap descriptor. Retain only immutable
// classification, never ground cover, stocks or a decision to place an animal.
biome_summary biome_at( const tripoint_abs_sm &key )
{
    const auto omt = project_to<coords::omt>( key );
    if( cache ) {
        const auto it = cache->biomes.find( omt );
        if( it != cache->biomes.end() ) {
            return it->second;
        }
    }
    const auto loc = offscreen::region::inspect( omt );
    const std::string kind = offscreen::wild::habitat( loc );
    biome_summary result;
    result.rate = base_rate( loc, kind );
    const bool woodland = kind == "forest" || kind == "forest_thick";
    result.prey = !result.rate ? 0 : woodland ? 2 : 1;
    result.forest = woodland || kind == "forest_trail";
    result.wet = kind == "wetland" || kind == "shore";
    result.farm = kind == "farm";
    result.urban = loc.type.attributes.settlement;
    result.urban_open = result.urban && loc.type.source == "dda" && loc.extra.empty() &&
                        loc.special.empty() && loc.type.attributes.anomaly.empty();
    // A neighboring overmap can still be loaded by another handoff.
    if( cache && loc.type.guard != "unloaded" ) {
        cache->biomes.emplace( omt, result );
    }
    return result;
}

int cover_rate( int rate, int cover )
{
    // Extensive vegetation loss reduces the rate of replenishment.
    return cover < SEEX * SEEY * 2 / 3 ? std::min( rate, 2 ) : rate;
}

int compute_plant_rate( const tripoint_abs_sm &key, const submap &sm )
{
    const int rate = biome_at( key ).rate;
    if( !rate ) {
        return 0;
    }
    int cover = 0;
    for( int y = 0; y < SEEY; ++y ) {
        for( int x = 0; x < SEEX; ++x ) {
            if( sm.get_ter( point_sm_ms( x, y ) )->has_flag( ter_furn_flag::TFLAG_GRAZABLE ) ) {
                ++cover;
            }
        }
    }
    return cover_rate( rate, cover );
}

int plant_rate( const tripoint_abs_sm &key, const submap &sm )
{
    if( !cache ) {
        return compute_plant_rate( key, sm );
    }
    auto entry = cache->plant_rates.try_emplace( key );
    if( entry.second ) {
        entry.first->second = compute_plant_rate( key, sm );
    }
    return entry.first->second;
}

int capacity( int rate )
{
    return rate * 84 * portion;
}

// Dormant roots and seeds become available gradually in winter. This is
// part of existing stock, never a second source of food. Reserve the winter
// deficit of two small grazers, capped at three quarters of the local stock limit.
int dormant( int rate, time_point when )
{
    if( !rate || calendar::eternal_season() ) {
        return 0;
    }
    const int length = to_turns<int>( calendar::season_length() );
    const int elapsed = to_turn<int>( when ) % length;
    const season_type season = season_of_year( when );
    const int duration = season == SPRING ? elapsed : season == WINTER ? length - elapsed : length;
    const int64_t budget = std::min<int64_t>( static_cast<int64_t>( length ) * ( 20 - rate ),
                           capacity( rate ) * 3 / 4 );
    return static_cast<int>( budget * duration / length );
}

void replenish( range &r, int now )
{
    if( r.last < 0 || now <= r.last ) {
        return;
    }
    r.stock = std::min<int64_t>( capacity( r.rate ), r.stock + growth( r.last, now ) * r.rate );
    r.last = now;
}

// Stubble remains traversable meadow cover while it regrows. Its food
// supply is still debited and assessed separately from path connectivity.
bool meadow_cover( const ter_t &ter )
{
    return ter.has_flag( ter_furn_flag::TFLAG_GRAZABLE ) || ter.id == grasses[0];
}

void change( submap &sm, const tripoint_abs_ms &pos, const ter_id &terrain, bool local )
{
    if( cache ) {
        const auto p = project_remain<coords::sm>( pos.xy() ).remainder;
        const ter_t &old = sm.get_ter( p ).obj();
        const bool route_changed = ( old.movecost > 0 ) != ( terrain->movecost > 0 ) ||
                                   old.has_flag( ter_furn_flag::TFLAG_DIGGABLE ) != terrain->has_flag( ter_furn_flag::TFLAG_DIGGABLE ) ||
                                   old.has_flag( ter_furn_flag::TFLAG_INDOORS ) != terrain->has_flag( ter_furn_flag::TFLAG_INDOORS ) ||
                                   meadow_cover( old ) != meadow_cover( terrain.obj() );
        if( route_changed ) {
            cache->open.clear();
            cache->neighbors.clear();
        }
        if( route_changed ||
            old.has_flag( ter_furn_flag::TFLAG_GRAZABLE ) != terrain->has_flag( ter_furn_flag::TFLAG_GRAZABLE ) ) {
            cache->profiles.erase( { project_to<coords::sm>( pos ), false } );
            cache->profiles.erase( { project_to<coords::sm>( pos ), true } );
            cache->plant_rates.erase( project_to<coords::sm>( pos ) );
        }
    }
    if( local ) {
        map &here = get_map();
        here.ter_set( here.get_bub( pos ), terrain );
    } else {
        sm.set_ter( project_remain<coords::sm>( pos.xy() ).remainder, terrain );
    }
}

// A snapshot of outdoor smoke cannot establish that the area was sealed
// throughout a long absence. Keep the most recent digestion interval blocked.
// Never relax live movement, visible grazing, fire or any other hazard check.
bool past_shift( time_point when )
{
    return calendar::turn - when >= 6_hours;
}

bool clear_surface( const submap &sm, const point_sm_ms &p, bool past = false )
{
    if( sm.get_furn( p ) != furn_str_id::NULL_ID().id() || sm.get_trap( p ) != tr_null ) {
        return false;
    }
    const field &effects = sm.get_field( p );
    return std::none_of( effects.begin(), effects.end(), [past]( const auto &entry ) {
        return entry.first == fd_fire || ( entry.second.is_dangerous() &&
                                           !( past && entry.first == fd_smoke ) );
    } );
}

bool corridor( const tripoint_abs_ms &pos, const submap &sm, bool past = false )
{
    if( pos.z() != 0 || sm.camp || !sm.vehicles.empty() || !sm.partial_constructions.empty() ) {
        return false;
    }
    // A closed pen in a forest must not draw on grass outside its walls.
    // Require a continuous natural corridor across the current submap.
    std::array<bool, SEEX * SEEY> seen{};
    std::array<int, SEEX * SEEY> queue{};
    int count = 0;
    int cover = 0;
    int edges = 0;
    const auto add = [&]( int i ) {
        if( !seen[i] ) {
            seen[i] = true;
            queue[count++] = i;
        }
    };
    add( index( pos ) );
    for( int n = 0; n < count; ++n ) {
        const int i = queue[n];
        const int x = i % SEEX;
        const int y = i / SEEX;
        const point_sm_ms p( x, y );
        const ter_t &ter = sm.get_ter( p ).obj();
        if( ter.movecost <= 0 || !ter.has_flag( ter_furn_flag::TFLAG_DIGGABLE ) ||
            ter.has_flag( ter_furn_flag::TFLAG_INDOORS ) || !clear_surface( sm, p, past ) ) {
            continue;
        }
        if( meadow_cover( ter ) ) {
            ++cover;
        }
        edges |= ( x == 0 ? 1 : 0 ) | ( x == SEEX - 1 ? 2 : 0 ) |
                 ( y == 0 ? 4 : 0 ) | ( y == SEEY - 1 ? 8 : 0 );
        if( cover >= 24 && ( ( edges & 3 ) == 3 || ( edges & 12 ) == 12 ) ) {
            return true;
        }
        if( x > 0 ) {
            add( i - 1 );
        }
        if( x < SEEX - 1 ) {
            add( i + 1 );
        }
        if( y > 0 ) {
            add( i - SEEX );
        }
        if( y < SEEY - 1 ) {
            add( i + SEEX );
        }
    }
    return false;
}

} // namespace

double grazing_load( const std::array<double, 4> &counts )
{
    return counts[0] * 10.0 + counts[2] + counts[3] * 0.5;
}

static capacity_profile assess( const tripoint_abs_sm &key, const submap &sm, bool past )
{
    capacity_profile p;
    if( key.z() != 0 || sm.camp || !sm.vehicles.empty() || !sm.partial_constructions.empty() ) {
        return p;
    }
    const biome_summary biome = biome_at( key );
    const bool forest = biome.forest;
    const bool wet = biome.wet;
    const bool farm = biome.farm;
    const bool urban = biome.urban;
    // Urban scores describe open ground only. They do not grant permission
    // to feed or place animals inside buildings or protected map specials.
    if( !biome.rate && !biome.urban_open ) {
        return p;
    }
    int cover = 0;
    int plants = 0;
    int shelter = 0;
    int water = 0;
    int unsafe = 0;
    int polluted = 0;
    for( int y = 0; y < SEEY; ++y ) {
        for( int x = 0; x < SEEX; ++x ) {
            const point_sm_ms at( x, y );
            const ter_t &ter = sm.get_ter( at ).obj();
            // Replenishment counts all grass. Capacity only counts grass
            // on accessible outdoor tiles, so keep the two totals separate.
            const bool grass = ter.has_flag( ter_furn_flag::TFLAG_GRAZABLE );
            cover += grass;
            if( ter.has_flag( ter_furn_flag::TFLAG_INDOORS ) ) {
                continue;
            }
            polluted += sm.get_radiation( at ) >= 10;
            if( !clear_surface( sm, at, past ) ) {
                ++unsafe;
                continue;
            }
            plants += grass;
            shelter += ter.has_flag( ter_furn_flag::TFLAG_TREE ) ||
                       ter.has_flag( ter_furn_flag::TFLAG_SHRUB );
            water += ter.has_flag( ter_furn_flag::TFLAG_SWIMMABLE ) &&
                     !ter.has_flag( ter_furn_flag::TFLAG_SALT_WATER );
        }
    }
    if( cache ) {
        cache->plant_rates.emplace( key, cover_rate( biome.rate, cover ) );
    }
    constexpr int area = SEEX * SEEY;
    const bool toxic = polluted >= area / 4;
    p.water = std::min( 1.0, ( wet ? 0.95 : forest ? 0.75 : 0.55 ) + water / 12.0 );
    p.cover = std::min( 1.0, ( forest ? 0.8 : wet ? 0.5 : 0.25 ) + shelter / 30.0 );
    p.danger = std::min( 1.0, ( unsafe + 2.0 * polluted ) / area );
    if( plants < 24 ) {
        return p;
    }
    // Species targets and the budget for all grazers are independent.
    // A transient herd can exceed either without being removed.
    if( toxic ) {
        p.slots = { 0.2, 0.15, 0.5, 0.2 };
    } else if( forest ) {
        p.slots = { 4.0, 3.0, 4.0, 4.0 };
    } else if( wet ) {
        p.slots = { 1.8, 1.05, 2.0, 1.2 };
    } else if( farm ) {
        p.slots = { 3.0, 0.9, 5.0, 1.6 };
    } else if( urban ) {
        p.slots = { 0.4, 0.3, 1.75, 2.0 };
    } else {
        p.slots = { 3.2, 1.5, 5.0, 1.4 };
    }
    const double vegetation = std::min( 1.0, ( plants + shelter * 0.5 ) / ( area * 0.66 ) );
    const double quality = ( 0.55 + 0.45 * vegetation ) * ( 0.88 + 0.12 * p.water ) *
                           ( 1.0 - p.danger * 0.65 );
    for( double &slot : p.slots ) {
        slot *= quality;
    }
    p.slots[1] *= 0.92 + 0.08 * p.cover;
    p.slots[3] *= 0.80 + 0.20 * p.cover;
    p.forage = quality * ( toxic ? 2 : forest ? 34 : wet ? 16 : farm ? 27 : urban ? 6 : 28 );
    return p;
}

capacity_profile carrying_capacity( const tripoint_abs_sm &key, const submap &sm,
                                    time_point when )
{
    if( !cache ) {
        return assess( key, sm, past_shift( when ) );
    }
    const bool past = past_shift( when );
    auto entry = cache->profiles.try_emplace( std::make_pair( key, past ) );
    if( entry.second ) {
        entry.first->second = assess( key, sm, past );
    }
    return entry.first->second;
}

int family_limit( const monster &mon, const submap &sm, time_point when )
{
    const auto &id = mon.type->id.str();
    const bool wolf = id == "mon_wolf";
    const bool deer = id == "mon_deer";
    const bool squirrel = id == "mon_squirrel" || id == "mon_squirrel_red";
    if( !wolf && !deer && !squirrel && id != "mon_wild_rabbit" ) {
        return 3;
    }
    const auto home = mon.pos_abs_sm();
    const auto p = carrying_capacity( home, sm, when );
    const double slots = p.slots[deer ? 0 : wolf ? 1 : squirrel ? 3 : 2];
    if( slots < 0.5 || p.danger >= 0.5 ) {
        return 0;
    }
    // Deer and wolves forage across several patches. A temporary fourth
    // member is possible only after supports_family checks actual surplus.
    if( deer || wolf ) {
        return slots >= ( wolf ? 1.2 : 2.5 ) ? 4 : 3;
    }
    if( food_score( home, when, false ) < 28 ) {
        return 0;
    }
    if( squirrel ) {
        return slots >= 2.5 ? 4 : slots >= 1 ? 3 : 2;
    }
    return slots >= 2.5 ? 3 : 2;
}

static bool natural_ground( const tripoint_abs_ms &pos, const submap &sm, bool past )
{
    const auto p = project_remain<coords::sm>( pos.xy() ).remainder;
    const ter_t &ter = sm.get_ter( p ).obj();
    return pos.z() == 0 && !sm.camp && sm.vehicles.empty() && sm.partial_constructions.empty() &&
           ter.movecost > 0 && ter.has_flag( ter_furn_flag::TFLAG_DIGGABLE ) &&
           !ter.has_flag( ter_furn_flag::TFLAG_INDOORS ) && clear_surface( sm, p, past );
}

bool has_loose_items( const submap &sm )
{
    // During a quiet survey meals only consume items. Death drops are
    // materialized after the survey ends. Don't cache across handoffs.
    if( cache ) {
        const auto found = cache->loose_items.find( &sm );
        if( found != cache->loose_items.end() ) {
            return found->second;
        }
    }
    bool any = false;
    for( int i = 0; i < SEEX * SEEY && !any; ++i ) {
        any = !sm.get_items( point_sm_ms( i % SEEX, i / SEEX ) ).empty();
    }
    if( cache ) {
        cache->loose_items.emplace( &sm, any );
    }
    return any;
}

bool natural_step( const tripoint_abs_ms &pos, const submap &sm, time_point when )
{
    return natural_ground( pos, sm, past_shift( when ) );
}

bool suitable_site( const tripoint_abs_ms &pos, const submap &sm, time_point when )
{
    return corridor( pos, sm, past_shift( when ) ) && biome_at( project_to<coords::sm>( pos ) ).rate > 0;
}

static bool feeding_range( const monster &mon, const submap &sm, bool past )
{
    if( mon.friendly != 0 || mon.is_pet() || mon.type->default_faction.str() == "herbivore_domestic" ) {
        return false;
    }
    if( !cache ) {
        return corridor( mon.pos_abs(), sm, past );
    }
    auto entry = cache->open.try_emplace( std::make_pair( mon.pos_abs(), past ) );
    if( entry.second ) {
        entry.first->second = corridor( mon.pos_abs(), sm, past );
    }
    return entry.first->second;
}

bool open_range( const monster &mon, const submap &sm, time_point when )
{
    return feeding_range( mon, sm, past_shift( when ) );
}

bool graze( submap &sm, const tripoint_abs_ms &at, time_point when, bool local )
{
    const auto key = project_to<coords::sm>( at );
    const auto p = project_remain<coords::sm>( at.xy() ).remainder;
    const ter_id old = sm.get_ter( p );
    const auto next = old->transforms_into;
    if( next.is_null() || !next.is_valid() || next == old.id() ) {
        return false;
    }
    // Only restore known natural grasses, never infer a mod's succession rules.
    for( int i = 1; i <= 3; ++i ) {
        if( at.z() == 0 && old == grasses[i] && next == grasses[i - 1] ) {
            auto &marks = ranges[key].patches;
            const int cell = index( at );
            const auto prev = marks.find( cell );
            const int original = prev != marks.end() && prev->second.level == i ?
                                 prev->second.original : i;
            marks[cell] = { i - 1, original, to_turn<int>( when ), 0 };
            break;
        }
    }
    change( sm, at, next.id(), local );
    return true;
}

void grow( const tripoint_abs_sm &key, submap &sm, time_point when, bool local )
{
    auto found = ranges.find( key );
    if( found == ranges.end() || !get_option<bool>( "OFFSCREEN_ANIMAL_NEEDS" ) ) {
        return;
    }
    range &r = found->second;
    const int now = to_turn<int>( when );
    replenish( r, now );
    for( auto it = r.patches.begin(); it != r.patches.end(); ) {
        patch &mark = it->second;
        if( now <= mark.since ) {
            ++it;
            continue;
        }
        const point_sm_ms p( it->first % SEEX, it->first / SEEX );
        if( sm.get_ter( p ) != grasses[mark.level] || !clear_surface( sm, p ) ||
            !sm.partial_constructions.empty() || !sm.vehicles.empty() ) {
            it = r.patches.erase( it );
            continue;
        }
        const int64_t credit = mark.credit + growth( mark.since, now );
        mark.since = now;
        mark.credit = credit % stage;
        if( credit >= stage ) {
            mark.level = std::min<int64_t>( mark.original, mark.level + credit / stage );
            const auto at = project_to<coords::ms>( key ) + point( p.x(), p.y() );
            change( sm, at, grasses[mark.level].id(), local );
        }
        if( mark.level == mark.original ) {
            ++r.restored;
            it = r.patches.erase( it );
        } else {
            ++it;
        }
    }
}

bool feed( const monster &mon, submap &sm, time_point when, bool local )
{
    const auto key = mon.pos_abs_sm();
    if( !feeding_range( mon, sm, past_shift( when ) ) ) {
        return false;
    }
    auto found = ranges.find( key );
    const int check = to_turn<int>( calendar::turn );
    if( found == ranges.end() || found->second.checked != check ) {
        const int rate = plant_rate( key, sm );
        if( !rate ) {
            if( found != ranges.end() ) {
                found->second.stock = 0;
                found->second.rate = 0;
            }
            return false;
        }
        range &r = ranges[key];
        r.checked = check;
        if( r.last < 0 ) {
            r.stock = capacity( rate );
            r.last = to_turn<int>( when );
        }
        r.rate = rate;
        r.stock = std::min( r.stock, capacity( rate ) );
        found = ranges.find( key );
    }
    range &r = found->second;
    // A rabbit and a deer do not consume the same share of a meadow.
    const int cost = mon.get_size() <= creature_size::small ? portion / 2 :
                     mon.get_size() >= creature_size::large ? 2 * portion : portion;
    replenish( r, to_turn<int>( when ) );
    if( r.stock - cost < dormant( r.rate, when ) ) {
        return false;
    }
    r.stock -= cost;
    ++r.meals;
    // A visible trace represents an actual meal. Do not debit a second meal.
    if( r.meals % 14 == 0 && r.patches.size() < 4 ) {
        const auto at = mon.pos_abs();
        const auto p = project_remain<coords::sm>( at.xy() ).remainder;
        if( sm.get_ter( p ) == grasses[1] && clear_surface( sm, p ) ) {
            graze( sm, at, when, local );
        }
    }
    return true;
}

// Small prey are a separate finite resource. A lean field supplies one
// portion per summer day. Forest cover supports twice that rate.
static int prey_rate( const tripoint_abs_sm &key )
{
    return biome_at( key ).prey;
}

// Search from the actual tile. Diagonal patches require a connected side;
// walls, fences, vehicles and unsafe ground never become shortcuts.
static std::vector<tripoint_abs_sm> feeding_sites( const tripoint_abs_ms &origin,
        const submap &home, bool past, int reach )
{
    const auto key = project_to<coords::sm>( origin );
    std::vector<tripoint_abs_sm> result;
    struct patch {
        const submap *sm = nullptr;
        bool checked = false;
        bool open = false;
        std::array<bool, SEEX * SEEY> seen{};
    };
    const int radius = ( reach + SEEX - 1 ) / SEEX;
    const int width = radius * 2 + 1;
    std::vector<patch> land( width * width );
    patch &first = land[land.size() / 2];
    first.sm = &home;
    first.open = true;
    first.checked = true;
    first.seen[index( origin )] = true;
    std::vector<std::pair<tripoint_abs_ms, int>> queue;
    queue.reserve( 1 + 2 * reach * ( reach + 1 ) );
    queue.emplace_back( origin, 0 );
    // Bound the list of usable stores as well as the path length. Never
    // cache food levels: different families see the same finite stock.
    for( size_t i = 0; i < queue.size() && result.size() < 24; ++i ) {
        const auto [pos, depth] = queue[i];
        for( const point &d : { point::east, point::west, point::north, point::south } ) {
            const auto at = pos + d;
            const auto dest = project_to<coords::sm>( at );
            const int x = dest.x() - key.x() + radius;
            const int y = dest.y() - key.y() + radius;
            patch &p = land[y * width + x];
            if( !p.checked ) {
                p.checked = true;
                if( !animal_region::active( dest ) ) {
                    p.sm = MAPBUFFER.lookup_submap( dest );
                }
                if( p.sm && !past && p.sm->field_count ) {
                    p.sm = nullptr;
                }
            }
            const int cell = index( at );
            if( !p.sm || p.seen[cell] ) {
                continue;
            }
            p.seen[cell] = true;
            if( !natural_ground( at, *p.sm, past ) ) {
                continue;
            }
            if( !p.open ) {
                if( !corridor( at, *p.sm, past ) ) {
                    continue;
                }
                p.open = true;
                if( plant_rate( dest, *p.sm ) > 0 ) {
                    result.push_back( dest );
                }
            }
            if( depth + 1 < reach ) {
                queue.emplace_back( at, depth + 1 );
            }
        }
    }
    return result;
}

static const std::vector<tripoint_abs_sm> &feeding_range_sites( const monster &mon,
        const submap &home, bool past, std::vector<tripoint_abs_sm> &scratch )
{
    const auto &id = mon.type->id.str();
    const int reach = id == "mon_wolf" || id == "mon_wolf_pup" ? 60 :
                      id == "mon_deer" || id == "mon_deer_fawn" ? 36 : 18;
    if( !cache ) {
        scratch = feeding_sites( mon.pos_abs(), home, past, reach );
        return scratch;
    }
    auto entry = cache->neighbors.try_emplace( std::make_tuple( mon.pos_abs(), past, reach ) );
    if( entry.second ) {
        entry.first->second = feeding_sites( mon.pos_abs(), home, past, reach );
    }
    return entry.first->second;
}

bool supports_family( const monster &mon, const submap &home, time_point when,
                      bool predator, int members )
{
    // The two-week stock check alone cannot distinguish a full but
    // isolated field from a feeding range that can support grown pups.
    const bool wolves = predator && mon.type->id.str() == "mon_wolf";
    int needed = members * 28;
    int productivity = wolves ? prey_rate( mon.pos_abs_sm() ) : 0;
    needed -= food_score( mon.pos_abs_sm(), when, predator );
    const bool extra_range = mon.type->id.str() == "mon_deer" &&
                             10.0 * members > carrying_capacity( mon.pos_abs_sm(), home, when ).forage;
    if( !wolves && !extra_range && needed <= 0 ) {
        return true;
    }
    if( !predator && mon.get_size() < creature_size::large ) {
        return false;
    }
    // Count only reachable surplus, using the same reserve as an actual trip.
    std::vector<tripoint_abs_sm> scratch;
    for( const auto &key : feeding_range_sites( mon, home, past_shift( when ), scratch ) ) {
        const auto it = ranges.find( key );
        const submap *sm = MAPBUFFER.lookup_submap( key );
        if( !sm || ( it != ranges.end() &&
                     ( predator ? it->second.prey_last : it->second.last ) > to_turn<int>( when ) ) ) {
            continue;
        }
        const int rate = predator ? prey_rate( key ) : plant_rate( key, *sm );
        if( wolves && ( past_shift( when ) || !sm->field_count ) ) {
            productivity += rate;
        }
        const int winter = predator ? 0 : dormant( rate, when );
        const int spare = food_score( key, when, predator ) -
                          std::max( 0, capacity( rate ) / 4 - winter ) / portion;
        needed -= std::max( 0, spare );
        if( !wolves && needed <= 0 && ( !extra_range || spare >= 28 ) ) {
            return true;
        }
    }
    if( !wolves || needed > 0 ) {
        return false;
    }
    // Two meals per adult per day plus a 10% margin for other hunters.
    // Compare production only, never credit future meals to today's stock.
    const int year = 4 * to_turns<int>( calendar::season_length() );
    return growth( 0, year, true ) * productivity >= 22LL * year * members;
}

static int prey_cost( const monster &mon )
{
    return mon.type->id.str() == "mon_wolf_pup" ? portion / 2 : portion;
}

bool range_meal( monster &mon, const submap &home, time_point when )
{
    const bool past = past_shift( when );
    const auto kind = animal_needs::inspect( mon ).kind;
    const bool predator = kind == animal_needs::diet::carnivore;
    if( ( !predator && ( kind != animal_needs::diet::herbivore ||
                         ( mon.get_size() < creature_size::large && mon.type->id.str() != "mon_deer_fawn" ) ) ) ||
        !animal_needs::free_wildlife( mon ) || !feeding_range( mon, home, past ) ||
        mon.movement_impaired() || mon.in_sleep_state() ||
        !( predator ? prey_rate( mon.pos_abs_sm() ) : plant_rate( mon.pos_abs_sm(), home ) ) ) {
        return false;
    }
    std::vector<tripoint_abs_sm> scratch;
    const auto &sites = feeding_range_sites( mon, home, past, scratch );
    const int now = to_turn<int>( when );
    // Vary the first hunting ground by day, independent of visits or
    // iteration order. Give depleted neighboring patches time to recover.
    const size_t first = !sites.empty() ? ( now / 86400 ) % sites.size() : 0;
    for( size_t i = 0; i < sites.size(); ++i ) {
        const auto &key = sites[( first + i ) % sites.size()];
        const auto found = ranges.find( key );
        // Independently scheduled patches may already be in the future.
        if( found != ranges.end() && ( predator ? found->second.prey_last : found->second.last ) > now ) {
            continue;
        }
        const submap *sm = MAPBUFFER.lookup_submap( key );
        if( !sm || ( !past && sm->field_count ) ) {
            continue;
        }
        const int rate = predator ? prey_rate( key ) : plant_rate( key, *sm );
        if( !rate ) {
            continue;
        }
        const int cost = predator ? prey_cost( mon ) : 2 * portion;
        const int floor = std::max( capacity( rate ) / 4, predator ? 0 : dormant( rate, when ) );
        range &r = ranges[key];
        int &last = predator ? r.prey_last : r.last;
        int &stock = predator ? r.prey : r.stock;
        const int available = last < 0 ? capacity( rate ) :
                              std::min<int64_t>( capacity( rate ), stock + growth( last, now, predator ) * rate );
        if( available - cost < floor ) {
            continue;
        }
        stock = available - cost;
        last = now;
        if( !predator ) {
            r.rate = rate;
            ++r.meals;
        }
        return true;
    }
    return false;
}

static int available_plant_rate( const tripoint_abs_sm &key )
{
    if( cache ) {
        const auto it = cache->plant_rates.find( key );
        if( it != cache->plant_rates.end() ) {
            return it->second;
        }
    }
    const submap *sm = MAPBUFFER.lookup_submap( key );
    return sm ? plant_rate( key, *sm ) : 0;
}

int food_score( const tripoint_abs_sm &key, time_point when, bool predator )
{
    const int rate = predator ? prey_rate( key ) : available_plant_rate( key );
    if( !rate ) {
        return 0;
    }
    const auto it = ranges.find( key );
    int64_t stock = capacity( rate );
    if( it != ranges.end() ) {
        const range &r = it->second;
        const int last = predator ? r.prey_last : r.last;
        if( last > to_turn<int>( when ) ) {
            return 0;
        }
        if( last >= 0 ) {
            stock = std::min<int64_t>( stock, ( predator ? r.prey : r.stock ) +
                                       growth( last, to_turn<int>( when ), predator ) * rate );
        }
    }
    return static_cast<int>( std::max<int64_t>( 0, stock - ( predator ? 0 :
                             dormant( rate, when ) ) ) / portion );
}

void regional_resources( const tripoint_abs_sm &key, const submap &sm, time_point when,
                         double &vegetation, double &prey, double &quality )
{
    const int plants = plant_rate( key, sm );
    const int animals = prey_rate( key );
    quality = std::min( 1.0, 0.6 + 0.1 * plants );
    // Transfer the complete stock including dormant winter reserves. Food
    // available for immediate consumption is smaller and rounded to meals.
    const auto it = ranges.find( key );
    const auto fraction = [&]( int rate, bool hunting ) {
        if( !rate ) {
            return 0.0;
        }
        if( it == ranges.end() ) {
            return 1.0;
        }
        const range &r = it->second;
        const int last = hunting ? r.prey_last : r.last;
        if( last < 0 ) {
            return 1.0;
        }
        const int stock = hunting ? r.prey : r.stock;
        const int64_t fresh = growth( last, to_turn<int>( when ), hunting ) * rate;
        return std::min( 1.0, static_cast<double>( stock + fresh ) / capacity( rate ) );
    };
    vegetation = fraction( plants, false );
    prey = fraction( animals, true );
}

void settle_region( const tripoint_abs_sm &key, const submap &sm, double vegetation, double prey )
{
    range &r = ranges[key];
    const int now = to_turn<int>( calendar::turn );
    if( r.last <= now ) {
        r.rate = plant_rate( key, sm );
        r.stock = std::lround( capacity( r.rate ) * std::clamp( vegetation, 0.0, 1.0 ) );
        r.last = now;
    }
    if( r.prey_last <= now ) {
        r.prey = std::lround( capacity( prey_rate( key ) ) * std::clamp( prey, 0.0, 1.0 ) );
        r.prey_last = now;
    }
}

bool small_prey( const monster &mon, const submap &sm, time_point when )
{
    const auto key = mon.pos_abs_sm();
    if( !feeding_range( mon, sm, past_shift( when ) ) ) {
        return false;
    }
    const int rate = prey_rate( key );
    if( !rate ) {
        return false;
    }
    range &r = ranges[key];
    const int now = to_turn<int>( when );
    if( r.prey_last > now ) {
        return false;
    }
    if( r.prey_last < 0 ) {
        r.prey = capacity( rate );
    } else {
        r.prey = std::min<int64_t>( capacity( rate ), r.prey + growth( r.prey_last, now, true ) * rate );
    }
    r.prey_last = std::max( r.prey_last, now );
    const int cost = prey_cost( mon );
    if( r.prey < cost ) {
        return false;
    }
    r.prey -= cost;
    return true;
}

bool protected_grass( const tripoint_abs_ms &at )
{
    const auto it = ranges.find( project_to<coords::sm>( at ) );
    return it != ranges.end() && it->second.rate > 0 && it->second.patches.size() >= 8;
}

bool pending( const tripoint_abs_ms &at )
{
    const auto it = ranges.find( project_to<coords::sm>( at ) );
    return it != ranges.end() && it->second.patches.count( index( at ) ) &&
           get_option<bool>( "OFFSCREEN_ANIMAL_NEEDS" );
}

void tick( map &here )
{
    const simulation_performance::scope timing( simulation_performance::phase::animal );
    const int hour = to_turn<int>( calendar::turn ) / 3600;
    if( ranges.empty() || last_tick == hour ) {
        return;
    }
    last_tick = hour;
    const auto origin = here.get_abs_sub();
    for( int y = 0; y < MAPSIZE; ++y ) {
        for( int x = 0; x < MAPSIZE; ++x ) {
            const tripoint_abs_sm key( origin.xy() + point( x, y ), 0 );
            if( ranges.count( key ) ) {
                const auto at = project_to<coords::ms>( key );
                if( here.inbounds( at ) ) {
                    if( submap *sm = MAPBUFFER.lookup_submap( key ) ) {
                        grow( key, *sm, calendar::turn, true );
                    }
                }
            }
        }
    }
}

int prey_stock( const tripoint_abs_sm &key )
{
    const auto it = ranges.find( key );
    return it == ranges.end() ? 0 : it->second.prey / portion;
}

observation inspect( const tripoint_abs_sm &key )
{
    const auto found = ranges.find( key );
    if( found == ranges.end() ) {
        return {};
    }
    const range &r = found->second;
    return { r.stock / portion, capacity( r.rate ) / portion, r.meals,
             static_cast<int>( r.patches.size() ), r.restored,
             std::min( r.stock, dormant( r.rate, time_point( std::max( r.last, 0 ) ) ) ) / portion };
}

void clear()
{
    ranges.clear();
    last_tick = -1;
}

void save( JsonOut &out )
{
    out.member( "animal_ranges" );
    out.start_array();
    for( const auto &[key, r] : ranges ) {
        out.start_object();
        out.member( "pos", key );
        out.member( "stock", r.stock );
        out.member( "prey", r.prey );
        out.member( "prey_last", r.prey_last );
        out.member( "rate", r.rate );
        out.member( "last", r.last );
        out.member( "meals", r.meals );
        out.member( "restored", r.restored );
        out.member( "grass" );
        out.start_array();
        for( const auto &[cell, p] : r.patches ) {
            out.write( std::array<int, 5>{ cell, p.level, p.original, p.since, p.credit } );
        }
        out.end_array();
        out.end_object();
    }
    out.end_array();
}

void load( const JsonObject &obj )
{
    for( JsonObject entry : obj.get_array( "animal_ranges" ) ) {
        tripoint_abs_sm pos;
        entry.read( "pos", pos );
        range &r = ranges[pos];
        r.rate = std::clamp( entry.get_int( "rate" ), 0, 4 );
        r.stock = std::clamp( entry.get_int( "stock" ), 0, capacity( r.rate ) );
        r.last = std::max( -1, entry.get_int( "last" ) );
        r.prey = std::clamp( entry.get_int( "prey", 0 ), 0, capacity( 2 ) );
        r.prey_last = std::max( -1, entry.get_int( "prey_last", -1 ) );
        r.meals = entry.get_int( "meals" );
        r.restored = entry.get_int( "restored" );
        for( JsonArray row : entry.get_array( "grass" ) ) {
            const int cell = row.get_int( 0 );
            const int level = row.get_int( 1 );
            const int original = row.get_int( 2 );
            if( cell >= 0 && cell < SEEX * SEEY && level >= 0 && level < original && original <= 3 ) {
                r.patches[cell] = { level, original, std::max( 0, row.get_int( 3 ) ),
                                    std::clamp( row.get_int( 4 ), 0, stage - 1 ) };
            }
        }
    }
}
} // namespace animal_habitat
