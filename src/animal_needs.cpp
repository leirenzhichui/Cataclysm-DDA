#include "animal_needs.h"
#include "automation_ecology.h"
#include "animal_habitat.h"
#include "animal_population.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <queue>
#include <string>

#include "automation_telemetry.h"
#include "character.h"
#include "creature_tracker.h"
#include "field.h"
#include "flag.h"
#include "game.h"
#include "item.h"
#include "itype.h"
#include "json.h"
#include "map.h"
#include "map_scale_constants.h"
#include "mapdata.h"
#include "mapbuffer.h"
#include "math_parser_diag_value.h"
#include "monster.h"
#include "mtype.h"
#include "offscreen_events.h"
#include "offscreen_history.h"
#include "options.h"
#include "point.h"
#include "submap.h"
#include "trap.h"
#include "type_id.h"
#include "vehicle.h"

namespace animal_needs
{
namespace
{
constexpr int shift = 6 * 3600;
constexpr int search = 600;
constexpr char phase[] = "__animal_seconds";
constexpr char stomach[] = "__animal_meals";
constexpr char fat[] = "__animal_reserve";
constexpr char stamp[] = "__animal_local";
constexpr char wild_meals[] = "__animal_wild_meals";
constexpr char bitten[] = "__animal_eaten";
const species_id mammal( "MAMMAL" );
const species_id bird( "BIRD" );
const material_id flesh( "flesh" );
const material_id veggy( "veggy" );
const efftype_id tied( "tied" );
const efftype_id ridden( "ridden" );
const efftype_id harness( "harnessed" );

int read( const monster &mon, const char *key, int fallback )
{
    const diag_value *v = mon.maybe_get_value( key );
    return v && v->is_dbl() && v->dbl() >= 0 && v->dbl() <= 2147483647 ? static_cast<int>( v->dbl() ) :
           fallback;
}

int capacity( const monster &mon )
{
    return mon.get_size() <= creature_size::small ? 12 : mon.get_size() >= creature_size::large ? 36 : 24;
}

diet classify( const monster &mon )
{
    if( !mon.has_flag( mon_flag_ANIMAL ) || mon.is_hallucination() || !mon.mission_ids.empty() ||
        mon.has_flag( mon_flag_AQUATIC ) || mon.has_flag( mon_flag_NO_BREATHE ) ||
        !( mon.in_species( mammal ) || mon.in_species( bird ) ) || !mon.made_of( flesh ) ||
        !get_option<bool>( "OFFSCREEN_ANIMAL_NEEDS" ) ) {
        return diet::none;
    }
    const std::string &family = mon.type->default_faction.str();
    const auto &actions = mon.type->special_attacks;
    if( family == "wolf" || family == "big_cat" || family == "cat" || family == "coyote" ||
        family == "fox" || family == "weasel" || family == "ferret" ) {
        return diet::carnivore;
    }
    if( family == "pig" || family == "bear" || family == "dog" || family == "dog_small" ||
        actions.count( "EAT_FOOD" ) || mon.type->petfood.food.count( "BIRDFOOD" ) ) {
        return diet::omnivore;
    }
    if( actions.count( "GRAZE" ) || actions.count( "BROWSE" ) || actions.count( "EAT_CROP" ) ||
        family == "herbivore" || family == "herbivore_domestic" ) {
        return diet::herbivore;
    }
    return actions.count( "EAT_CARRION" ) ? diet::carnivore : diet::none;
}

void event( const monster &mon, const std::string &effect, const std::string &text, time_point when )
{
    if( automation::telemetry::recording() ) {
        const status info = inspect( mon );
        automation::telemetry::emit( "linked", mon.get_name() + " " + text + " · 饱腹 " +
                                     std::to_string( info.fullness ) + "% · 储能 " +
                                     std::to_string( info.reserve ) + "%", [&]( JsonOut &out ) {
            out.member( "effect", effect );
            if( effect == "animal_old_age" || effect == "animal_birth" || effect == "animal_mature" ) {
                const diag_value *id = mon.maybe_get_value( "__offscreen_identity" );
                if( id && id->is_str() ) {
                    out.member( "actor", id->str() );
                }
                out.member( "generation", read( mon, "__eco_generation", 0 ) );
                out.member( "species", mon.type->id.str() );
            }
            out.member( "occurred", to_turn<int>( when ) );
            out.member( "from", mon.pos_abs() );
            out.member( "fullness", info.fullness );
            out.member( "reserve", info.reserve );
        } );
    }
}

void meal( monster &mon, time_point when, const std::string &effect, const std::string &food )
{
    const int limit = capacity( mon );
    mon.set_value( stomach, std::min( 4, read( mon, stomach, 4 ) + 2 ) );
    mon.set_value( fat, std::min( limit, read( mon, fat, limit ) + 1 ) );
    if( !effect.empty() ) {
        event( mon, effect, food, when );
    }
}

bool hungry( const monster &mon )
{
    return read( mon, stomach, 4 ) <= 2;
}

bool restricted( const monster &mon )
{
    return mon.has_flag( mon_flag_IMMOBILE ) || mon.has_effect( tied ) ||
           mon.has_effect( harness ) || mon.has_effect( ridden );
}

// A meal is one actual serving. Avoid containers, tagged goods, unsafe food
// and the player supply pile. Loose matching animal feed is intentional.
bool edible( const monster &mon, const item &it, const tripoint_abs_ms &p, time_point when, bool local )
{
    if( it.is_favorite || it.mission_id >= 0 || it.has_var( "name" ) || it.has_var( "item_label" ) ||
        it.is_relic() || it.has_flag( flag_MISSION_ITEM ) || it.has_flag( flag_NO_DROP ) ||
        !it.get_owner().is_null() || !it.get_old_owner().is_null() || it.birthday() > when ||
        it.poison || it.rotten() || it.is_frozen_liquid() ||
        ( it.goes_bad() && when - it.birthday() >= it.get_shelf_life() ) ) {
        return false;
    }
    const diet kind = classify( mon );
    if( it.is_corpse() ) {
        const mtype *body = it.get_mtype();
        return kind != diet::herbivore && body && body->has_flag( mon_flag_ANIMAL ) &&
               ( body->in_species( mammal ) || body->in_species( bird ) ) &&
               body->default_faction != mon.type->default_faction && !it.can_revive() &&
               it.damage() < it.max_damage() && it.made_of( flesh );
    }
    if( !it.is_food() || it.count() <= 0 || !it.all_items_ptr().empty() ) {
        return false;
    }
    const auto &food = *it.get_comestible();
    for( const std::string &category : food.petfood ) {
        if( mon.type->petfood.food.count( category ) ) {
            return true;
        }
    }
    // Some valid feed (e.g. dry grain) is inedible to humans.
    if( it.is_seed() || it.has_flag( flag_INEDIBLE ) || !food.petfood.empty() ||
        it.type->has_use() || food.stim || !food.addictions.empty() ||
        ( !local && !offscreen::history::original_food( it, p ) ) ) {
        return false;
    }
    return ( kind != diet::carnivore && it.made_of( veggy ) ) ||
           ( kind != diet::herbivore && it.made_of( flesh ) );
}

struct source {
    item *food = nullptr;
    bool grass = false;
};

source inspect_tile( monster &mon, submap &sm, const point_sm_ms &pt, const tripoint_abs_ms &pos,
                     time_point when, bool local )
{
    for( item &it : sm.get_items( pt ) ) {
        if( edible( mon, it, pos, when, local ) ) {
            return { &it, false };
        }
    }
    const ter_t &ter = sm.get_ter( pt ).obj();
    if( ( classify( mon ) == diet::herbivore || mon.in_species( bird ) ||
          mon.type->special_attacks.count( "GRAZE" ) ) &&
        ter.has_flag( ter_furn_flag::TFLAG_GRAZABLE ) &&
        !ter.has_flag( ter_furn_flag::TFLAG_GRAZER_INEDIBLE ) &&
        !ter.transforms_into.is_null() && ter.transforms_into != ter.id &&
        !animal_habitat::protected_grass( pos ) ) {
        return { nullptr, true };
    }
    return {};
}

// Return the first step to reachable food, never a teleport. The live
// map owns item bookkeeping, a remote submap never calls live-map iuse.
std::optional<tripoint_abs_ms> forage( monster &mon, submap *remote,
        const std::set<tripoint_abs_ms> *occupied, time_point when, bool walk )
{
    const auto start = mon.pos_abs();
    const bool local = !remote;
    if( !local && ( !remote->vehicles.empty() || !remote->partial_constructions.empty() ) ) {
        return std::nullopt;
    }
    // A carnivore at half fullness still checks for carrion before falling
    // back on small prey. An empty submap cannot reward a path search.
    if( remote && classify( mon ) == diet::carnivore && !mon.in_species( bird ) &&
        !mon.type->special_attacks.count( "GRAZE" ) ) {
        if( !animal_habitat::has_loose_items( *remote ) ) {
            return std::nullopt;
        }
    }
    struct node {
        tripoint_abs_ms pos;
        tripoint_abs_ms first;
        int depth;
    };
    std::queue<node> queue;
    std::set<tripoint_abs_ms> seen{ start };
    queue.push( { start, start, 0 } );
    const int reach = walk && !restricted( mon ) && !mon.is_pet() && !mon.movement_impaired() ? 6 : 1;
    while( !queue.empty() ) {
        const node cur = queue.front();
        queue.pop();
        const auto pt = project_remain<coords::sm>( cur.pos.xy() ).remainder;
        submap *sm = remote;
        if( local ) {
            map &here = get_map();
            if( !here.inbounds( cur.pos ) || here.veh_at( here.get_bub( cur.pos ) ) ||
                ( cur.depth && get_creature_tracker().creature_at<Creature>( cur.pos ) ) ) {
                continue;
            }
            sm = MAPBUFFER.lookup_submap( project_to<coords::sm>( cur.pos ) );
        } else if( project_to<coords::sm>( cur.pos ) != mon.pos_abs_sm() ||
                   ( cur.depth && occupied->count( cur.pos ) ) ) {
            continue;
        }
        if( !sm || sm->get_ter( pt )->movecost <= 0 || sm->get_furn( pt ) != furn_str_id::NULL_ID() ||
            sm->get_trap( pt ) != tr_null || sm->get_field( pt ).field_count() ||
            sm->get_ter( pt )->has_flag( ter_furn_flag::TFLAG_DEEP_WATER ) ||
            sm->get_ter( pt )->has_flag( ter_furn_flag::TFLAG_NO_FLOOR ) ) {
            continue;
        }
        source src = inspect_tile( mon, *sm, pt, cur.pos, when, local );
        if( src.food || src.grass ) {
            if( cur.depth > 1 ) {
                return cur.first;
            }
            if( src.grass ) {
                if( !animal_habitat::graze( *sm, cur.pos, when, local ) ) {
                    continue;
                }
                meal( mon, when, "grazed", "吃草" );
            } else {
                item &food = *src.food;
                const bool carrion = food.is_corpse();
                if( carrion ) {
                    if( classify( mon ) == diet::carnivore ) {
                        automation::ecology::event( mon, "predator_carrion" );
                    }
                    food.mod_damage( 1000 );
                } else if( food.count_by_charges() && food.charges > 1 ) {
                    --food.charges;
                } else if( local ) {
                    get_map().i_rem( get_map().get_bub( cur.pos ), &food );
                } else {
                    sm->update_lum_rem( pt, food );
                    auto &pile = sm->get_items( pt );
                    pile.erase( pile.get_iterator_from_pointer( &food ) );
                }
                meal( mon, when, carrion ? "scavenged" : "animal_food", carrion ? "啃食残骸" : "进食" );
            }
            return start;
        }
        if( cur.depth < reach ) {
            for( const point &dir : { point::north, point::east, point::south, point::west } ) {
                const auto to = cur.pos + dir;
                if( seen.insert( to ).second ) {
                    queue.push( { to, cur.depth ? cur.first : to, cur.depth + 1 } );
                }
            }
        }
    }
    return std::nullopt;
}

bool wild( const monster &mon )
{
    return !restricted( mon ) && !mon.is_pet() && mon.friendly == 0 &&
           mon.type->default_faction.str() != "herbivore_domestic";
}

std::optional<tripoint_abs_ms> migration( monster &mon, time_point when,
        const std::function<bool( const tripoint_abs_ms & )> &allowed )
{
    if( !wild( mon ) || mon.movement_impaired() || mon.posz() != 0 || read( mon, stomach, 4 ) > 1 ) {
        return std::nullopt;
    }
    // Search within one submap. Only the first step of a route survives the
    // search, so a new fence, fire or occupant can stop the next step.
    struct node {
        tripoint_abs_ms pos;
        tripoint_abs_ms first;
        int distance;
    };
    const auto origin = mon.pos_abs_sm();
    std::queue<node> pending;
    pending.push( { mon.pos_abs(), mon.pos_abs(), 0 } );
    std::set<tripoint_abs_ms> seen{ mon.pos_abs() };
    std::set<tripoint_abs_sm> scored;
    std::optional<tripoint_abs_ms> best;
    int score = 0;
    while( !pending.empty() ) {
        const node cur = pending.front();
        pending.pop();
        for( const point &d : { point::east, point::west, point::north, point::south } ) {
            const auto next = cur.pos + d;
            const auto key = project_to<coords::sm>( next );
            if( scored.count( key ) || !seen.insert( next ).second || !allowed( next ) ) {
                continue;
            }
            const submap *sm = MAPBUFFER.lookup_submap( key );
            if( !sm || !animal_habitat::natural_step( next, *sm ) ) {
                continue;
            }
            const auto first = cur.distance ? cur.first : next;
            if( key == origin ) {
                if( cur.distance < 17 ) {
                    pending.push( { next, first, cur.distance + 1 } );
                }
            } else if( animal_habitat::suitable_site( next, *sm ) ) {
                scored.insert( key );
                const int food = animal_habitat::food_score( key, when, classify( mon ) == diet::carnivore );
                const int value = std::min( food, 100 ) * 2 - cur.distance;
                if( food >= 4 && value > score ) {
                    score = value;
                    best = first;
                }
            }
        }
    }
    return best;
}

bool natural_meal( monster &mon, submap &sm, time_point when, bool local )
{
    animal_habitat::grow( mon.pos_abs_sm(), sm, when, local );
    if( classify( mon ) == diet::carnivore ) {
        if( !wild( mon ) || read( mon, stomach, 4 ) > 1 ) {
            return false;
        }
        const bool nearby = animal_habitat::small_prey( mon, sm, when );
        if( !nearby && !animal_habitat::range_meal( mon, sm, when ) ) {
            return false;
        }
        automation::ecology::event( mon, nearby ? "predator_local" : "predator_range" );
        const int eaten = read( mon, "__eco_prey", 0 ) + 1;
        mon.set_value( "__eco_prey", eaten );
        meal( mon, when, eaten == 1 || eaten % 100 == 0 ? "small_prey" : "", "捕食小型猎物" );
        return true;
    }
    if( restricted( mon ) ) {
        return false;
    }
    if( !animal_habitat::feed( mon, sm, when, local ) &&
        !animal_habitat::range_meal( mon, sm, when ) ) {
        return false;
    }
    const int eaten = read( mon, wild_meals, 0 ) + 1;
    mon.set_value( wild_meals, eaten );
    // Record the first meal and each hundredth. Keep the exact count on the animal.
    meal( mon, when, eaten == 1 || eaten % 100 == 0 ? "wild_food" : "", "采食天然食物" );
    return true;
}

bool digest( monster &mon, time_point end )
{
    const int meals = read( mon, stomach, 4 );
    if( meals > 0 ) {
        mon.set_value( stomach, meals - 1 );
        if( meals == 3 && !mon.maybe_get_value( wild_meals ) &&
            !mon.maybe_get_value( "__eco_prey" ) ) {
            event( mon, "animal_hungry", "开始觅食", end );
        }
    } else {
        const int reserve = std::min( capacity( mon ), read( mon, fat, capacity( mon ) ) );
        mon.set_value( fat, std::max( 0, reserve - 1 ) );
        if( reserve <= 1 ) {
            automation::ecology::event( mon, "starved" );
            event( mon, "animal_starved", "断粮，储能耗尽", end );
            offscreen::record_death( mon, end );
            return false;
        }
    }
    return true;
}
} // namespace

totals history( const monster &mon )
{
    return { read( mon, "__eco_moves", 0 ), read( mon, "__eco_births", 0 ),
             read( mon, "__eco_prey", 0 ) };
}

int natural_meals( const monster &mon )
{
    return read( mon, wild_meals, 0 );
}

status inspect( const monster &mon )
{
    const diet kind = classify( mon );
    if( kind == diet::none ) {
        return {};
    }
    const int limit = capacity( mon );
    return { kind, 25 * std::min( read( mon, stomach, 4 ), 4 ),
             100 * std::min( read( mon, fat, limit ), limit ) / limit };
}

bool managed( const monster &mon )
{
    return classify( mon ) != diet::none;
}

bool potential_prey( const monster &hunter, const monster &prey )
{
    return hunter.has_flag( mon_flag_ANIMAL ) && prey.has_flag( mon_flag_ANIMAL ) &&
           &hunter != &prey && hunter.friendly == 0 && prey.friendly == 0 &&
           hunter.get_size() >= prey.get_size() && hunter.type->melee_dice > 0 &&
           classify( hunter ) == diet::carnivore && classify( prey ) == diet::herbivore &&
           !restricted( hunter ) && !hunter.is_pet() && !prey.is_pet();
}

bool hunting( const monster &hunter, const monster &prey )
{
    return hungry( hunter ) && potential_prey( hunter, prey );
}

void fed( monster &mon, time_point when )
{
    if( managed( mon ) ) {
        meal( mon, when, "animal_fed", "投喂或采食" );
    }
}

void kill( monster &hunter, monster &prey, time_point when )
{
    if( !hunter.is_dead() && hunting( hunter, prey ) && !prey.maybe_get_value( bitten ) ) {
        automation::ecology::event( prey, "hunted" );
        automation::ecology::event( hunter, "predator_kill" );
        prey.set_value( bitten, 1 );
        meal( hunter, when, "hunted", "捕食了" + prey.get_name() );
    }
}

void remains( const monster &mon, item &corpse )
{
    if( mon.maybe_get_value( bitten ) ) {
        corpse.mod_damage( 1000 );
    }
}

bool free_wildlife( const monster &mon )
{
    return managed( mon ) && wild( mon );
}

void arrive( monster &mon )
{
    if( managed( mon ) ) {
        animal_population::observe( mon );
        mon.set_value( stamp, to_turn<int>( calendar::turn ) );
    }
}

void crossed( monster &mon, tripoint_abs_sm from, time_point when )
{
    if( mon.pos_abs_sm() != from ) {
        mon.set_value( "__eco_moves", read( mon, "__eco_moves", 0 ) + 1 );
        event( mon, "animal_migration", "缺粮迁往邻区 " + from.to_string() + " → " +
               mon.pos_abs_sm().to_string(), when );
    }
}

bool controls_birth( const monster &mon )
{
    const auto &t = *mon.type;
    return t.reproduces && t.baby_timer && *t.baby_timer > 0_seconds &&
           !t.baby_type.baby_monster.is_null() && t.baby_type.baby_monster.is_valid() &&
           !mon.has_flag( mon_flag_NO_BREED ) && managed( mon ) && wild( mon );
}

bool juvenile( const monster &mon )
{
    return mon.maybe_get_value( "__eco_age" ) && managed( mon );
}

// One unit is a completed digestion interval, not a calendar timestamp.
// This also freezes the clock when simulation is disabled or an animal is tamed.
static int lifespan( monster &mon, bool newborn )
{
    const std::string &id = mon.type->id.str();
    int low;
    int high;
    if( id == "mon_deer" || id == "mon_deer_fawn" ) {
        low = 10;
        high = 18;
    } else if( id == "mon_wolf" || id == "mon_wolf_pup" ) {
        low = 8;
        high = 14;
    } else if( id == "mon_wild_rabbit" || id == "mon_wild_rabbit_baby" ) {
        low = 3;
        high = 6;
    } else if( id == "mon_squirrel" || id == "mon_squirrel_red" ) {
        low = 5;
        high = 10;
    } else if( id == "mon_crow" || id == "mon_crow_chick" ) {
        low = 9;
        high = 16;
    } else {
        return 0;
    }
    // Reproducible for the same individual, independent of visit frequency
    // and the global RNG. Existing adults enter at different life stages.
    uint32_t draw = 2166136261U;
    for( unsigned char ch : offscreen::identity( mon ) ) {
        draw = ( draw ^ ch ) * 16777619U;
    }
    const int days = low * 364 + draw % ( ( high - low ) * 364 + 1 );
    const int elapsed = newborn || mon.type->age_grow > 0 ? 0 : ( draw >> 16 ) % ( days / 2 );
    return ( days - elapsed ) * 4;
}

static bool age_wildlife( monster &mon, time_point when )
{
    int life = read( mon, "__eco_life", -1 );
    if( life == 0 || !wild( mon ) ) {
        return true;
    }
    if( life < 0 ) {
        life = lifespan( mon, false );
        if( !life ) {
            mon.set_value( "__eco_life", 0 );
            return true;
        }
    }
    if( life > 1 ) {
        mon.set_value( "__eco_life", life - 1 );
        return true;
    }
    mon.remove_value( "__eco_due" );
    automation::ecology::event( mon, "old_age" );
    event( mon, "animal_old_age", "寿终，自然死亡", when );
    offscreen::record_death( mon, when );
    return false;
}

static void lifecycle( monster &mon, time_point when )
{
    if( juvenile( mon ) ) {
        const int age = read( mon, "__eco_age", 0 ) + 1;
        if( age >= 4 * mon.type->age_grow ) {
            if( mon.type->upgrade_into && mon.type->upgrade_into.is_valid() ) {
                automation::ecology::event( mon, "juvenile_matured" );
                mon.remove_value( "__eco_age" );
                mon.poly( mon.type->upgrade_into );
                event( mon, "animal_mature", "幼崽长成", when );
            }
        } else {
            mon.set_value( "__eco_age", age );
        }
    } else if( controls_birth( mon ) ) {
        const int cycle = read( mon, "__eco_cycle", 0 ) + shift;
        const int interval = to_turns<int>( *mon.type->baby_timer );
        mon.set_value( "__eco_cycle", cycle % interval );
        if( cycle >= interval ) {
            mon.set_value( "__eco_due", to_turn<int>( when ) );
        }
    }
}

static bool nourished( const monster &mon )
{
    const status s = inspect( mon );
    return !mon.is_dead() && mon.get_hp() * 2 >= mon.get_hp_max() &&
           s.fullness >= 50 && s.reserve >= 75 && wild( mon );
}

// A small family can separate while foraging. Search inside one patch
// only, along natural ground, without treating a fence as a meeting place.
static bool can_meet( const monster &parent, const monster &mate, const submap &sm )
{
    const auto origin = parent.pos_abs();
    const auto goal = mate.pos_abs();
    if( !animal_habitat::natural_step( origin, sm ) || !animal_habitat::natural_step( goal, sm ) ) {
        return false;
    }
    const auto key = parent.pos_abs_sm();
    std::queue<std::pair<tripoint_abs_ms, int>> pending;
    std::set<tripoint_abs_ms> seen{ origin };
    pending.emplace( origin, 0 );
    while( !pending.empty() ) {
        const auto [pos, depth] = pending.front();
        pending.pop();
        for( const point &d : { point::east, point::west, point::south, point::north } ) {
            const auto next = pos + d;
            if( next == goal ) {
                return true;
            }
            if( depth < 7 && project_to<coords::sm>( next ) == key &&
                seen.insert( next ).second && animal_habitat::natural_step( next, sm ) ) {
                pending.emplace( next, depth + 1 );
            }
        }
    }
    return false;
}

std::optional<tripoint_abs_ms> nest( monster &mon, time_point when, const submap &sm,
                                    const std::vector<monster *> &neighbors,
                                    const std::set<tripoint_abs_ms> &occupied )
{
    if( !mon.maybe_get_value( "__eco_due" ) ) {
        return std::nullopt;
    }
    const time_point due( read( mon, "__eco_due", 0 ) );
    mon.remove_value( "__eco_due" );
    // A skipped interval is not a backlog of births to replay on arrival.
    if( when < due || when - due >= 6_hours || !controls_birth( mon ) || !nourished( mon ) ||
        !animal_habitat::open_range( mon, sm ) ) {
        return std::nullopt;
    }
    const auto season = season_of_year( when );
    bool seasonal = false;
    bool matches = false;
    for( const auto &flag : mon.type->baby_flags ) {
        seasonal |= flag == "SPRING" || flag == "SUMMER" || flag == "AUTUMN" || flag == "WINTER";
        matches |= ( flag == "SPRING" && season == SPRING ) || ( flag == "SUMMER" && season == SUMMER ) ||
                   ( flag == "AUTUMN" && season == AUTUMN ) || ( flag == "WINTER" && season == WINTER );
    }
    if( seasonal ? !matches : season == WINTER ) {
        // A 365-day interval and a 364-day year can otherwise lock a pair
        // out of spring for a lifetime. Wait for the next open season.
        const int interval = to_turns<int>( *mon.type->baby_timer );
        mon.set_value( "__eco_cycle", std::max( 0, interval - to_turns<int>( 7_days ) ) );
        return std::nullopt;
    }
    const auto key = mon.pos_abs_sm();
    int count = 0;
    bool mate = false;
    // Let a healthy adult trio raise a replacement before the first
    // parent dies. Never give the extra slot to a second simultaneous litter.
    bool replacement = mon.type->id.str() == "mon_deer" || mon.type->id.str() == "mon_wolf";
    for( const monster *other : neighbors ) {
        if( other->pos_abs_sm() == key && !other->is_dead() && managed( *other ) ) {
            ++count;
            replacement &= other->type == mon.type && !juvenile( *other ) && nourished( *other );
            if( other != &mon && other->type == mon.type && controls_birth( *other ) &&
                nourished( *other ) && can_meet( mon, *other, sm ) &&
                animal_habitat::open_range( *other, sm ) ) {
                mate = true;
            }
        }
    }
    const bool predator = classify( mon ) == diet::carnivore;
    if( !mate || count >= ( replacement ? 4 : 3 ) ||
        !animal_habitat::supports_family( mon, sm, when, predator, count + 1 ) ) {
        return std::nullopt;
    }
    for( const point &d : { point::east, point::west, point::south, point::north } ) {
        const auto pos = mon.pos_abs() + d;
        if( project_to<coords::sm>( pos ) == key && !occupied.count( pos ) &&
            animal_habitat::natural_step( pos, sm ) ) {
            return pos;
        }
    }
    return std::nullopt;
}

void born( monster &parent, monster &child, time_point when )
{
    if( child.type->age_grow > 0 && child.type->upgrade_into ) {
        child.set_value( "__eco_age", 0 );
    }
    child.set_value( "__eco_parent", offscreen::identity( parent ) );
    child.set_value( "__eco_generation", read( parent, "__eco_generation", 0 ) + 1 );
    offscreen::identity( child );
    child.set_value( "__eco_life", lifespan( child, true ) );
    parent.set_value( "__eco_births", read( parent, "__eco_births", 0 ) + 1 );
    parent.set_value( stomach, read( parent, stomach, 4 ) - 1 );
    automation::ecology::event( child, "birth" );
    event( parent, "animal_birth", "产下 " + child.get_name(), when );
}

static void local_shift( monster &mon, time_point when )
{
    if( !digest( mon, when ) || !age_wildlife( mon, when ) ) {
        mon.set_hp( 0 );
        return;
    }
    lifecycle( mon, when );
    if( hungry( mon ) ) {
        submap *sm = MAPBUFFER.lookup_submap( mon.pos_abs_sm() );
        if( !sm || !natural_meal( mon, *sm, when, true ) ) {
            // A stationary wolf checks only its tile and four neighbors.
            // Skip the search when all five lie in the same empty submap.
            if( sm && calendar::turn - when >= 6_hours && mon.type->default_faction.str() == "wolf" &&
                !mon.type->special_attacks.count( "GRAZE" ) && !mon.in_species( bird ) ) {
                const auto p = project_remain<coords::sm>( mon.pos_abs().xy() ).remainder;
                if( p.x() > 0 && p.x() < SEEX - 1 && p.y() > 0 && p.y() < SEEY - 1 &&
                    !animal_habitat::has_loose_items( *sm ) ) {
                    return;
                }
            }
            forage( mon, nullptr, nullptr, when, false );
        }
    }
}

static void local_until( time_point until )
{
    // Resolve shared food chronologically even after a long calendar jump.
    // Do not run a whole year's worth of meals for the first animal first.
    std::map<int, std::vector<monster *>> schedule;
    const int now = to_turn<int>( until );
    const auto enqueue = [&]( monster &mon, int next ) {
        if( next <= now && !mon.is_dead() ) {
            schedule[next].push_back( &mon );
        }
    };
    for( monster &mon : g->all_monsters() ) {
        if( mon.has_flag( mon_flag_ANIMAL ) && mon.maybe_get_value( stamp ) && managed( mon ) ) {
            enqueue( mon, read( mon, stamp, now ) + shift - read( mon, phase, 0 ) % shift );
        }
    }
    const animal_habitat::scoped_survey survey( !schedule.empty() &&
            now - schedule.begin()->first >= shift );
    while( !schedule.empty() ) {
        const int at = schedule.begin()->first;
        const time_point when( at );
        auto group = std::move( schedule.begin()->second );
        schedule.erase( schedule.begin() );
        for( monster *mon : group ) {
            mon->set_value( stamp, at );
            mon->set_value( phase, 0 );
            local_shift( *mon, when );
            enqueue( *mon, at + shift );
        }
        for( monster *parent : group ) {
            if( !parent->maybe_get_value( "__eco_due" ) || parent->is_dead() ) {
                continue;
            }
            submap *sm = MAPBUFFER.lookup_submap( parent->pos_abs_sm() );
            if( !sm ) {
                continue;
            }
            std::vector<monster *> neighbors;
            std::set<tripoint_abs_ms> occupied;
            for( monster &mon : g->all_monsters() ) {
                if( !mon.is_dead() && mon.pos_abs_sm() == parent->pos_abs_sm() ) {
                    neighbors.push_back( &mon );
                    occupied.insert( mon.pos_abs() );
                }
            }
            const auto pos = nest( *parent, when, *sm, neighbors, occupied );
            if( pos && !get_creature_tracker().creature_at<Creature>( *pos ) ) {
                if( monster *baby = g->place_critter_at( parent->type->baby_type.baby_monster,
                                    get_map().get_bub( *pos ) ) ) {
                    born( *parent, *baby, when );
                    if( managed( *baby ) ) {
                        baby->set_value( stamp, at );
                        enqueue( *baby, at + shift );
                    }
                }
            }
        }
    }
}

void local_population()
{
    time_point first = calendar::turn;
    for( monster &mon : g->all_monsters() ) {
        if( mon.has_flag( mon_flag_ANIMAL ) && mon.maybe_get_value( stamp ) && managed( mon ) ) {
            first = std::min( first, time_point( read( mon, stamp, 0 ) ) );
        }
    }
    for( time_point at : animal_population::checkpoints( first ) ) {
        local_until( at );
        animal_population::tick_at( get_map(), at );
    }
    local_until( calendar::turn );
}

void local_turn( monster &mon, bool leaving )
{
    if( mon.is_dead() || !mon.has_flag( mon_flag_ANIMAL ) ) {
        return;
    }
    if( !managed( mon ) ) {
        if( mon.maybe_get_value( stamp ) ) {
            mon.remove_value( stamp );
        }
        return;
    }
    const int now = to_turn<int>( calendar::turn );
    const int last = read( mon, stamp, now );
    if( now < last || !mon.maybe_get_value( stamp ) ) {
        arrive( mon );
        return;
    }
    int elapsed = now - last;
    // Keep the fractional shift across saves and local/remote handoffs.
    const int previous = read( mon, phase, 0 ) % shift;
    if( !leaving && elapsed + previous < shift ) {
        return;
    }
    elapsed += previous;
    mon.set_value( stamp, now );
    mon.set_value( phase, elapsed % shift );
    const animal_habitat::scoped_survey survey( elapsed >= 2 * shift );
    while( elapsed >= shift ) {
        elapsed -= shift;
        local_shift( mon, time_point( now - elapsed ) );
        if( mon.is_dead() ) {
            return;
        }
    }
}

bool local_move( monster &mon )
{
    if( !mon.has_flag( mon_flag_ANIMAL ) || !hungry( mon ) || !managed( mon ) ||
        restricted( mon ) || mon.in_sleep_state() ) {
        return false;
    }
    map &here = get_map();
    if( classify( mon ) == diet::carnivore && mon.friendly == 0 ) {
        monster *best = nullptr;
        int distance = 7;
        for( monster &other : g->all_monsters() ) {
            if( other.posz() != mon.posz() || other.is_dead() ) {
                continue;
            }
            const int d = rl_dist( mon.pos_abs(), other.pos_abs() );
            if( d < distance && potential_prey( mon, other ) && mon.sees( here, other ) ) {
                distance = d;
                best = &other;
            }
        }
        if( best ) {
            if( mon.is_adjacent( best, true ) ) {
                mon.melee_attack( *best );
                return true;
            }
            for( const tripoint_bub_ms &to : here.points_in_radius( mon.pos_bub(), 1 ) ) {
                if( rl_dist( to, best->pos_bub() ) < distance && !here.veh_at( to ) &&
                    !get_creature_tracker().creature_at<Creature>( to ) && mon.can_move_to( to ) &&
                    mon.move_to( to ) ) {
                    return true;
                }
            }
        }
    }
    const auto route = migration( mon, calendar::turn, [&]( const tripoint_abs_ms &p ) {
        return here.inbounds( p ) && !get_creature_tracker().creature_at<Creature>( p );
    } );
    if( route ) {
        const auto from = mon.pos_abs_sm();
        const auto dest = here.get_bub( *route );
        if( mon.can_move_to( dest ) && mon.move_to( dest ) ) {
            crossed( mon, from, calendar::turn );
            // A fast animal can take several steps per turn. Settle the
            // destination meal before its next move, not six hours later.
            if( mon.pos_abs_sm() != from ) {
                if( submap *sm = MAPBUFFER.lookup_submap( mon.pos_abs_sm() ) ) {
                    natural_meal( mon, *sm, calendar::turn, true );
                }
            }
            return true;
        }
    }
    if( !calendar::once_every( 5_seconds ) ) {
        return false;
    }
    const auto step = forage( mon, nullptr, nullptr, calendar::turn, true );
    if( !step ) {
        return false;
    }
    if( *step == mon.pos_abs() ) {
        mon.mod_moves( -100 );
        return true;
    }
    const auto dest = here.get_bub( *step );
    return mon.can_move_to( dest ) && mon.move_to( dest );
}

int deadline( const monster &mon, bool approaching )
{
    const int seconds = read( mon, phase, 0 ) % shift;
    return approaching && hungry( mon ) ? search - seconds % search : shift - seconds;
}

bool remote_turn( monster &mon, int seconds, time_point end, submap &sm,
                  const std::set<tripoint_abs_ms> &occupied, bool danger, tripoint_abs_ms &step,
                  bool &approaching, const std::function<bool( const tripoint_abs_ms & )> &allowed )
{
    const int total = read( mon, phase, 0 ) % shift + seconds;
    mon.set_value( phase, total % shift );
    if( total >= shift && ( !digest( mon, end ) || !age_wildlife( mon, end ) ) ) {
        return false;
    }
    if( total >= shift ) {
        lifecycle( mon, end );
    }
    if( total % search == 0 ) {
        approaching = false;
    }
    if( !danger && hungry( mon ) && total % search == 0 ) {
        if( total >= shift && natural_meal( mon, sm, end, false ) ) {
            return true;
        }
        const auto next = forage( mon, &sm, &occupied, end, true );
        if( !next ) {
            if( const auto route = migration( mon, end, allowed ) ) {
                step = *route;
                approaching = project_to<coords::sm>( step ) == mon.pos_abs_sm();
            }
        } else {
            step = *next;
            approaching = step != mon.pos_abs();
        }
    }
    return true;
}
} // namespace animal_needs
