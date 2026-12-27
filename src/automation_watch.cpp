#include "automation_watch.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include "automation_telemetry.h"
#include "avatar.h"
#include "bodypart.h"
#include "calendar.h"
#include "character.h"
#include "character_id.h"
#include "coordinates.h"
#include "creature.h"
#include "field.h"
#include "field_type.h"
#include "game.h"
#include "item.h"
#include "item_location.h"
#include "offscreen_events.h"
#include "json.h"
#include "map.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "mapdata.h"
#include "animal_needs.h"
#include "animal_habitat.h"
#include "monster.h"
#include "npc.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "player_activity.h"
#include "point.h"
#include "submap.h"
#include "type_id.h"
#include "ui_manager.h"
#include "weather.h"
#include "weather_type.h"

namespace automation::tracking
{
namespace
{
struct target {
    std::string type;
    std::string label;
    character_id npc_id;
    std::string token;
    tripoint_abs_ms pos;
    int hp = 0;
    int ammo = -1;
    int died = -1;
    int maximum = 0;
    int work = -1;
    int distance = 0;
    int background = 0;
    int catch_up = 0;
    int confirmed = 0;
    int last_update = -1;
    bool dead = false;
    bool inside = false;
    bool active_npc = false;
    int hunger = 0;
    int thirst = 0;
    int sleepiness = 0;
    int kcal = 0;
    bool needs_food = false;
    animal_needs::status nutrition;
    int wild_meals = 0;
    animal_needs::totals ecology = {};
    bool current = false;
    bool asleep = false;
    bool fleeing = false;
    bool combat = false;
    bool dirty = true;
    bool missing_reported = false;
    int last_sample = -1;
    int missing_since = -1;
    int furniture_lost = 0;
    int terrain_changed = 0;
    int perishable = 0;
    int rotten = 0;
    int max_rot = 0;
    std::array<int, SEEX * SEEY> original_terrain{};
    std::array<bool, SEEX * SEEY> original_furniture{};
};
std::map<std::string, target> targets;
int next_token = 0;
std::string last_weather;

bool matches( const monster &mon, const target &t )
{
    const diag_value *v = mon.maybe_get_value( monster_key );
    return v && v->is_str() && v->str() == t.token;
}

bool matches_creature( const Creature &who, const target &t )
{
    return ( t.type == "player" && who.is_avatar() ) ||
           ( t.type == "npc" && who.as_npc() && who.as_npc()->getID() == t.npc_id ) ||
           ( t.type == "monster" && who.as_monster() && matches( *who.as_monster(), t ) );
}

const Creature *locate( const target &t, bool local_only )
{
    if( t.type == "player" ) {
        return &get_avatar();
    }
    if( t.type == "npc" ) {
        for( const npc &person : g->all_npcs() ) {
            if( person.getID() == t.npc_id ) {
                return &person;
            }
        }
        return local_only ? nullptr : overmap_buffer.find_npc( t.npc_id ).get();
    }
    if( t.type == "monster" ) {
        for( const monster &mon : g->all_monsters() ) {
            if( matches( mon, t ) ) {
                return &mon;
            }
        }
        if( !local_only ) {
            for( const auto &region : overmap_buffer.loaded_overmaps() ) {
                for( const auto &entry : region.second->monster_map ) {
                    if( matches( entry.second, t ) ) {
                        return &entry.second;
                    }
                }
            }
        }
    }
    return nullptr;
}

void inspect_item( target &t, const item &it )
{
    if( it.goes_bad() ) {
        ++t.perishable;
        t.rotten += it.rotten() ? 1 : 0;
        t.max_rot = std::max( t.max_rot, static_cast<int>( it.get_relative_rot() * 100 ) );
    }
}

void inspect_creature( target &t, const Creature &who )
{
    t.pos = who.pos_abs();
    t.dead = who.is_dead_state();
    t.asleep = who.in_sleep_state();
    if( const monster *mon = who.as_monster() ) {
        t.hp = who.get_hp();
        t.maximum = who.get_hp_max();
        t.fleeing = mon->is_fleeing( get_avatar() );
        t.nutrition = animal_needs::inspect( *mon );
        t.ecology = animal_needs::history( *mon );
        t.wild_meals = animal_needs::natural_meals( *mon );
    } else {
        t.hp = who.get_part_hp_cur( body_part_torso );
        t.maximum = who.get_part_hp_max( body_part_torso );
    }
    if( const npc *worker = who.as_npc() ) {
        static const efftype_id run_away( "npc_run_away" );
        static const efftype_id flee_player( "npc_flee_player" );
        t.dead |= worker->marked_for_death;
        const item *gun = worker->get_wielded_item().get_item();
        t.ammo = gun && gun->is_gun() ? gun->ammo_remaining() : -1;
        t.fleeing = worker->has_effect( run_away ) || worker->has_effect( flee_player ) ||
                    worker->get_attitude() == NPCATT_FLEE_TEMP || worker->get_attitude() == NPCATT_FLEE;
        t.active_npc = worker->is_active();
        t.hunger = worker->get_hunger();
        t.thirst = worker->get_thirst();
        t.sleepiness = worker->get_sleepiness();
        t.kcal = worker->get_stored_kcal();
        t.needs_food = worker->needs_food();
        t.combat = t.active_npc && worker->current_target() != nullptr;
    }
    if( t.dead ) {
        t.died = to_turn<int>( offscreen::death_time( who ) );
    }
    if( const Character *person = who.as_character() ) {
        const player_activity &act = person->activity;
        t.work = !act.is_null() && act.moves_total > 0 ?
                 std::clamp( 100 - static_cast<int>( 100LL * act.moves_left / act.moves_total ), 0, 100 ) : -1;
    }
}

// Reading a test target must not generate, load or settle its submap.
bool sample( target &t )
{
    if( t.type == "fire" ) {
        const tripoint_abs_sm key = project_to<coords::sm>( t.pos );
        const submap *sm = nullptr;
        for( const auto &entry : MAPBUFFER ) {
            if( entry.first == key ) {
                sm = entry.second.get();
                break;
            }
        }
        if( !sm ) {
            return false;
        }
        t.hp = t.maximum = t.furniture_lost = t.terrain_changed = 0;
        t.perishable = t.rotten = t.max_rot = 0;
        for( int x = 0; x < SEEX; ++x ) {
            for( int y = 0; y < SEEY; ++y ) {
                const point_sm_ms p( x, y );
                const int i = x * SEEY + y;
                const int terrain = sm->get_ter( p ).to_i();
                const bool furniture = sm->get_furn( p ) != furn_str_id::NULL_ID();
                if( t.last_sample < 0 ) {
                    t.original_terrain[i] = terrain;
                    t.original_furniture[i] = furniture;
                }
                t.terrain_changed += terrain != t.original_terrain[i] ? 1 : 0;
                t.furniture_lost += t.original_furniture[i] && !furniture ? 1 : 0;
                for( const item &it : sm->get_items( p ) ) {
                    inspect_item( t, it );
                    for( const item *content : it.all_items_ptr() ) {
                        inspect_item( t, *content );
                    }
                }
                const field_entry *fire = sm->get_field( p ).find_field( fd_fire );
                if( fire ) {
                    ++t.hp;
                    t.maximum = std::max( t.maximum, fire->get_field_intensity() );
                }
            }
        }
    } else {
        const Creature *who = locate( t, false );
        if( !who ) {
            return false;
        }
        inspect_creature( t, *who );
    }
    t.inside = get_map().inbounds( t.pos );
    const auto delta = t.pos - get_avatar().pos_abs();
    t.distance = std::max( std::abs( delta.x() ), std::abs( delta.y() ) );
    t.confirmed = to_turn<int>( calendar::turn );
    return true;
}

void fields( JsonOut &out, const std::string &slot, const target &t, bool playing )
{
    out.member( "slot", slot );
    out.member( "label", t.label );
    out.member( "type", t.type );
    out.member( "current", playing && t.current && t.confirmed == to_turn<int>( calendar::turn ) );
    out.member( "inside", t.inside );
    if( t.type == "npc" ) {
        out.member( "active_npc", t.active_npc );
        out.member( "hunger", t.hunger );
        out.member( "thirst", t.thirst );
        out.member( "sleepiness", t.sleepiness );
        out.member( "kcal", t.kcal );
        out.member( "needs_food", t.needs_food );
    }
    if( t.nutrition.kind != animal_needs::diet::none ) {
        const auto diet = t.nutrition.kind;
        out.member( "diet", diet == animal_needs::diet::herbivore ? "草食" :
                    diet == animal_needs::diet::carnivore ? "肉食" : "杂食" );
        out.member( "fullness", t.nutrition.fullness );
        out.member( "reserve", t.nutrition.reserve );
        const auto area = animal_habitat::inspect( project_to<coords::sm>( t.pos ) );
        out.member( "wild_meals", t.wild_meals );
        out.member( "migrations", t.ecology.crossings );
        out.member( "births", t.ecology.births );
        out.member( "small_prey", t.ecology.small_prey );
        out.member( "forage_stock", area.portions );
        out.member( "forage_limit", area.limit );
        out.member( "range_meals", area.meals );
        out.member( "winter_store", area.winter_store );
        out.member( "regrowing", area.recovering );
        out.member( "regrown", area.restored );
    }
    out.member( "distance", t.distance );
    out.member( "position", std::vector<int>{ t.pos.x(), t.pos.y(), t.pos.z() } );
    out.member( "confirmed", t.confirmed );
    out.member( "background", t.background );
    out.member( "catch_up", t.catch_up );
    out.member( "last_update", t.last_update );
    if( t.type == "fire" ) {
        out.member( "burning", t.hp );
        out.member( "intensity", t.maximum );
        out.member( "furniture_lost", t.furniture_lost );
        out.member( "terrain_changed", t.terrain_changed );
        out.member( "perishable", t.perishable );
        out.member( "rotten", t.rotten );
        out.member( "max_rot", t.max_rot );
    } else {
        if( t.ammo >= 0 ) {
            out.member( "ammo", t.ammo );
        }
        if( t.dead ) {
            out.member( "died", t.died );
        }
        out.member( "hp", t.hp );
        out.member( "max_hp", t.maximum );
        out.member( "dead", t.dead );
        out.member( "work", t.work );
        out.member( "asleep", t.asleep );
        out.member( "fleeing", t.fleeing );
        out.member( "combat", t.combat );
    }
}

void publish( const std::string &slot, const target &t, const target *old = nullptr )
{
    if( !telemetry::recording() ) {
        return;
    }
    std::string delta;
    if( !old || t.inside != old->inside ) {
        delta += t.inside ? "  泡泡内" : "  泡泡外";
    }
    if( !t.current ) {
        if( !old || old->current || !delta.empty() ) {
            delta += "  暂无新数据，保留上次记录";
        }
    } else {
        if( old && !old->current ) {
            delta += "  恢复跟踪";
            old = nullptr;
        }
        if( !old || t.pos != old->pos ) {
            delta += "  位置 " + ( old ? old->pos.to_string() + " → " : "" ) + t.pos.to_string();
        }
        if( t.type == "npc" && ( !old || t.active_npc != old->active_npc ) ) {
            delta += t.active_npc ? "  已在活动列表" : "  已离开活动列表";
        }
        if( t.type == "fire" ) {
            if( !old || t.hp != old->hp || t.maximum != old->maximum ) {
                delta += "  明火 " + std::to_string( t.hp ) + " 格，最高 " + std::to_string( t.maximum ) + " 级";
            }
            if( !old || t.furniture_lost != old->furniture_lost || t.terrain_changed != old->terrain_changed ) {
                delta += "  家具消失 " + std::to_string( t.furniture_lost ) +
                         " 格，地形变化 " + std::to_string( t.terrain_changed ) + " 格";
            }
            if( !old || t.perishable != old->perishable || t.rotten != old->rotten || t.max_rot != old->max_rot ) {
                delta += "  已腐烂 " + std::to_string( t.rotten ) + "/" + std::to_string( t.perishable ) +
                         "，最高腐烂度 " + std::to_string( t.max_rot ) + "%";
            }
        } else {
            if( !old || t.hp != old->hp || t.maximum != old->maximum ) {
                delta += t.type == "monster" ? "  生命 " : "  躯干 ";
                if( old ) {
                    delta += std::to_string( old->hp ) + " → ";
                }
                delta += std::to_string( t.hp ) + "/" + std::to_string( t.maximum );
            }
            if( t.nutrition.kind != animal_needs::diet::none &&
                ( !old || old->nutrition.fullness != t.nutrition.fullness ||
                  old->nutrition.reserve != t.nutrition.reserve ) ) {
                delta += "  饱腹 " + std::to_string( t.nutrition.fullness ) + "%  储能 " +
                         std::to_string( t.nutrition.reserve ) + "%";
            }
            if( t.dead && ( !old || !old->dead ) ) {
                delta += "  已死亡，发生于游戏秒 " + std::to_string( t.died );
            }
            if( t.ammo >= 0 && ( !old || old->ammo != t.ammo ) ) {
                delta += "  余弹 " + std::to_string( t.ammo );
            }
            if( t.work != ( old ? old->work : -1 ) ) {
                delta += t.work < 0 ? "  已离开工作状态" : "  工作进度 " + std::to_string( t.work ) + "%";
            }
            if( t.asleep != ( old && old->asleep ) ) {
                delta += t.asleep ? "  睡眠" : "  醒来";
            }
            if( t.fleeing != ( old && old->fleeing ) ) {
                delta += t.fleeing ? "  进入逃跑状态" : "  退出逃跑状态";
            }
            if( t.combat != ( old && old->combat ) ) {
                delta += t.combat ? "  锁定战斗目标" : "  解除战斗目标";
            }
        }
    }
    if( !delta.empty() ) {
        telemetry::emit( "target", "[" + slot + "] " + t.label + delta, [&]( JsonOut &out ) {
            fields( out, slot, t, true );
        } );
    }
}

void redraw()
{
    g->invalidate_main_ui_adaptor();
    ui_manager::redraw_invalidated();
}
} // namespace

std::string change( const JsonObject &obj, bool remove, std::string &description )
{
    const std::string slot = obj.get_string( "slot" );
    if( slot != "A" && slot != "B" && slot != "C" ) {
        return "invalid";
    }
    if( remove ) {
        const auto found = targets.find( slot );
        if( found == targets.end() ) {
            return "not_found";
        }
        description = slot + "  " + found->second.label;
        targets.erase( found );
        redraw();
        return "ok";
    }
    target t;
    t.label = obj.get_string( "label" );
    t.type = obj.get_string( "type" );
    if( t.label.empty() || t.label.size() > 48 || t.label.find_first_of( "\r\n\t" ) != std::string::npos ) {
        return "invalid";
    }
    avatar &u = get_avatar();
    t.pos = u.pos_abs();
    if( t.type != "player" ) {
        const JsonArray p = obj.get_array( "position" );
        if( p.size() != 3 ) {
            return "invalid";
        }
        t.pos = tripoint_abs_ms( p.get_int( 0 ), p.get_int( 1 ), p.get_int( 2 ) );
        if( t.pos.z() != u.posz() || std::abs( 0LL + t.pos.x() - u.pos_abs().x() ) > 60 ||
            std::abs( 0LL + t.pos.y() - u.pos_abs().y() ) > 60 || !get_map().inbounds( t.pos ) ) {
            return "not_found";
        }
    }
    monster *marked = nullptr;
    if( t.type == "npc" || t.type == "monster" ) {
        for( Creature *who : u.get_visible_creatures( 60 ) ) {
            if( who->pos_abs() != t.pos ) {
                continue;
            }
            if( t.type == "npc" && who->as_npc() ) {
                t.npc_id = who->as_npc()->getID();
            } else if( t.type == "monster" ) {
                marked = who->as_monster();
            }
        }
        if( !marked && !t.npc_id.is_valid() ) {
            return "not_found";
        }
    } else if( t.type != "fire" && t.type != "player" ) {
        return "invalid";
    }
    for( const auto &[letter, old] : targets ) {
        if( letter != slot && old.type == t.type &&
            ( t.type == "player" || ( marked && matches( *marked, old ) ) ||
              ( t.type == "npc" && t.npc_id == old.npc_id ) ||
              ( t.type == "fire" && project_to<coords::sm>( t.pos ) == project_to<coords::sm>( old.pos ) ) ) ) {
            return "duplicate";
        }
    }
    if( marked ) {
        t.token = std::to_string( std::chrono::system_clock::now().time_since_epoch().count() ) +
                  "-" + std::to_string( ++next_token );
        marked->set_value( monster_key, t.token );
    }
    if( !sample( t ) ) {
        return "not_found";
    }
    description = slot + "  " + t.label;
    t.current = true;
    t.last_sample = t.confirmed;
    t.dirty = false;
    targets[slot] = t;
    publish( slot, t );
    redraw();
    return "ok";
}

std::string watched_slots( const tripoint_abs_sm &pos )
{
    std::string slots;
    for( const auto &[slot, t] : targets ) {
        if( t.type != "player" && project_to<coords::sm>( t.pos ) == pos ) {
            slots += slot;
        }
    }
    return slots;
}

void processed( const tripoint_abs_sm &pos, bool catch_up )
{
    for( auto &[slot, t] : targets ) {
        if( t.type != "player" && project_to<coords::sm>( t.pos ) == pos ) {
            ++( catch_up ? t.catch_up : t.background );
            t.last_update = to_turn<int>( calendar::turn );
            t.dirty = true;
        }
    }
}

void sample_changes( bool force )
{
    if( telemetry::recording() ) {
        const weather_manager &weather = get_weather();
        if( force || weather.weather_id.str() != last_weather ) {
            last_weather = weather.weather_id.str();
            telemetry::emit( "environment", "玩家所在区域天气  " + weather.weather_id->name.translated() +
                             "  气温 " + print_temperature( weather.temperature ), [&]( JsonOut &out ) {
                out.member( "weather", last_weather );
            } );
        }
    }
    const int now = to_turn<int>( calendar::turn );
    for( auto &[slot, t] : targets ) {
        const bool inside = get_map().inbounds( t.pos );
        // Remote actors only move when simulated. Also sample periodically to
        // catch transfers, and on transitions even if the clock has not advanced.
        const int cadence = inside ? ( t.type == "fire" ? 5 : 1 ) : 30;
        const bool player_moved = t.type == "player" && get_avatar().pos_abs() != t.pos;
        if( !force && !player_moved && inside == t.inside && !t.dirty && now >= t.last_sample &&
            now - t.last_sample < cadence ) {
            continue;
        }
        const target prev = t;
        t.inside = inside;
        t.dirty = false;
        t.last_sample = now;
        t.current = sample( t );
        if( t.current || t.dead || !inside || !prev.inside || t.type == "fire" ) {
            t.missing_since = -1;
            t.missing_reported = false;
        } else if( t.missing_since < 0 ) {
            t.missing_since = now;
        } else if( !t.missing_reported && now - t.missing_since >= 2 ) {
            t.missing_reported = true;
            telemetry::emit( "anomaly", "[" + slot + "] " + t.label +
                             "  泡泡内连续两秒无法定位，最后位置 " + t.pos.to_string(), [&]( JsonOut &out ) {
                fields( out, slot, t, true );
            } );
        }
        publish( slot, t, force ? nullptr : &prev );
    }
}

void death( const Creature &who )
{
    for( auto &[slot, t] : targets ) {
        if( !t.dead && matches_creature( who, t ) ) {
            const target prev = t;
            inspect_creature( t, who );
            t.dead = t.current = true;
            t.inside = get_map().inbounds( t.pos );
            const auto delta = t.pos - get_avatar().pos_abs();
            t.distance = std::max( std::abs( delta.x() ), std::abs( delta.y() ) );
            t.confirmed = to_turn<int>( calendar::turn );
            publish( slot, t, &prev );
        }
    }
}

void escaped( const Creature &who, int occurred )
{
    for( auto &[slot, t] : targets ) {
        if( matches_creature( who, t ) ) {
            t.dirty = true;
            telemetry::emit( "travel", "[" + slot + "] " + t.label + "  脱离接触 " +
                             who.pos_abs().to_string(), [&]( JsonOut &out ) {
                out.member( "slot", slot );
                out.member( "stage", "脱离" );
                out.member( "occurred", occurred );
                out.member( "position", who.pos_abs() );
            } );
        }
    }
}

void remains( const Creature &who, const item &body )
{
    for( const auto &[slot, t] : targets ) {
        if( matches_creature( who, t ) && body.is_corpse() ) {
            const int count = static_cast<int>( body.all_items_ptr().size() );
            telemetry::emit( "remains", "[" + slot + "] " + t.label + "  已放置遗体，内含 " +
                             std::to_string( count ) + " 件物品（含嵌套物品）", [&]( JsonOut &out ) {
                out.member( "slot", slot );
                out.member( "stage", "遗体" );
                out.member( "occurred", to_turn<int>( body.birthday() ) );
                out.member( "items", count );
            } );
        }
    }
}

void travel( const Creature &who, const tripoint_abs_ms &from, const tripoint_abs_ms &to,
             int occurred, bool fleeing, const std::string &stage )
{
    for( auto &[slot, t] : targets ) {
        if( matches_creature( who, t ) ) {
            t.dirty = true;
            const std::string kind = !stage.empty() ? stage : fleeing ? "撤退" : "追击";
            telemetry::emit( "travel", "[" + slot + "] " + t.label + "  " + kind + " " +
                             from.to_string() + " → " + to.to_string(), [&]( JsonOut &out ) {
                out.member( "slot", slot );
                out.member( "stage", kind );
                out.member( "occurred", occurred );
                out.member( "position", to );
                out.member( "fleeing", fleeing );
            } );
        }
    }
}

void combat( const Creature &attacker, const Creature &victim, int damage,
             const std::string &event, int occurred, int round, bool catch_up, int spent, int ammo )
{
    for( auto &[slot, t] : targets ) {
        if( !matches_creature( attacker, t ) && !matches_creature( victim, t ) ) {
            continue;
        }
        t.dirty = true;
        const bool fire = &attacker == &victim;
        const std::string source = fire ? "明火" : attacker.get_name();
        const std::string dest = victim.get_name();
        const std::string info = spent ? "  射击，耗弹 " + std::to_string( spent ) +
                                 "，余弹 " + std::to_string( ammo ) + ( damage ? "" : "，未命中" ) : "";
        telemetry::emit( fire ? "environment" : "combat",
                         "[" + slot + "] " + source + " → " + dest + info + "  伤害 " + std::to_string( damage ),
        [&]( JsonOut &out ) {
            out.member( "slot", slot );
            out.member( "attacker", source );
            out.member( "victim", dest );
            out.member( "damage", damage );
            if( !event.empty() ) {
                out.member( "event_id", event );
                out.member( "action_id", event + "/" + std::to_string( round ) );
                out.member( "occurred", occurred );
                out.member( "round", round );
                const std::string phase = catch_up ? "补算" : "后台";
                out.member( "stage", phase + ( spent ? "射击" : "近战" ) );
                if( spent ) {
                    out.member( "spent", spent );
                    out.member( "remaining", ammo );
                }
                out.member( "from", attacker.pos_abs() );
                out.member( "to", victim.pos_abs() );
            }
        } );
    }
}

void write( JsonOut &out, bool playing )
{
    if( playing ) {
        sample_changes();
    }
    out.member( "targets" );
    out.start_array();
    for( const auto &[slot, t] : targets ) {
        out.start_object();
        fields( out, slot, t, playing );
        out.end_object();
    }
    out.end_array();
}

std::vector<std::pair<tripoint_bub_ms, std::string>> markers()
{
    std::vector<std::pair<tripoint_bub_ms, std::string>> result;
    for( const auto &[slot, t] : targets ) {
        const map &here = get_map();
        if( t.type == "fire" ) {
            if( here.inbounds( t.pos ) && get_avatar().sees( here, here.get_bub( t.pos ) ) ) {
                result.emplace_back( here.get_bub( t.pos ), slot );
            }
        } else if( const Creature *who = locate( t, true ) ) {
            if( who->is_avatar() || get_avatar().sees( here, *who ) ) {
                result.emplace_back( here.get_bub( who->pos_abs() ), slot );
            }
        }
    }
    return result;
}

void clear()
{
    targets.clear();
    last_weather.clear();
}
} // namespace automation::tracking
