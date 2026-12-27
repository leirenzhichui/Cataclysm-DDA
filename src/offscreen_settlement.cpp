#include "offscreen_settlement.h"

#include <algorithm>
#include <map>
#include <string>
#include <utility>

#include "automation_telemetry.h"
#include "basecamp.h"
#include "character_id.h"
#include "faction.h"
#include "field.h"
#include "flag.h"
#include "item.h"
#include "json.h"
#include "mapdata.h"
#include "npc.h"
#include "offscreen_history.h"
#include "overmapbuffer.h"
#include "player_activity.h"
#include "point.h"
#include "stomach.h"
#include "submap.h"
#include "trap.h"
#include "type_id.h"

namespace offscreen::settlement
{
namespace
{
constexpr int day = 86400;
constexpr int shift = day / 3;
struct household {
    std::vector<int> members;
    int seconds = 0;
    bool established = false;
    bool attacked = false;
};
std::map<tripoint_abs_sm, household> homes;

void report( const std::string &effect, const std::string &message, const tripoint_abs_sm &pos,
             time_point when, int population, int used = 0 )
{
    if( automation::telemetry::recording() ) {
        automation::telemetry::emit( "linked", message + " · " + pos.to_string(), [&]( JsonOut &out ) {
            out.member( "effect", effect );
            out.member( "occurred", to_turn<int>( when ) );
            out.member( "site", pos );
            out.member( "population", population );
            if( effect == "camp_meal" ) {
                out.member( "kcal", used );
            } else if( effect == "purified" ) {
                out.member( "used", used );
            }
        } );
    }
}

bool available_to( npc &who, item &it, time_point when )
{
    for( const item *part = &it; part; part = who.find_parent( *part ) ) {
        if( part->is_favorite || part->mission_id >= 0 || part->is_relic() || part->is_corpse() ||
            part->has_flag( flag_MISSION_ITEM ) || part->has_flag( flag_NO_DROP ) ||
            part->has_var( "item_label" ) || part->has_var( "name" ) || part->birthday() > when ||
            !part->get_old_owner().is_null() || !part->is_owned_by( who, true ) ) {
            return false;
        }
    }
    return true;
}

// One completed shift includes the tablet's reaction time. Never call an
// iuse action here: it would search the player's bubble for reagents.
int purify( npc &who, time_point when )
{
    static const itype_id tablet( "pur_tablets" );
    static const itype_id raw( "water" );
    static const itype_id clean( "water_clean" );
    item *dose = nullptr;
    item *water = nullptr;
    for( item *it : who.items_with( []( const item &obj ) {
    return obj.typeId() == tablet || obj.typeId() == raw;
    } ) ) {
        if( !available_to( who, *it, when ) || !it->all_items_ptr().empty() ) {
            continue;
        }
        if( it->typeId() == tablet && !it->rotten() && it->count() > 0 ) {
            dose = it;
        } else if( it->typeId() == raw && !it->is_frozen_liquid() && it->charges > 0 &&
                   who.find_parent( *it ) ) {
            water = it;
        }
    }
    if( !dose || !water || water->charges > dose->get_var( "water_per_tablet", 4.0 ) ) {
        return 0;
    }
    if( dose->count_by_charges() && dose->charges > 1 ) {
        --dose->charges;
    } else if( who.remove_item( *dose ).is_null() ) {
        return 0;
    }
    water->convert( clean, &who ).poison = 0;
    water->set_birthday( when );
    return water->charges;
}

bool board_window( submap &sm, npc &who, const std::set<tripoint_abs_ms> &occupied )
{
    static const ter_str_id empty( "t_window_empty" );
    static const ter_str_id boarded( "t_window_boarded_noglass" );
    static const itype_id board( "2x4" );
    static const itype_id nail( "nail" );
    static const quality_id hammer( "HAMMER" );
    const tripoint_abs_ms pos = who.pos_abs();
    const auto local = project_remain<coords::sm>( pos.xy() ).remainder;
    if( sm.camp || !sm.vehicles.empty() || !sm.partial_constructions.empty() ||
        sm.get_trap( local ) != tr_null || sm.get_furn( local ) != furn_str_id::NULL_ID() ) {
        return false;
    }
    for( const point &dir : { point::north, point::east, point::south, point::west } ) {
        const auto dest = pos + dir;
        if( project_to<coords::sm>( dest ) != who.pos_abs_sm() || occupied.count( dest ) ) {
            continue;
        }
        const auto p = local + dir;
        if( sm.get_ter( p ) != empty || sm.get_furn( p ) != furn_str_id::NULL_ID() ||
            sm.get_trap( p ) != tr_null || sm.get_field( p ).field_count() || !sm.get_items( p ).empty() ) {
            continue;
        }
        // Reserve the entire bill before touching the pile. Nails can be
        // split between stacks. A hammer is a tool and stays on the floor.
        int boards = 4;
        int nails = 8;
        bool tool = false;
        std::vector<std::pair<item *, int>> parts;
        auto &pile = sm.get_items( local );
        for( item &it : pile ) {
            if( !history::original_material( it, pos ) ) {
                continue;
            }
            tool |= it.get_quality( hammer ) >= 2;
            int *need = it.typeId() == board ? &boards : it.typeId() == nail ? &nails : nullptr;
            if( need && *need && it.count() > 0 ) {
                const int take = std::min( *need, it.count() );
                parts.emplace_back( &it, take );
                *need -= take;
            }
        }
        if( boards || nails || !tool ) {
            return false;
        }
        for( const auto &part : parts ) {
            if( part.first->count() > part.second ) {
                part.first->charges -= part.second;
            } else {
                sm.update_lum_rem( local, *part.first );
                pile.erase( pile.get_iterator_from_pointer( part.first ) );
            }
        }
        sm.set_ter( p, boarded.id() );
        return true;
    }
    return false;
}
} // namespace

basecamp *assigned_base( npc &who )
{
    if( !who.assigned_camp || who.has_companion_mission() || who.is_travelling() ||
        who.is_following() || who.in_vehicle || who.is_mounted() || who.activity ||
        who.in_sleep_state() || !who.needs_food() || who.pos_abs_omt() != *who.assigned_camp ||
        ( who.mission != NPC_MISSION_NULL && who.mission != NPC_MISSION_GUARD &&
          who.mission != NPC_MISSION_GUARD_ALLY ) ) {
        return nullptr;
    }
    const auto camp = overmap_buffer.find_camp( who.assigned_camp->xy() );
    if( !camp || !( *camp )->is_valid() || ( *camp )->camp_omt_pos() != *who.assigned_camp ||
        !who.get_faction() || who.get_faction()->id != ( *camp )->get_owner() ) {
        return nullptr;
    }
    return *camp;
}

void feed( basecamp &camp, npc &who, int cost, time_point when, bool &ate, bool &drank )
{
    if( who.pos_abs_omt() != camp.camp_omt_pos() ) {
        return;
    }
    if( who.get_thirst() > 0 && camp.has_water() ) {
        who.mod_thirst( -std::min( 80, who.get_thirst() ) );
        drank = true;
    }
    faction &owner = *who.get_faction();
    if( !owner.consumes_food || who.get_hunger() <= 0 ) {
        return;
    }
    const int stock = owner.food_supply().kcal();
    const int request = std::min( stock, cost );
    if( request <= 0 ) {
        return;
    }
    camp.camp_food_supply( -request );
    const int used = std::clamp( stock - owner.food_supply().kcal(), 0, request );
    if( used > 0 ) {
        who.mod_stored_kcal( used, true );
        who.mod_hunger( -60 * used / cost );
        ate = true;
        report( "camp_meal", who.get_name() + " 从营地领取 " + std::to_string( used ) + " 千卡",
                who.pos_abs_sm(), when, 0, used );
    }
}

void group::prepare( const tripoint_abs_sm &pos, time_point start, int &dt )
{
    auto found = homes.find( pos );
    if( residents.empty() ) {
        if( found != homes.end() ) {
            if( found->second.established ) {
                report( "abandoned", "据点已无人驻留", pos, start, 0 );
            }
            homes.erase( found );
        }
        return;
    }
    if( residents.size() < 2 && ( found == homes.end() || !found->second.established ) ) {
        homes.erase( pos );
        return;
    }
    household &home = homes[pos];
    std::vector<int> ids;
    for( const npc *resident : residents ) {
        ids.push_back( resident->getID().get_value() );
    }
    std::sort( ids.begin(), ids.end() );
    if( ids != home.members ) {
        if( home.established ) {
            report( "population", "据点驻留 " + std::to_string( home.members.size() ) + " → " +
                    std::to_string( ids.size() ) + " 人", pos, start, ids.size() );
        }
        home.seconds = 0;
        home.members = std::move( ids );
        idle = false;
    }
    if( dt == 0 ) {
        return;
    }
    if( home.established && attacked && !home.attacked ) {
        report( "raid", "据点遇袭，暂停生产建设", pos, start, residents.size() );
    }
    home.attacked = attacked;
    if( !attacked && !unsafe && !idle && residents.size() >= 2 ) {
        dt = std::min( dt, ( home.established ? shift : day ) - home.seconds );
    }
}

void group::advance( const tripoint_abs_sm &pos, submap &sm, int dt, time_point end,
                     const std::set<tripoint_abs_ms> &occupied )
{
    if( attacked || unsafe || idle || residents.size() < 2 ) {
        return;
    }
    household &home = homes.at( pos );
    home.seconds += dt;
    if( home.seconds < ( home.established ? shift : day ) ) {
        return;
    }
    home.seconds = 0;
    if( !home.established ) {
        home.established = true;
        report( "founded", "幸存者建立据点，驻留 " + std::to_string( residents.size() ) + " 人",
                pos, end, residents.size() );
        return;
    }
    // Stop scheduling empty shifts for this batch. Recheck on the next
    // visit or change of membership, even when hunger is disabled.
    idle = true;
    bool built = false;
    for( npc *who : residents ) {
        const int water = purify( *who, end );
        if( water ) {
            report( "purified", who->get_name() + " 消耗 1 片净水药，制成 " +
                    std::to_string( water ) + " 份净水", pos, end, residents.size(), water );
            idle = false;
        } else if( !built && board_window( sm, *who, occupied ) ) {
            report( "boarded", who->get_name() + " 用 4 块木板、8 枚钉子封住一扇空窗",
                    pos, end, residents.size() );
            built = true;
            idle = false;
        }
    }
}

void clear()
{
    homes.clear();
}

void save( JsonOut &out )
{
    out.member( "settlements" );
    out.start_array();
    for( const auto &entry : homes ) {
        const household &home = entry.second;
        out.start_object();
        out.member( "pos", entry.first );
        out.member( "members", home.members );
        out.member( "seconds", home.seconds );
        out.member( "established", home.established );
        out.member( "attacked", home.attacked );
        out.end_object();
    }
    out.end_array();
}

void load( const JsonObject &obj )
{
    if( obj.has_array( "settlements" ) ) {
        for( const JsonObject row : obj.get_array( "settlements" ) ) {
            tripoint_abs_sm pos;
            row.read( "pos", pos );
            household &home = homes[pos];
            row.read( "members", home.members );
            home.established = row.get_bool( "established" );
            home.attacked = row.get_bool( "attacked" );
            home.seconds = std::clamp( row.get_int( "seconds" ), 0, ( home.established ? shift : day ) - 1 );
        }
    }
}
} // namespace offscreen::settlement
