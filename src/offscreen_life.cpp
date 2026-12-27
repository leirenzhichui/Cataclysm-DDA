#include "offscreen_life.h"
#include "offscreen_settlement.h"

#include <algorithm>
#include <limits>
#include <string>

#include "automation_telemetry.h"
#include "bodypart.h"
#include "character.h"
#include "character_id.h"
#include "flag.h"
#include "item.h"
#include "itype.h"
#include "json.h"
#include "math_parser_diag_value.h"
#include "npc.h"
#include "type_id.h"

namespace offscreen
{
namespace
{
constexpr int shift = 8 * 3600;
constexpr int day = 3 * shift;
constexpr char phase_key[] = "__offscreen_life_seconds";
constexpr char through_key[] = "__offscreen_body_through";

int counter( const npc &who, const char *key, int maximum )
{
    const diag_value *value = who.maybe_get_value( key );
    if( value && value->is_dbl() && value->dbl() >= 0 && value->dbl() <= maximum ) {
        return static_cast<int>( value->dbl() );
    }
    return 0;
}

// Don't invoke player consumption callbacks or spawn containers on the live map.
// Only clean water and simple, safe food already carried by this NPC qualify.
bool ration( npc &who, time_point when, bool drink )
{
    for( item *it : who.items_with( []( const item & food ) {
    return food.is_food() && !food.is_medication();
    } ) ) {
        if( !safe_ration( who, *it, when, drink ) ) {
            continue;
        }
        const auto &food = *it->get_comestible();
        const int kcal = who.compute_effective_nutrients( *it ).kcal();
        const int quench = food.quench;
        if( it->count_by_charges() && it->charges > 1 ) {
            --it->charges;
        } else if( who.remove_item( *it ).is_null() ) {
            continue;
        }
        who.mod_stored_kcal( kcal, true );
        who.mod_hunger( -kcal / 9 );
        who.mod_thirst( -quench );
        return true;
    }
    return false;
}

void recover_wounds( npc &who, int nights )
{
    static const efftype_id bleeding( "bleed" );
    static const efftype_id infected( "infected" );
    for( const bodypart_id &part : who.get_all_body_parts( get_body_part_flags::only_main ) ) {
        const int hp = who.get_part_hp_cur( part );
        if( hp > 0 && hp < who.get_part_hp_max( part ) && !who.has_effect( bleeding, part ) &&
            !who.has_effect( infected, part ) ) {
            who.heal( part, std::min( nights, who.get_part_hp_max( part ) - hp ) );
        }
    }
}
} // namespace

bool safe_ration( const npc &who, const item &it, time_point when, bool drink )
{
    static const itype_id clean_water( "water_clean" );
    if( !it.is_food() || it.is_medication() || ( it.typeId() == clean_water ) != drink ||
        it.is_favorite || it.mission_id >= 0 || it.poison || it.is_relic() || it.is_corpse() ||
        it.has_flag( flag_MISSION_ITEM ) || it.has_flag( flag_NO_DROP ) ||
        it.has_var( "item_label" ) || it.has_var( "name" ) || it.type->has_use() ||
        !it.get_old_owner().is_null() || !it.is_owned_by( who, true ) ||
        it.birthday() > when || it.rotten() || it.is_frozen_liquid() ||
        ( it.count_by_charges() && it.charges <= 0 ) ||
        ( it.goes_bad() && when - it.birthday() >= it.get_shelf_life() ) ||
        !it.all_items_ptr().empty() || !who.will_eat( it ).success() ) {
        return false;
    }
    const auto &food = *it.get_comestible();
    return !food.stim && food.addictions.empty() &&
           ( drink ? food.quench > 0 : who.compute_effective_nutrients( it ).kcal() > 0 );
}

int supply_request( const npc &who )
{
    return counter( who, "__offscreen_supplies", 3 );
}

void request_supplies( npc &who, int mask )
{
    if( mask ) {
        who.set_value( "__offscreen_supplies", mask );
    } else {
        who.remove_value( "__offscreen_supplies" );
    }
}

time_point body_through( const npc &who )
{
    return time_point( counter( who, through_key, to_turn<int>( calendar::turn ) ) );
}

int life_deadline( const npc &who )
{
    // Without hunger/thirst, whole quiet days can be folded into one rest.
    return who.needs_food() ? shift - counter( who, phase_key, day - 1 ) % shift : std::numeric_limits<int>::max();
}

int advance_life( npc &who, int seconds, time_point end, bool danger, basecamp *camp )
{
    const int previous = counter( who, phase_key, day - 1 );
    const int total = previous + seconds;
    const int periods = total / shift - previous / shift;
    const int nights = total / day;
    who.set_value( through_key, to_turn<int>( end ) );
    who.set_value( phase_key, total % day );
    if( periods == 0 ) {
        return 0;
    }

    const bool needs = who.needs_food();
    const bool rest = nights > 0 && !danger;
    bool ate = false;
    bool drank = false;
    if( needs ) {
        // The encounter scheduler stops at each eight-hour boundary.
        const int cost = std::clamp( who.get_bmr() / 3, 400, 1000 );
        who.mod_stored_kcal( -cost, true );
        who.mod_hunger( 60 );
        who.mod_thirst( 80 );
        if( !danger ) {
            if( camp ) {
                settlement::feed( *camp, who, cost, end, ate, drank );
            }
            ate = ate || ( who.get_hunger() > 0 && ration( who, end, false ) );
            for( int i = 0; i < 2 && who.get_thirst() >= 50 && ration( who, end, true ); ++i ) {
                drank = true;
            }
        }
    }
    // One opportunity per shortage per shift. Actual travel and pickup have
    // their own deadlines. Do not keep stockpiling if a usable ration remains.
    int request = 0;
    if( needs ) {
        for( bool water : { true, false } ) {
            if( ( water ? who.get_thirst() >= 50 : who.get_hunger() >= 60 ) &&
                !who.has_item_with( [&]( const item &it ) {
                return safe_ration( who, it, end, water );
            } ) ) {
                request |= water ? 2 : 1;
            }
        }
    }
    request_supplies( who, request );
    const bool dry = needs && who.get_thirst() >= 1200;
    const bool starved = needs && who.get_stored_kcal() <= 0;
    const bool weak = needs && ( who.get_thirst() >= 800 || who.get_kcal_percent() < 0.1f );
    const int tired = who.get_sleepiness() + 96 * periods - ( rest ? 288 * nights : 0 );
    who.set_sleepiness( std::clamp( tired, 0, needs ? 600 : 192 ) );
    if( rest && !weak ) {
        recover_wounds( who, nights );
    }
    const int damage = dry || starved ? who.get_part_hp_cur( body_part_torso ) : weak ? 2 : 0;
    if( automation::telemetry::recording() ) {
        const std::string reason = dry ? "脱水" : starved ? "饥饿耗尽体力" : weak ? "衰弱" :
                                   rest ? "休息" : "清醒";
        automation::telemetry::emit( "linked", who.get_name() + " " + reason +
                                     ( ate ? " 进食" : "" ) + ( drank ? " 饮水" : "" ) +
                                     " 饥饿 " + std::to_string( who.get_hunger() ) +
                                     " 口渴 " + std::to_string( who.get_thirst() ) +
                                     " 困倦 " + std::to_string( who.get_sleepiness() ), [&]( JsonOut &out ) {
            out.member( "effect", "survival" );
            out.member( "actor", "n" + std::to_string( who.getID().get_value() ) );
            out.member( "occurred", to_turn<int>( end ) );
            out.member( "ate", ate );
            out.member( "drank", drank );
            out.member( "rested", rest ? nights : 0 );
            out.member( "damage", damage );
            out.member( "kcal", who.get_stored_kcal() );
        } );
    }
    return damage;
}
} // namespace offscreen
