#include "animal_needs.h"
#include "animal_habitat.h"

#include <algorithm>
#include <array>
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

bool natural_meal( monster &mon, submap &sm, time_point when, bool local )
{
    animal_habitat::grow( mon.pos_abs_sm(), sm, when, local );
    if( restricted( mon ) || classify( mon ) == diet::carnivore ||
        !animal_habitat::feed( mon, sm, when, local ) ) {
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
        if( meals == 3 && !mon.maybe_get_value( wild_meals ) ) {
            event( mon, "animal_hungry", "开始觅食", end );
        }
    } else {
        const int reserve = std::min( capacity( mon ), read( mon, fat, capacity( mon ) ) );
        mon.set_value( fat, std::max( 0, reserve - 1 ) );
        if( reserve <= 1 ) {
            event( mon, "animal_starved", "断粮，储能耗尽", end );
            offscreen::record_death( mon, end );
            return false;
        }
    }
    return true;
}
} // namespace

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

void arrive( monster &mon )
{
    if( managed( mon ) ) {
        mon.set_value( stamp, to_turn<int>( calendar::turn ) );
    }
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
    while( elapsed >= shift ) {
        elapsed -= shift;
        const time_point when( now - elapsed );
        if( !digest( mon, when ) ) {
            mon.set_hp( 0 );
            return;
        }
        if( hungry( mon ) ) {
            submap *sm = MAPBUFFER.lookup_submap( mon.pos_abs_sm() );
            if( !sm || !natural_meal( mon, *sm, when, true ) ) {
                forage( mon, nullptr, nullptr, when, false );
            }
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
                  bool &approaching )
{
    const int total = read( mon, phase, 0 ) % shift + seconds;
    mon.set_value( phase, total % shift );
    if( total >= shift && !digest( mon, end ) ) {
        return false;
    }
    if( total % search == 0 ) {
        approaching = false;
    }
    if( !danger && hungry( mon ) && total % search == 0 ) {
        if( total >= shift && natural_meal( mon, sm, end, false ) ) {
            return true;
        }
        const auto next = forage( mon, &sm, &occupied, end, true );
        if( next ) {
            step = *next;
            approaching = step != mon.pos_abs();
        }
    }
    return true;
}
} // namespace animal_needs
