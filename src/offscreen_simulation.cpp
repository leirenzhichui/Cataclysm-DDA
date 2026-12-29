#include "offscreen_simulation.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <map>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

#include "animal_needs.h"
#include "automation_ecology.h"
#include "animal_habitat.h"
#include "animal_population.h"
#include "animal_region.h"
#include "automation_telemetry.h"
#include "automation_watch.h"
#include "bodypart.h"
#include "calendar.h"
#include "character.h"
#include "character_id.h"
#include "coordinates.h"
#include "creature.h"
#include "creature_tracker.h"
#include "field.h"
#include "field_type.h"
#include "damage.h"
#include "flag.h"
#include "game.h"
#include "horde_region.h"
#include "horde_simulation.h"
#include "item.h"
#include "item_location.h"
#include "itype.h"
#include "math_parser_diag_value.h"
#include "json.h"
#include "line.h"
#include "map.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "mapdata.h"
#include "memory_fast.h"
#include "mongroup.h"
#include "monster.h"
#include "mtype.h"
#include "npc.h"
#include "omdata.h"
#include "options.h"
#include "offscreen_anomaly.h"
#include "offscreen_wilderness.h"
#include "offscreen_events.h"
#include "offscreen_history.h"
#include "offscreen_life.h"
#include "offscreen_settlement.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "player_activity.h"
#include "point.h"
#include "simulation_performance.h"
#include "submap.h"
#include "trap.h"
#include "type_id.h"

bool offscreen_timed_work( const npc &worker )
{
    static const activity_id chop_logs( "ACT_CHOP_LOGS" );
    static const activity_id chop_planks( "ACT_CHOP_PLANKS" );
    static const activity_id chop_tree( "ACT_CHOP_TREE" );
    const activity_id &id = worker.activity.id();
    return ( id == chop_logs || id == chop_planks || id == chop_tree ) &&
           get_option<bool>( "OFFSCREEN_SIMULATION" );
}

namespace
{
using offscreen::tactic;
constexpr int sight = 6;
constexpr int hearing = 14;
constexpr int refuge_range = 10;
const ter_str_id closed_door( "t_door_c" );
const ter_str_id opened_door( "t_door_o" );
constexpr int near_range = 500;
constexpr int regional_range = 2000;
constexpr int work_budget = 64;
constexpr time_duration tick = 30_seconds;
constexpr time_duration regional_tick = 5_minutes;
constexpr std::array<point, 4> directions = { point::north, point::east, point::south, point::west };

const ter_str_id dirt( "t_dirt" );
const ter_str_id open_air( "t_open_air" );
const efftype_id tied( "tied" );
const efftype_id ridden( "ridden" );

bool inside( const point_sm_ms &p )
{
    return p.x() >= 0 && p.y() >= 0 && p.x() < SEEX && p.y() < SEEY;
}

point_sm_ms offset( const tripoint_abs_ms &p )
{
    return project_remain<coords::sm>( p.xy() ).remainder;
}

bool protected_tile( const submap &sm, const point_sm_ms &p )
{
    const ter_t &ter = sm.get_ter( p ).obj();
    const furn_t &furn = sm.get_furn( p ).obj();
    return ter.has_flag( ter_furn_flag::TFLAG_FIRE_CONTAINER ) ||
           furn.has_flag( ter_furn_flag::TFLAG_FIRE_CONTAINER ) ||
           ter.has_flag( ter_furn_flag::TFLAG_SWIMMABLE ) ||
           furn.has_flag( ter_furn_flag::TFLAG_SEALED );
}

bool can_enter( const submap &sm, const point_sm_ms &p )
{
    const ter_t &ter = sm.get_ter( p ).obj();
    return ter.movecost > 0 && sm.get_furn( p ).obj().movecost >= 0 &&
           !ter.has_flag( ter_furn_flag::TFLAG_NO_FLOOR ) &&
           !ter.has_flag( ter_furn_flag::TFLAG_DEEP_WATER ) &&
           !sm.get_field( p ).find_field( fd_fire );
}

std::vector<point_sm_ms> fires_in( const submap &sm )
{
    std::vector<point_sm_ms> result;
    if( sm.field_count > 0 ) {
        for( int x = 0; x < SEEX; ++x ) {
            for( int y = 0; y < SEEY; ++y ) {
                const point_sm_ms p( x, y );
                if( sm.get_field( p ).find_field( fd_fire ) ) {
                    result.push_back( p );
                }
            }
        }
    }
    return result;
}

// -1 is an ordinary spark. Non-negative values count the remaining
// grass-to-grass steps. A new grass fire cannot jump into trees or buildings.
bool ignite( submap &sm, const point_sm_ms &p, const tripoint_abs_ms &pos, int left )
{
    if( protected_tile( sm, p ) || sm.get_field( p ).find_field( fd_fire ) ) {
        return false;
    }
    const bool natural = offscreen::wild::fuel( pos, sm, p );
    if( !natural && ( left >= 0 || !( sm.get_ter( p ).obj().is_flammable() ||
                                      sm.get_furn( p ).obj().is_flammable() ) ) ) {
        return false;
    }
    sm.ensure_nonuniform();
    if( sm.get_field( p ).add_field( fd_fire, 1 ) ) {
        ++sm.field_count;
        if( natural ) {
            offscreen::wild::spread( pos, left < 0 ? 2 : left );
        }
        return true;
    }
    return false;
}

template<typename P>
void spark( std::map<P, int> &sparks, const P &pos, int left )
{
    auto it = sparks.emplace( pos, left );
    if( !it.second ) {
        int &prev = it.first->second;
        prev = prev == -1 || left == -1 ? -1 : std::max( prev, left );
    }
}

// Hand off between buckets only after the whole batch. Inserting while iterating
// monster_map could rehash it or let a traveller act twice in a single tick.
struct transfers {
    std::map<monster *, tripoint_abs_ms> moves;
    std::map<tripoint_abs_ms, int> sparks;
};

void burn( submap &sm, const tripoint_abs_ms &origin, time_duration elapsed, transfers *edges,
           bool fire_tick, time_point when )
{
    const simulation_performance::scope timing( simulation_performance::phase::fire );
    // Snapshot first: new flames cannot propagate again in the same step.
    const auto fires = fires_in( sm );
    std::map<point_sm_ms, int> sparks;
    for( const point_sm_ms &p : fires ) {
        field &fields = sm.get_field( p );
        field_entry &fire = *fields.find_field( fd_fire );
        const time_duration age = fire.mod_field_age( elapsed );
        const bool contained = protected_tile( sm, p );
        const ter_t &ter = sm.get_ter( p ).obj();
        const furn_t &furn = sm.get_furn( p ).obj();
        const auto abs = origin + p.raw();
        const bool natural = !contained && offscreen::wild::fuel( abs, sm, p );
        const bool fuel = !contained && ( natural || ter.is_flammable() || furn.is_flammable() );
        const int remaining = natural ? offscreen::wild::remaining( abs ) : 0;
        if( fire_tick && !contained && ( natural ? remaining > 0 :
                                         ( fuel || fire.get_field_intensity() >= 2 ) ) ) {
            const int left = natural ? remaining - 1 : -1;
            for( const point &dir : directions ) {
                const point_sm_ms dest = p + dir;
                if( inside( dest ) ) {
                    spark( sparks, dest, left );
                } else if( edges ) {
                    spark( edges->sparks, origin + dest.raw(), left );
                }
            }
        }
        if( age < ( fuel ? 4_minutes : 2_minutes ) ) {
            continue;
        }
        offscreen::wild::exhausted( abs, sm, p, when );
        if( fuel && furn.is_flammable() ) {
            sm.set_furn( p, furn_str_id::NULL_ID() );
        }
        if( !natural && fuel && ter.is_flammable() ) {
            // Use the data-defined wreckage when possible. A null bash target
            // means that the old floor is gone, never put t_null into the map.
            ter_id result = sm.get_ter( p );
            for( int i = 0; i < 5 && result.obj().is_flammable(); ++i ) {
                const auto &bash = result.obj().bash;
                if( !bash || bash->ter_set.is_null() ) {
                    result = origin.z() > 0 ? open_air.id() : dirt.id();
                    break;
                }
                result = bash->ter_set.id();
            }
            sm.set_ter( p, result );
        }
        if( fields.remove_field( fd_fire ) ) {
            --sm.field_count;
        }
    }
    for( const auto &[p, left] : sparks ) {
        ignite( sm, p, origin + p.raw(), left );
    }
}

struct actor {
    monster *mon;
    npc *person;

    Creature &creature() const {
        return mon ? static_cast<Creature &>( *mon ) : static_cast<Creature &>( *person );
    }

    bool alive() const {
        return mon ? !mon->is_dead() : !person->marked_for_death && !person->is_dead();
    }

    bool hostile( const actor &other ) const {
        if( person && other.mon ) {
            return other.mon->attitude_to( *person ) == Creature::Attitude::HOSTILE;
        }
        return creature().attitude_to( other.creature() ) == Creature::Attitude::HOSTILE;
    }

    void hurt( int amount ) const {
        if( mon ) {
            mon->set_hp( std::max( 0, mon->get_hp() - amount ) );
        } else {
            const int hp = std::max( 0, person->get_part_hp_cur( body_part_torso ) - amount );
            person->set_part_hp_cur( body_part_torso, hp );
            if( hp == 0 ) {
                person->marked_for_death = true;
            }
        }
    }

    int attack() const {
        if( mon ) {
            return mon->type->melee_dice * ( mon->type->melee_sides + 1 ) / 2;
        }
        return std::max( 1, person->get_str() / 2 );
    }

    bool mobile() const {
        if( mon ) {
            return !mon->has_flag( mon_flag_IMMOBILE ) && !mon->has_flag( mon_flag_AQUATIC ) &&
                   !mon->has_flag( mon_flag_NEVER_WANDER ) && !mon->has_effect( tied ) &&
                   !mon->has_effect( ridden ) && !mon->movement_impaired() && !mon->is_pet();
        }
        return !person->is_stationary() && !person->activity && !person->in_sleep_state() &&
               !person->in_vehicle && !person->is_mounted();
    }

    void move( const tripoint_abs_ms &to ) const {
        if( mon ) {
            const tripoint_abs_ms goal = mon->get_dest();
            const bool keep = mon->has_dest() && goal != to;
            const auto old = mon->pos_abs();
            mon->spawn( to );
            automation::ecology::moved( *mon, old );
            horde_region::moved( *mon, old );
            if( keep ) {
                mon->set_dest( goal );
            }
        } else {
            person->spawn_at_precise( to );
        }
    }
};

int distance_xy( const tripoint_abs_ms &a, const tripoint_abs_ms &b )
{
    return std::abs( a.x() - b.x() ) + std::abs( a.y() - b.y() );
}

// A batch contains one submap and the occupied edges that touch it. References
// stay valid until all actions finish and the caller applies map transfers.
struct area_state {
    overmap *om;
    tripoint_om_sm key;
    submap *sm;
    time_point last;
    offscreen::clock *clock;
    int start;
    int people = 0;
    int monsters = 0;
    int steps = 0;
    offscreen::settlement::group house = {};
};

struct participant {
    actor unit;
    area_state *area;
    std::string id;
    area_state *original = nullptr;
    bool survival = false;
    basecamp *camp = nullptr;
    bool animal = false;
    bool approaching = false;
    int horde_age = -1; // enabled time at the end of this encounter
};

struct encounter {
    time_point until;
    std::map<tripoint_abs_sm, area_state> areas;
    std::vector<participant> units;
    std::set<tripoint_abs_ms> occupied;
    bool noise = get_option<bool>( "OFFSCREEN_GUNFIRE" );
    bool escape = get_option<bool>( "OFFSCREEN_ESCAPE" );
    bool npc_conflict = get_option<bool>( "OFFSCREEN_NPC_CONFLICT" );
    bool monster_conflict = get_option<bool>( "OFFSCREEN_MONSTER_CONFLICT" );
    bool migration = get_option<bool>( "OFFSCREEN_MIGRATION" );
    bool survival = get_option<bool>( "OFFSCREEN_SURVIVAL" );
    bool settlements = get_option<bool>( "OFFSCREEN_SETTLEMENTS" );
    bool camp_rations = survival && get_option<bool>( "OFFSCREEN_CAMP_RATIONS" );
    bool resupply = get_option<bool>( "OFFSCREEN_RESUPPLY" );
    bool scavenge = get_option<bool>( "OFFSCREEN_SCAVENGE" );
};

bool ordinary( const npc &who )
{
    return !who.is_hallucination() && who.get_unique_id().empty() && !who.is_shopkeeper() &&
           who.chatbin.missions_assigned.empty() && who.mission != NPC_MISSION_SHELTER;
}

bool opponents( const actor &a, const actor &b, const encounter &batch )
{
    if( a.person && b.person ) {
        return batch.npc_conflict && ordinary( *a.person ) && ordinary( *b.person ) &&
               ( a.hostile( b ) || b.hostile( a ) );
    }
    if( a.mon && b.mon ) {
        if( !batch.monster_conflict ) {
            return false;
        }
        if( animal_needs::potential_prey( *a.mon, *b.mon ) ) {
            return animal_needs::hunting( *a.mon, *b.mon );
        }
    }
    return a.hostile( b );
}

int separation( const tripoint_abs_ms &a, const tripoint_abs_ms &b )
{
    return std::max( std::abs( a.x() - b.x() ), std::abs( a.y() - b.y() ) );
}

bool adjacent( const tripoint_abs_ms &a, const tripoint_abs_ms &b )
{
    return a.z() == b.z() && std::abs( a.x() - b.x() ) <= 1 && std::abs( a.y() - b.y() ) <= 1 &&
           a != b;
}

bool open_square( const tripoint_abs_ms &pos )
{
    const submap *sm = MAPBUFFER.lookup_submap( project_to<coords::sm>( pos ) );
    if( !sm ) {
        return false;
    }
    const point_sm_ms p = offset( pos );
    const ter_t &ter = sm->get_ter( p ).obj();
    return ter.movecost > 0 && sm->get_furn( p ).obj().movecost >= 0 &&
           !ter.has_flag( ter_furn_flag::TFLAG_NO_FLOOR );
}

// A diagonal through a closed corner must not bypass walls. Unknown terrain
// does not count as a route. This query never generates an unexplored map.
bool contact( const tripoint_abs_ms &a, const tripoint_abs_ms &b )
{
    if( !adjacent( a, b ) || !open_square( a ) || !open_square( b ) ) {
        return false;
    }
    return a.x() == b.x() || a.y() == b.y() ||
           open_square( tripoint_abs_ms( a.x(), b.y(), a.z() ) ) ||
           open_square( tripoint_abs_ms( b.x(), a.y(), a.z() ) );
}

void gather( encounter &batch, overmap &om, const tripoint_om_sm &key, submap &sm,
             time_point last, time_point until )
{
    const tripoint_abs_sm pos = project_combine( om.pos(), key );
    const int start = -to_turns<int>( offscreen::enabled_elapsed( last, until ) );
    auto result = batch.areas.emplace( pos, area_state{ &om, key, &sm, last,
                                        &offscreen::progress( pos, last ), start } );
    area_state &area = result.first->second;
    auto range = om.monster_map.equal_range( key );
    for( auto it = range.first; it != range.second; ++it ) {
        monster &mon = it->second;
        // A pending corpse is materialized on load without a creature slot.
        if( mon.is_dead() ) {
            continue;
        }
        batch.occupied.insert( mon.pos_abs() );
        if( mon.pos_abs_sm() == pos && !mon.is_hallucination() &&
            mon.mission_ids.empty() && !mon.has_flag( mon_flag_QUEEN ) ) {
            batch.units.push_back( { { &mon, nullptr }, &area, {} } );
            ++area.monsters;
        }
    }
    for( const auto &who : om.get_npcs() ) {
        if( !who || who->pos_abs_sm() != pos ) {
            continue;
        }
        batch.occupied.insert( who->pos_abs() );
        if( !who->is_active() && !who->has_companion_mission() && who->mission != NPC_MISSION_TRAVELLING &&
            !who->is_dead() && !who->marked_for_death ) {
            batch.units.push_back( { { nullptr, who.get() }, &area,
                                     "n" + std::to_string( who->getID().get_value() ) } );
            ++area.people;
        }
    }
}

item *loaded_gun( npc &who, int range );

void include_neighbors( overmapbuffer &buffer, encounter &batch, time_point until )
{
    // A fire may be scheduled before the civilian across the boundary.
    // Gather them before burning so both orders see the same initial danger.
    if( batch.escape && !batch.areas.empty() ) {
        const auto &initial = *batch.areas.begin();
        const auto origin = project_to<coords::ms>( initial.first );
        for( const auto &fire : fires_in( *initial.second.sm ) ) {
            for( const auto &dir : directions ) {
                const auto tile = origin + fire.raw() + dir;
                const auto dest = project_to<coords::sm>( tile );
                if( batch.areas.count( dest ) ) {
                    continue;
                }
                point_abs_om region;
                tripoint_om_sm key;
                std::tie( region, key ) = project_remain<coords::om>( dest );
                overmap *om = buffer.get_existing( region );
                if( !om || !om->offscreen_updates.count( key ) || om->offscreen_updates.at( key ) >= until ) {
                    continue;
                }
                const auto &npcs = om->get_npcs();
                if( std::any_of( npcs.begin(), npcs.end(), [&]( const auto &n ) {
                    return n && !n->is_active() && !n->is_dead() && n->pos_abs() == tile;
                } ) ) {
                    if( submap *other = MAPBUFFER.lookup_submap( dest ) ) {
                        gather( batch, *om, key, *other, om->offscreen_updates.at( key ), until );
                    }
                }
            }
        }
    }
    // Only extend contact range for encounters involving a human.
    // An index is used because gather can grow the vector.
    for( size_t i = 0; i < batch.units.size(); ++i ) {
        const tripoint_abs_ms p = batch.units[i].unit.creature().pos_abs();
        const bool human = batch.units[i].unit.person != nullptr;
        const bool shooter = batch.noise && human && loaded_gun( *batch.units[i].unit.person, 1 );
        const bool listener = batch.noise && !human && batch.units[i].unit.mon->can_hear();
        const int radius = ( human && batch.noise ) || listener ? hearing : sight;
        const auto first = project_to<coords::sm>( p - point( radius, radius ) );
        const auto last = project_to<coords::sm>( p + point( radius, radius ) );
        for( int x = first.x(); x <= last.x(); ++x ) {
            for( int y = first.y(); y <= last.y(); ++y ) {
                const tripoint_abs_sm dest( x, y, p.z() );
                if( batch.areas.count( dest ) ) {
                    continue;
                }
                point_abs_om region;
                tripoint_om_sm key;
                std::tie( region, key ) = project_remain<coords::om>( dest );
                overmap *om = buffer.get_existing( region );
                if( !om ) {
                    continue;
                }
                auto pending = om->offscreen_updates.find( key );
                if( pending == om->offscreen_updates.end() || pending->second >= until ) {
                    continue;
                }
                // The last shot may have emptied the gun. A trip already
                // underway still links the two areas on the next update.
                const int reach = shooter || ( human && batch.noise && offscreen::responding_to( dest, p ) ) ?
                                  hearing : sight;
                const auto range = om->monster_map.equal_range( key );
                const auto &npcs = om->get_npcs();
                if( !std::any_of( range.first, range.second, [&]( const auto &m ) {
                    return !m.second.is_dead() && ( human ? separation( p, m.second.pos_abs() ) <= reach :
                                                   ( batch.monster_conflict && separation( p, m.second.pos_abs() ) <= sight &&
                                                     ( animal_needs::potential_prey( *batch.units[i].unit.mon, m.second ) ||
                                                       animal_needs::potential_prey( m.second, *batch.units[i].unit.mon ) ||
                                                       batch.units[i].unit.mon->attitude_to( m.second ) == Creature::Attitude::HOSTILE ||
                                                       m.second.attitude_to( *batch.units[i].unit.mon ) == Creature::Attitude::HOSTILE ) ) );
                } ) && !std::any_of( npcs.begin(), npcs.end(), [&]( const auto &n ) {
                    return n && n->pos_abs_sm() == dest && !n->is_active() && !n->is_dead() &&
                           ( separation( p, n->pos_abs() ) <= sight ||
                             ( listener && separation( p, n->pos_abs() ) <= hearing &&
                               ( loaded_gun( *n, 1 ) || offscreen::responding_to( project_to<coords::sm>( p ),
                                       n->pos_abs() ) ) ) );
                } ) ) {
                    // Include an adjacent tracked fire even if this tile has no occupants.
                    const submap *nearby = human && batch.escape ? MAPBUFFER.lookup_submap( dest ) : nullptr;
                    if( !nearby || !nearby->field_count || fires_in( *nearby ).empty() ) {
                        continue;
                    }
                }
                if( submap *other = MAPBUFFER.lookup_submap( dest ) ) {
                    gather( batch, *om, key, *other, pending->second, until );
                }
            }
        }
    }
}

void move_actor( participant &person, const participant *target, encounter &batch,
                 int when, transfers *edges )
{
    const actor &a = person.unit;
    if( !a.mobile() || ( edges && a.mon && edges->moves.count( a.mon ) ) ||
        ( person.horde_age >= 0 && !person.area->sm->vehicles.empty() ) ) {
        return;
    }
    const tripoint_abs_ms pos = a.creature().pos_abs();
    const bool following = target || ( a.mon && a.mon->has_dest() );
    const tripoint_abs_ms goal = target ? target->unit.creature().pos_abs() :
                                 a.mon ? a.mon->get_dest() : pos;
    if( !following && a.person && a.person->mission != NPC_MISSION_NULL ) {
        return;
    }
    const unsigned start = ( static_cast<unsigned>( when / 30 ) * 2654435761U +
                             static_cast<unsigned>( pos.x() ) * 374761393U +
                             static_cast<unsigned>( pos.y() ) * 668265263U ) >> 30;
    for( unsigned i = 0; i < directions.size(); ++i ) {
        const point dir = directions[( start + i ) % directions.size()];
        const tripoint_abs_ms to = pos + dir;
        if( batch.occupied.count( to ) ||
            ( following && distance_xy( to, goal ) >= distance_xy( pos, goal ) ) ) {
            continue;
        }
        const point_sm_ms dest = offset( pos ) + dir;
        if( !inside( dest ) ) {
            if( edges && a.mon ) {
                edges->moves.emplace( a.mon, to );
                break;
            }
            continue;
        }
        if( can_enter( *person.area->sm, dest ) ) {
            batch.occupied.erase( pos );
            batch.occupied.insert( to );
            a.move( to );
            if( person.horde_age >= 0 ) {
                automation::tracking::travel( *a.mon, pos, to, when, false,
                                              following ? "追踪旧目标" : "附近游荡" );
            }
            break;
        }
    }
}
struct intent {
    participant *target = nullptr;
    offscreen::action *action = nullptr;
    bool work = false;
    bool hold = false;
};

bool available( const participant &p, int at, transfers *edges )
{
    return p.area->start <= at && p.unit.alive() &&
           !( edges && p.unit.mon && edges->moves.count( p.unit.mon ) );
}

// Keep the first pass conservative: unknown tiles, sealed corners, occupied
// firing lanes and vehicles never count as clear. Do not invoke live-map AI.
bool clear_lane( const encounter &batch, const tripoint_abs_ms &from, const tripoint_abs_ms &to )
{
    if( from.z() != to.z() || from == to || separation( from, to ) > sight ) {
        return false;
    }
    tripoint_abs_ms prev = from;
    for( const tripoint &raw : line_to( from.raw(), to.raw() ) ) {
        const tripoint_abs_ms tile( raw );
        if( !contact( prev, tile ) || ( tile != to && batch.occupied.count( tile ) ) ) {
            return false;
        }
        const submap *sm = MAPBUFFER.lookup_submap( project_to<coords::sm>( tile ) );
        const auto pt = offset( tile );
        if( !sm || !sm->vehicles.empty() || !sm->get_ter( pt ).obj().transparent ||
            ( sm->get_furn( pt ) != furn_str_id::NULL_ID() && !sm->get_furn( pt ).obj().transparent ) ) {
            return false;
        }
        prev = tile;
    }
    return true;
}

// Draw by action identity, independently of scheduler cadence and global RNG.
int roll_percent( const std::string &id, const offscreen::action &action, unsigned purpose )
{
    unsigned value = g->get_seed() ^ purpose;
    for( unsigned char ch : id + "/" + action.target ) {
        value = ( value ^ ch ) * 16777619U;
    }
    value ^= static_cast<unsigned>( action.began ) + 2654435761U * action.round;
    value ^= value >> 16;
    value *= 2246822519U;
    value ^= value >> 13;
    return static_cast<int>( value % 100 );
}

item *loaded_gun( npc &who, int range )
{
    item *gun = who.get_wielded_item().get_item();
    if( !gun || !gun->is_gun() || gun->is_broken() || gun->has_link_data() ||
        gun->get_gun_energy_drain() > 0_kJ || gun->has_flag( flag_USE_UPS ) ||
        gun->ammo_required() <= 0 || gun->ammo_remaining() < gun->ammo_required() ||
        !gun->ammo_data() || gun->gun_range() < range ||
        ( who.is_player_ally() && !who.rules.has_flag( ally_rule::use_guns ) ) ) {
        return nullptr;
    }
    // Auto-ejection needs an active map. Don't discard an ejecting magazine.
    const item *mag = gun->magazine_current();
    return mag && mag->has_flag( flag_MAG_EJECT ) ? nullptr : gun;
}

bool occupied_at( const overmap &om, const tripoint_om_sm &key, const tripoint_abs_ms &pos );

// A crossing is allowed into an existing, unoccupied neighboring submap.
// Do not claim a live area or silently advance an unrelated pending event.
bool passable( const encounter &batch, const tripoint_abs_ms &to, bool background,
               bool doors = false )
{
    if( batch.occupied.count( to ) ) {
        return false;
    }
    const auto dest = project_to<coords::sm>( to );
    const auto area = batch.areas.find( dest );
    const submap *sm = nullptr;
    if( area == batch.areas.end() ) {
        if( get_map().inbounds( to ) && ( background || get_creature_tracker().creature_at( to ) ) ) {
            return false;
        }
        point_abs_om region;
        tripoint_om_sm key;
        std::tie( region, key ) = project_remain<coords::om>( dest );
        overmap *om = overmap_buffer.get_existing( region );
        if( !om || om->offscreen_updates.count( key ) || om->monster_map.count( key ) ||
            occupied_at( *om, key, to ) ) {
            return false;
        }
        sm = MAPBUFFER.lookup_submap( dest );
        if( !sm || sm->field_count ) {
            return false;
        }
    } else {
        sm = area->second.sm;
    }
    const auto pt = offset( to );
    const bool simple_door = doors && sm->get_ter( pt ) == closed_door.id() &&
                             sm->get_furn( pt ) == furn_str_id::NULL_ID().id() &&
                             sm->get_field( pt ).field_count() == 0;
    return sm->vehicles.empty() && ( can_enter( *sm, pt ) || simple_door );
}

// Compare the same set of hostile actors for every possible exit. A strictly
// improving score prevents oscillation when the nearest threat changes sides.
// Maximize distance from the closest enemy first, then favor an open flank.
std::pair<int, int> safety( const participant &p, const tripoint_abs_ms &tile,
                            const encounter &batch, int at, transfers *edges )
{
    int nearest = sight + 1;
    int pressure = 0;
    for( const participant &other : batch.units ) {
        if( &p == &other || !available( other, at, edges ) || !opponents( p.unit, other.unit, batch ) ) {
            continue;
        }
        const auto enemy = other.unit.creature().pos_abs();
        if( separation( p.unit.creature().pos_abs(), enemy ) > sight ) {
            continue;
        }
        const int d = separation( tile, enemy );
        nearest = std::min( nearest, d );
        pressure += ( sight + 1 - d ) * ( sight + 1 - d ) * 4 +
                    2 * ( sight + 1 ) - distance_xy( tile, enemy );
    }
    return { nearest, -pressure };
}

tripoint_abs_ms next_step( const participant &p, const participant &target, const encounter &batch,
                           bool fleeing, int at, transfers *edges )
{
    const auto pos = p.unit.creature().pos_abs();
    const auto threat = target.unit.creature().pos_abs();
    auto result = pos;
    const auto score = [&]( const tripoint_abs_ms &tile ) {
        return fleeing ? safety( p, tile, batch, at, edges ) :
               std::make_pair( -distance_xy( tile, threat ), -separation( tile, threat ) );
    };
    auto best = score( pos );
    for( const point &dir : directions ) {
        const auto dest = pos + dir;
        const auto candidate = score( dest );
        if( candidate <= best || ( fleeing && candidate.first <= 1 ) ||
            !passable( batch, dest, edges != nullptr ) ) {
            continue;
        }
        result = dest;
        best = candidate;
    }
    return result;
}

void linked_event( const std::string &kind, const std::string &text, const tripoint_abs_ms &pos,
                   const tripoint_abs_ms &goal, int when, const std::string &id )
{
    if( automation::telemetry::recording() ) {
        automation::telemetry::emit( "linked", text + " " + pos.to_string() + " → " + goal.to_string(),
        [&]( JsonOut &out ) {
            out.member( "effect", kind );
            out.member( "occurred", when );
            out.member( "actor", id );
            out.member( "from", pos );
            out.member( "to", goal );
        } );
    }
}

bool danger_at( const encounter &batch, const tripoint_abs_ms &p, int at )
{
    const auto found = batch.areas.find( project_to<coords::sm>( p ) );
    if( found == batch.areas.end() || found->second.start > at ) {
        return false;
    }
    const submap &sm = *found->second.sm;
    return sm.field_count && sm.get_field( offset( p ) ).find_field( fd_fire ) &&
           !protected_tile( sm, offset( p ) );
}

bool exposed( const encounter &batch, const tripoint_abs_ms &p, int at )
{
    return danger_at( batch, p, at ) || std::any_of( directions.begin(), directions.end(),
    [&]( const point &dir ) {
        return danger_at( batch, p + dir, at );
    } );
}

bool refuge( const tripoint_abs_ms &p )
{
    const submap *sm = MAPBUFFER.lookup_submap( project_to<coords::sm>( p ) );
    if( !sm || !can_enter( *sm, offset( p ) ) ) {
        return false;
    }
    const auto t = sm->get_ter( offset( p ) );
    return t != opened_door.id() && t->has_flag( ter_furn_flag::TFLAG_INDOORS );
}

// Search only known squares. Return one step and recheck at its deadline;
// intervening fire, creatures and doors can invalidate a previously good path.
tripoint_abs_ms route_step( const participant &p, const encounter &batch, int at, bool background,
                            const tripoint_abs_ms &goal, int limit, tripoint_abs_ms *home = nullptr )
{
    const bool fleeing = p.unit.person != nullptr;
    const auto start = p.unit.creature().pos_abs();
    struct node {
        tripoint_abs_ms pos;
        tripoint_abs_ms first;
        int depth;
    };
    std::vector<node> queue{ { start, start, 0 } };
    std::set<tripoint_abs_ms> seen{ start };
    auto fallback = start;
    for( size_t i = 0; i < queue.size(); ++i ) {
        const node cur = queue[i];
        if( !fleeing && ( cur.pos == goal || contact( cur.pos, goal ) ) ) {
            return cur.first;
        }
        if( fleeing && cur.depth && !exposed( batch, cur.pos, at ) ) {
            if( refuge( cur.pos ) && ( !home || *home == start || cur.pos == *home ) ) {
                if( home ) {
                    *home = cur.pos;
                }
                return cur.first;
            }
            if( !home && fallback == start && exposed( batch, start, at ) ) {
                fallback = cur.first;
            }
        }
        if( cur.depth >= limit ) {
            continue;
        }
        for( const auto &dir : directions ) {
            const auto next = cur.pos + dir;
            if( !seen.insert( next ).second ||
                ( !fleeing && distance_xy( next, goal ) + cur.depth > limit ) ) {
                continue;
            }
            const auto area = batch.areas.find( project_to<coords::sm>( next ) );
            if( ( area != batch.areas.end() && area->second.start > at ) ||
                !passable( batch, next, background, fleeing ) ) {
                continue;
            }
            const submap *sm = MAPBUFFER.lookup_submap( project_to<coords::sm>( next ) );
            if( !sm || ( home && ( sm->camp || !sm->partial_constructions.empty() ||
                                   exposed( batch, next, at ) ) ) ||
                sm->get_trap( offset( next ) ) != tr_null ||
                sm->get_field( offset( next ) ).field_count() ) {
                continue;
            }
            queue.push_back( { next, cur.depth ? cur.first : next, cur.depth + 1 } );
        }
    }
    return fallback;
}

void relocate_actor( participant &p, const tripoint_abs_ms &to, encounter &batch,
                     bool fleeing, time_point when, const std::string &stage = {} )
{
    const auto from = p.unit.creature().pos_abs();
    if( to == from ) {
        return;
    }
    const auto dest = project_to<coords::sm>( to );
    auto found = batch.areas.find( dest );
    if( found == batch.areas.end() ) {
        point_abs_om region;
        tripoint_om_sm key;
        std::tie( region, key ) = project_remain<coords::om>( dest );
        found = batch.areas.emplace( dest, area_state{ overmap_buffer.get_existing( region ), key,
                                   MAPBUFFER.lookup_submap( dest ), when, &offscreen::progress( dest, when ),
                                   to_turns<int>( when - batch.until ) } ).first;
        // simulated() opens coverage at the actual arrival time. Registering
        // at calendar::turn here would incorrectly report a time overlap.
    }
    batch.occupied.erase( from );
    batch.occupied.insert( to );
    if( p.area != &found->second ) {
        --( p.unit.mon ? p.area->monsters : p.area->people );
        p.area = &found->second;
        ++( p.unit.mon ? p.area->monsters : p.area->people );
    }
    const bool moving_home = stage == "migrating" || stage == "resettling";
    if( ( fleeing || moving_home ) && p.area->sm->get_ter( offset( to ) ) == closed_door.id() ) {
        p.area->sm->set_ter( offset( to ), opened_door.id() );
        linked_event( moving_home ? "home_doors" : "doors", moving_home ? "迁居时打开普通木门" : "逃生时打开普通木门",
                      from, to, to_turn<int>( when ), p.id );
    }
    p.unit.move( to );
    if( !stage.empty() ) {
        linked_event( stage, moving_home ? "迁居移动" : fleeing ? "避险移动" : "向枪声移动",
                      from, to, to_turn<int>( when ), p.id );
    }
    automation::tracking::travel( p.unit.creature(), from, to, to_turn<int>( when ), fleeing,
                                  moving_home ? "迁居" : stage == "investigating" ? "循声" :
                                  stage == "evacuating" ? "避险" : "" );
}

bool independent( tactic kind )
{
    return kind >= tactic::investigate;
}

intent seek_safety( participant &p, encounter &batch, int at, int now, transfers *edges,
                    bool in_fire )
{
    const auto pos = p.unit.creature().pos_abs();
    auto &actions = p.area->clock->actions;
    auto &state = actions[p.id];
    if( !in_fire && refuge( pos ) ) {
        if( state.kind != tactic::shelter ) {
            linked_event( "sheltered", "幸存者进入室内避险", pos, pos, now + at, p.id );
            state = { p.id, 0, 0, tactic::shelter, now + at, pos, pos, 30, {} };
        }
        return { nullptr, nullptr, false, true };
    }
    const bool blocked = state.kind == tactic::evacuate && state.attacker_pos == state.target_pos;
    const int taken = state.kind == tactic::evacuate ? state.round : 0;
    const auto next = route_step( p, batch, at, edges != nullptr, pos, refuge_range - taken );
    if( next == pos ) {
        if( in_fire && !blocked ) {
            linked_event( "blocked", "火场暂无安全通路", pos, pos, now + at, p.id );
        }
        if( in_fire ) {
            state = { p.id, 0, 0, tactic::evacuate, now + at, pos, pos, 30, {} };
        } else {
            actions.erase( p.id );
        }
        return { nullptr, nullptr, false, in_fire };
    }
    if( state.kind != tactic::evacuate || state.attacker_pos != pos || blocked ) {
        const int duration = std::clamp( 300 / std::max( 1, p.unit.person->get_speed() ), 2, 15 );
        state = { p.id, 0, taken, tactic::evacuate, now + at, pos, next, duration, {} };
        linked_event( "escape", in_fire ? "发现明火，开始避险" : "脱离交战，寻找邻屋", pos, next,
                      now + at, p.id );
    }
    return { nullptr, &state };
}

constexpr int home_range = 16;
constexpr int survey_seconds = 1800;
constexpr int search_seconds = 600;

bool independent_survivor( const actor &a )
{
    return a.person && !a.person->assigned_camp && a.mobile() && a.person->mission == NPC_MISSION_NULL &&
           !a.person->is_player_ally() && !a.person->is_following() && !a.person->is_travelling() &&
           ordinary( *a.person ) && a.person->chatbin.missions.empty() &&
           a.person->pos_abs().z() == 0;
}

// Take a single, identifiable, non-stackable object. Do not wield, replace
// equipment or drop anything into the player's loaded map on failure.
bool carry_supply( participant &p, submap &sm, const tripoint_abs_ms &tile, item &food,
                   int when, bool water )
{
    npc &who = *p.unit.person;
    const auto pos = who.pos_abs();
    const auto local = offset( tile );
    auto &pile = sm.get_items( local );
    const std::string token = food.get_var( "__offscreen_stock" );
    const std::string type = food.typeId().str();
    item carried = food;
    carried.erase_var( "__offscreen_stock" );
    carried.set_var( "__offscreen_transfer", token );
    if( !who.try_add( carried, nullptr, nullptr, false ) ) {
        return false;
    }
    sm.update_lum_rem( local, food );
    pile.erase( pile.get_iterator_from_pointer( &food ) );
    if( !water ) {
        who.set_value( "__offscreen_collected", token );
    }
    if( automation::telemetry::recording() ) {
        automation::telemetry::emit( "linked", "幸存者带走 " + carried.tname() + " " +
        tile.to_string() + " → " + p.id, [&]( JsonOut &out ) {
            out.member( "effect", water ? "water_carried" : "collected" );
            out.member( "actor", p.id );
            out.member( "occurred", when );
            out.member( "from", tile );
            out.member( "to", pos );
            out.member( "item", type );
            out.member( "transfer", token );
        } );
    }
    return true;
}

bool gather_food( participant &p, encounter &batch, int at, int when )
{
    npc &who = *p.unit.person;
    const auto pos = who.pos_abs();
    for( const auto &dir : { point::zero, point::north, point::east, point::south, point::west } ) {
        const auto tile = pos + dir;
        const auto key = project_to<coords::sm>( tile );
        const auto area = batch.areas.find( key );
        if( area == batch.areas.end() || area->second.start > at || exposed( batch, tile, at ) ) {
            continue;
        }
        submap &sm = *area->second.sm;
        const auto local = offset( tile );
        const auto ter = sm.get_ter( local );
        const auto furn = sm.get_furn( local );
        if( sm.camp || !sm.partial_constructions.empty() || !sm.vehicles.empty() ||
            ( tile != pos && batch.occupied.count( tile ) ) ||
            sm.get_field( local ).field_count() || sm.get_trap( local ) != tr_null ||
            ter->movecost <= 0 || ter->has_flag( ter_furn_flag::TFLAG_SEALED ) ||
            ter->has_flag( ter_furn_flag::TFLAG_WALL ) || ter->has_flag( ter_furn_flag::TFLAG_NO_FLOOR ) ||
            furn->has_flag( ter_furn_flag::TFLAG_PLANT ) || furn->has_flag( ter_furn_flag::TFLAG_SEALED ) ) {
            continue;
        }
        auto &pile = sm.get_items( local );
        for( item &food : pile ) {
            if( !offscreen::history::original_food( food, tile ) || food.birthday() > time_point( when ) ||
                !who.can_pickWeight( food ) || !who.can_stash( food ) ) {
                continue;
            }
            if( carry_supply( p, sm, tile, food, when, false ) ) {
                return true;
            }
        }
    }
    return false;
}

// Query a bounded set of already generated submaps. Empty, unavailable and
// pending neighbors are cached too: a failed search must not run mapgen or
// repeatedly reopen the same missing map archive.
class supply_area
{
    public:
        supply_area( const encounter &batch, int at, bool background ) :
            batch( batch ), at( at ), background( background ) {}

        submap *tile( const tripoint_abs_ms &pos, const tripoint_abs_ms &start ) {
            if( pos != start && ( batch.occupied.count( pos ) ||
                                 ( get_map().inbounds( pos ) && ( background ||
                                         get_creature_tracker().creature_at( pos ) ) ) ) ) {
                return nullptr;
            }
            const auto key = project_to<coords::sm>( pos );
            auto entry = known.try_emplace( key, nullptr );
            if( entry.second ) {
                const auto found = batch.areas.find( key );
                if( found != batch.areas.end() ) {
                    if( found->second.start <= at ) {
                        entry.first->second = found->second.sm;
                    }
                } else {
                    point_abs_om region;
                    tripoint_om_sm local;
                    std::tie( region, local ) = project_remain<coords::om>( key );
                    overmap *om = overmap_buffer.get_existing( region );
                    if( om && !om->offscreen_updates.count( local ) && !om->monster_map.count( local ) &&
                        std::none_of( om->get_npcs().begin(), om->get_npcs().end(), [&]( const auto &n ) {
                    return n && n->pos_abs_sm() == key;
                    } ) ) {
                        submap *sm = MAPBUFFER.lookup_submap( key );
                        if( sm && !sm->field_count ) {
                            entry.first->second = sm;
                        }
                    }
                }
            }
            submap *sm = entry.first->second;
            if( !sm || sm->camp || !sm->vehicles.empty() || !sm->partial_constructions.empty() ) {
                return nullptr;
            }
            const auto pt = offset( pos );
            if( sm->get_trap( pt ) != tr_null || sm->get_field( pt ).field_count() ||
                exposed( batch, pos, at ) || sm->get_ter( pt )->has_flag( ter_furn_flag::TFLAG_NO_FLOOR ) ||
                sm->get_furn( pt )->has_flag( ter_furn_flag::TFLAG_SEALED ) ) {
                return nullptr;
            }
            return sm;
        }

        bool walk( const tripoint_abs_ms &pos, const tripoint_abs_ms &start ) {
            const submap *sm = tile( pos, start );
            if( !sm ) {
                return false;
            }
            const auto pt = offset( pos );
            return ( can_enter( *sm, pt ) && !sm->get_ter( pt )->has_flag( ter_furn_flag::TFLAG_SWIMMABLE ) ) ||
                   ( sm->get_ter( pt ) == closed_door.id() &&
                     sm->get_furn( pt ) == furn_str_id::NULL_ID().id() );
        }

    private:
        const encounter &batch;
        int at;
        bool background;
        std::map<tripoint_abs_sm, submap *> known;
};

// Loose clean water must actually be in a finite dispenser. A bottle travels
// intact, including its original charges. Never infer water from a terrain name.
bool supply_at( participant &p, supply_area &area, const tripoint_abs_ms &pos,
                bool water, int when, bool take )
{
    npc &who = *p.unit.person;
    submap *sm = area.tile( pos, who.pos_abs() );
    if( !sm ) {
        return false;
    }
    const auto pt = offset( pos );
    if( std::as_const( *sm ).get_items( pt ).empty() ) {
        return false;
    }
    const auto ter = sm->get_ter( pt );
    if( ter->has_flag( ter_furn_flag::TFLAG_SEALED ) || ter->has_flag( ter_furn_flag::TFLAG_WALL ) ||
        sm->get_furn( pt )->has_flag( ter_furn_flag::TFLAG_PLANT ) ) {
        return false;
    }
    auto &pile = sm->get_items( pt );
    for( item &it : pile ) {
        const item *food = offscreen::history::original_supply( it, pos, water );
        if( !food || it.birthday() > time_point( when ) ||
            !offscreen::safe_ration( who, *food, time_point( when ), water ) ) {
            continue;
        }
        if( water && food == &it ) {
            if( ter->liquid_source_item_id != it.typeId() || ter->liquid_source_count.second <= 0 ) {
                continue;
            }
            const int quench = food->get_comestible()->quench;
            const int used = std::min( { 2, it.charges, who.get_thirst() / quench } );
            if( used <= 0 ) {
                continue;
            }
            if( take ) {
                const std::string token = it.get_var( "__offscreen_stock" );
                it.charges -= used;
                const int left = it.charges;
                if( !left ) {
                    sm->update_lum_rem( pt, it );
                    pile.erase( pile.get_iterator_from_pointer( &it ) );
                }
                who.mod_thirst( -used * quench );
                if( automation::telemetry::recording() ) {
                    automation::telemetry::emit( "linked", "饮用净水 " + std::to_string( used ) +
                                                 " 份，剩余 " + std::to_string( left ) + " 份", [&]( JsonOut &out ) {
                        out.member( "effect", "drink_source" );
                        out.member( "actor", p.id );
                        out.member( "occurred", when );
                        out.member( "from", pos );
                        out.member( "to", who.pos_abs() );
                        out.member( "transfer", token );
                        out.member( "used", used );
                        out.member( "left", left );
                    } );
                }
            }
            return true;
        }
        if( ter->movecost > 0 && who.can_pickWeight( it ) && who.can_stash( it ) &&
            ( !take || carry_supply( p, *sm, pos, it, when, water ) ) ) {
            return true;
        }
    }
    return false;
}

constexpr int local_search = 8;
constexpr int extended_search = 48;

bool find_supply( participant &p, supply_area &area, offscreen::action &state,
                  int limit, int when )
{
    const auto start = p.unit.person->pos_abs();
    struct node {
        tripoint_abs_ms pos;
        std::string steps;
    };
    std::vector<node> queue{ { start, {} } };
    std::set<tripoint_abs_ms> seen{ start };
    if( supply_at( p, area, start, state.water, when, false ) ) {
        state.target_pos = start;
        return true;
    }
    for( size_t i = 0; i < queue.size(); ++i ) {
        const node cur = queue[i];
        for( size_t d = 0; d < directions.size(); ++d ) {
            const auto next = cur.pos + directions[d];
            if( !seen.insert( next ).second ) {
                continue;
            }
            if( supply_at( p, area, next, state.water, when, false ) ) {
                state.route = cur.steps;
                state.target_pos = next;
                return true;
            }
            if( static_cast<int>( cur.steps.size() ) < limit && area.walk( next, start ) ) {
                queue.push_back( { next, cur.steps + static_cast<char>( '0' + d ) } );
            }
        }
    }
    return false;
}

void finish_supply( participant &p, encounter &batch, offscreen::action &state, int end,
                    int when, bool background )
{
    npc &who = *p.unit.person;
    const auto pos = who.pos_abs();
    supply_area area( batch, end, background );
    const std::string key = state.water ? "__offscreen_water_misses" : "__offscreen_food_misses";
    const diag_value *old = who.maybe_get_value( key );
    const int misses = old && old->is_dbl() ? static_cast<int>( std::clamp( old->dbl(), 0.0, 2.0 ) ) : 0;
    const auto finish = [&]( bool success ) {
        who.set_value( key, success ? 0 : std::min( 2, misses + 1 ) );
        if( !success ) {
            linked_event( state.kind == tactic::forage ? "supply_empty" : "supply_blocked",
                          state.kind == tactic::forage ? "没有找到可用补给" : "补给路线或库存发生变化，停止行动",
                          pos, state.target_pos, when, p.id );
        }
        state = { p.id, 0, 0, tactic::settled, when, pos, pos, 30, {} };
    };
    if( state.kind == tactic::forage ) {
        const int range = !batch.migration ? 0 : misses >= 2 ? extended_search : local_search;
        if( !find_supply( p, area, state, range, when ) ) {
            finish( false );
            return;
        }
        if( !state.route.empty() ) {
            state.kind = tactic::trek;
            state.duration = std::clamp( 6000 / std::max( 1, who.get_speed() ), 30, 180 );
            linked_event( "supply_trips", state.water ? "迁往净水附近" : "迁往食品附近", pos,
                          state.target_pos, when, p.id );
            return;
        }
    } else if( state.kind == tactic::trek ) {
        if( state.route.empty() || !batch.migration ||
            !supply_at( p, area, state.target_pos, state.water, when, false ) ) {
            finish( false );
            return;
        }
        const auto next = pos + directions[state.route.front() - '0'];
        if( !area.walk( next, pos ) ) {
            finish( false );
            return;
        }
        relocate_actor( p, next, batch, false, time_point( when ), "resettling" );
        state.attacker_pos = next;
        state.route.erase( 0, 1 );
        if( state.route.empty() ) {
            state.kind = tactic::retrieve;
            state.duration = search_seconds;
            linked_event( "supply_arrivals", "抵达补给点，核对库存", next, state.target_pos, when, p.id );
        }
        return;
    }
    finish( distance_xy( pos, state.target_pos ) <= 1 && pos.z() == state.target_pos.z() &&
            supply_at( p, area, state.target_pos, state.water, when, true ) );
}

intent peaceful_action( participant &p, encounter &batch, int when )
{
    const auto pos = p.unit.creature().pos_abs();
    auto &state = p.area->clock->actions[p.id];
    const bool home = refuge( pos );
    npc &who = *p.unit.person;
    if( batch.resupply && batch.scavenge && p.survival && who.needs_food() ) {
        if( state.kind >= tactic::forage && state.attacker_pos == pos && state.target == p.id ) {
            return { nullptr, &state };
        }
        const int request = offscreen::supply_request( who );
        if( request ) {
            const bool water = request & 2;
            offscreen::request_supplies( who, request & ( water ? 1 : 2 ) );
            state = { p.id, 0, 0, tactic::forage, when, pos, pos, search_seconds, {} };
            state.water = water;
            linked_event( "supply_search", water ? "净水不足，寻找水源" : "食物不足，寻找食品",
                          pos, pos, when, p.id );
            return { nullptr, &state };
        }
    } else {
        offscreen::request_supplies( who, 0 );
        if( state.kind >= tactic::forage ) {
            state = {};
        }
    }
    if( state.kind == tactic::scouted && !home ) {
        return {};
    }
    if( state.attacker_pos == pos && state.target == p.id ) {
        if( state.kind == tactic::migrate && batch.migration ) {
            return { nullptr, &state };
        }
        if( state.kind == tactic::settled ) {
            return { nullptr, nullptr, false, true };
        }
    }
    const bool wants_food = batch.scavenge && !p.unit.person->maybe_get_value( "__offscreen_collected" );
    if( home && !wants_food ) {
        state = { p.id, 0, 0, tactic::settled, when, pos, pos, 30, {} };
        return { nullptr, nullptr, false, true };
    }
    if( !home && !batch.migration ) {
        p.area->clock->actions.erase( p.id );
        return {};
    }
    const tactic mode = home ? tactic::search : tactic::survey;
    if( state.kind != mode || state.attacker_pos != pos || state.target != p.id ) {
        state = { p.id, 0, 0, mode, when, pos, pos, home ? search_seconds : survey_seconds, {} };
    }
    return { nullptr, &state };
}

void finish_peaceful_action( participant &p, encounter &batch, offscreen::action &action,
                             int end, int when, bool background )
{
    const auto pos = p.unit.creature().pos_abs();
    if( action.kind >= tactic::forage ) {
        finish_supply( p, batch, action, end, when, background );
        return;
    }
    if( action.kind == tactic::search ) {
        if( !gather_food( p, batch, end, when ) ) {
            linked_event( "empty_search", "搜寻结束，没有可带走的食品", pos, pos, when, p.id );
        }
        action.kind = tactic::settled;
        return;
    }
    const bool planning = action.kind == tactic::survey;
    const int budget = planning ? home_range : home_range - action.round + 1;
    auto goal = action.target_pos;
    const auto next = route_step( p, batch, end, background, goal, budget, &goal );
    if( next == pos ) {
        if( !planning ) {
            linked_event( "migration_blocked", "迁居路线中断，停在最后可达处", pos, goal, when, p.id );
        }
        action.kind = tactic::scouted;
        return;
    }
    if( planning ) {
        const int duration = std::clamp( 500 / std::max( 1, p.unit.person->get_speed() ), 3, 20 );
        action = { p.id, 0, 0, tactic::migrate, when, pos, goal, duration, {} };
        linked_event( "departures", "幸存者选定住处，开始迁居", pos, goal, when, p.id );
        return;
    }
    relocate_actor( p, next, batch, false, time_point( when ), "migrating" );
    action.attacker_pos = next;
    if( next == goal ) {
        linked_event( "arrivals", "幸存者迁入新住处", pos, next, when, p.id );
        action = { p.id, 0, 0, tactic::search, when, next, next, search_seconds, {} };
    }
}

intent prepare( participant &p, encounter &batch, int at, int now, transfers *edges,
                bool stalled )
{
    const actor &a = p.unit;
    if( !available( p, at, edges ) || ( a.person && a.person->in_sleep_state() ) ) {
        return {};
    }
    const auto pos = a.creature().pos_abs();
    int best = SEEX + SEEY;
    int enemies = 0;
    int support = 0;
    bool obstructed = false;
    participant *target = nullptr;
    for( participant &other : batch.units ) {
        if( &p == &other || !available( other, at, edges ) ) {
            continue;
        }
        const auto dest = other.unit.creature().pos_abs();
        const bool close = adjacent( pos, dest );
        const int distance = close ? 1 : separation( pos, dest );
        if( distance > sight ) {
            continue;
        }
        if( !opponents( a, other.unit, batch ) ) {
            support += a.person && other.unit.person &&
                       a.creature().attitude_to( other.unit.creature() ) == Creature::Attitude::FRIENDLY;
            continue;
        }
        if( ( close && !contact( pos, dest ) ) || ( !close && !clear_lane( batch, pos, dest ) ) ) {
            obstructed = true;
            continue;
        }
        ++enemies;
        if( distance < best || ( distance == best && target && other.id < target->id ) ) {
            best = distance;
            target = &other;
        }
    }
    auto &actions = p.area->clock->actions;
    auto old = actions.find( p.id );
    const bool mobile = batch.escape && a.person && a.mobile();
    if( mobile && exposed( batch, pos, at ) ) {
        return seek_safety( p, batch, at, now, edges, true );
    }
    if( !target ) {
        if( old != actions.end() && old->second.kind == tactic::investigate && batch.noise &&
            a.mon && a.mobile() && a.mon->can_hear() && old->second.round < hearing &&
            old->second.attacker_pos == pos && old->second.target_pos.z() == pos.z() &&
            separation( pos, old->second.target_pos ) <= hearing ) {
            return { nullptr, &old->second };
        }
        if( old != actions.end() && old->second.kind == tactic::retreat ) {
            automation::tracking::escaped( a.creature(), now + at );
        }
        if( mobile && old != actions.end() &&
            ( old->second.kind == tactic::retreat || old->second.kind == tactic::evacuate ||
              old->second.kind == tactic::shelter ) ) {
            return seek_safety( p, batch, at, now, edges, false );
        }
        if( ( batch.migration || batch.scavenge ) && independent_survivor( a ) &&
            !exposed( batch, pos, at ) && ( !obstructed || old != actions.end() ) ) {
            return peaceful_action( p, batch, now + at );
        }
        actions.erase( p.id );
        return { nullptr, nullptr, a.person && offscreen_timed_work( *a.person ), obstructed };
    }
    if( old != actions.end() && old->second.kind == tactic::investigate ) {
        linked_event( "contacts", "循声途中发现敌人，转入交战", pos, target->unit.creature().pos_abs(),
                      now + at, p.id );
    }
    const auto dest = target->unit.creature().pos_abs();
    auto &state = actions[p.id];
    tactic kind = best == 1 ? tactic::melee : tactic::approach;
    int duration = 30;
    std::string weapon;
    if( a.person ) {
        npc &who = *a.person;
        item *gun = loaded_gun( who, best );
        const int health = 100 * who.get_part_hp_cur( body_part_torso ) /
                           std::max( 1, who.get_part_hp_max( body_part_torso ) );
        const int danger = ( 70 - health ) + 30 * ( enemies - support - 1 ) -
                           2 * who.personality.bravery +
                           ( gun ? -20 : 0 ) + ( who.get_sleepiness() > 300 ? 15 : 0 );
        const offscreen::action decision{ target->id, 0, 0, tactic::retreat, now + at, pos, dest, 30, {} };
        const bool retreat = a.mobile() && ( health <= 25 || who.get_attitude() == NPCATT_FLEE ||
                             who.get_attitude() == NPCATT_FLEE_TEMP ||
                             ( state.target == target->id && state.kind == tactic::retreat ) ||
                             ( danger > 0 && roll_percent( p.id, state.target == target->id ? state :
                                     decision, 12 ) < danger ) );
        if( retreat && next_step( p, *target, batch, true, at, edges ) != pos ) {
            kind = tactic::retreat;
            duration = std::clamp( 300 / std::max( 1, who.get_speed() ), 2, 15 );
        } else if( gun && clear_lane( batch, pos, dest ) ) {
            kind = tactic::shoot;
            weapon = gun->typeId().str() + "/" + gun->ammo_current().str();
        }
    } else if( a.mon && best > 1 ) {
        kind = tactic::pursue;
        duration = std::clamp( 360 / std::max( 1, a.mon->get_speed() ), 2, 20 );
    }
    if( ( kind == tactic::pursue || kind == tactic::approach ) &&
        ( !a.mobile() || next_step( p, *target, batch, false, at, edges ) == pos ) ) {
        actions.erase( p.id );
        return {};
    }
    // A blocked chase or two harmless attackers can otherwise schedule
    // millions of identical deadlines when revisiting after several years.
    // Keep actual shots and damaging strikes, even in very long battles.
    if( stalled && kind != tactic::shoot && ( kind != tactic::melee || a.attack() <= 0 ) ) {
        actions.erase( p.id );
        return {};
    }
    if( state.target != target->id || state.kind != kind || state.weapon != weapon ||
        ( ( kind == tactic::melee || kind == tactic::shoot ) &&
          ( state.attacker_pos != pos || state.target_pos != dest ) ) ) {
        if( a.person && target->unit.person && state.target != target->id ) {
            linked_event( "npc_conflicts", "敌对幸存者交战", pos, dest, now + at, p.id );
        } else if( a.mon && target->unit.mon && state.target != target->id ) {
            linked_event( "monster_conflicts", "敌对怪物交战", pos, dest, now + at, p.id );
        }
        state = offscreen::action{ target->id, 0, 0, kind, now + at, pos, dest, duration, weapon };
    }
    return { target, &state, false };
}

// Only point existing nearby hordes at recent shots. Their normal movement
// and arrival code retains ownership of every member.
void alert_hordes( const tripoint_abs_ms &source, int volume, int when, const std::string &id )
{
    if( source.z() != 0 || volume < 60 || to_turn<int>( calendar::turn ) - when > 300 ||
        !get_option<bool>( "WANDER_SPAWNS" ) || !get_option<bool>( "OFFSCREEN_HORDE_SOUND" ) ) {
        return;
    }
    const auto center = project_to<coords::sm>( source );
    const int radius = std::min( 6, volume / SEEX );
    for( int x = -radius; x <= radius; ++x ) {
        for( int y = -radius; y <= radius; ++y ) {
            const auto dest = center + point( x, y );
            const int distance = std::abs( x ) + std::abs( y );
            if( distance > radius || distance == 0 ) {
                continue;
            }
            const int interest = std::min( 100, 30 + ( radius - distance ) * 12 );
            for( mongroup *group : overmap_buffer.groups_at( dest ) ) {
                if( group->horde && !group->dying && group->interest < interest &&
                    group->behaviour != mongroup::horde_behaviour::nemesis ) {
                    group->set_target( center.xy() );
                    group->set_interest( interest );
                    linked_event( "hordes", "尸潮转向枪声", project_to<coords::ms>( dest ), source, when, id );
                }
            }
        }
    }
}

void shot_noise( encounter &batch, const participant &shooter, int volume, int at, int when,
                 transfers *edges )
{
    const auto source = shooter.unit.creature().pos_abs();
    alert_hordes( source, volume, when, shooter.id );
    if( !batch.noise || volume <= 0 ) {
        return;
    }
    const int reach = std::min( hearing, volume );
    for( participant &p : batch.units ) {
        const actor &a = p.unit;
        if( !a.mon || !available( p, at, edges ) || !a.mobile() || !a.mon->can_hear() ||
            !a.hostile( shooter.unit ) || p.area->clock->actions.count( p.id ) ) {
            continue;
        }
        const auto pos = a.creature().pos_abs();
        if( distance_xy( pos, source ) > reach ||
            route_step( p, batch, at, edges != nullptr, source, reach ) == pos ) {
            continue;
        }
        const int seconds = std::clamp( 360 / std::max( 1, a.mon->get_speed() ), 2, 20 );
        p.area->clock->actions[p.id] = { p.id, 0, 0, tactic::investigate, when, pos, source, seconds, {} };
        linked_event( "listeners", "敌对怪物听到枪声，前往声源", pos, source, when, p.id );
    }
}

int strike( participant &p, participant &target, const offscreen::action &state,
            int when, bool catch_up, int &noise )
{
    const actor &a = p.unit;
    Creature &victim = target.unit.creature();
    static const damage_type_id bash( "bash" );
    static const damage_type_id bullet( "bullet" );
    const bool shoot = state.kind == tactic::shoot;
    int amount = a.attack();
    int spent = 0;
    int left = -1;
    if( shoot ) {
        npc &who = *a.person;
        const int range = separation( who.pos_abs(), victim.pos_abs() );
        item *gun = loaded_gun( who, range );
        if( !gun ) {
            return 0;
        }
        const int rounds = gun->ammo_required();
        const int skill = static_cast<int>( who.get_skill_level( gun->gun_skill() ) );
        const int chance = std::clamp( 87 + 4 * skill - range * 5 -
                                       ( who.get_sleepiness() > 300 ? 15 : 0 ), 15, 98 );
        amount = std::max( 1, static_cast<int>( gun->gun_damage().total_damage() ) );
        const int volume = gun->gun_noise().volume;
        spent = gun->ammo_consume( rounds, who.pos_bub(), &who );
        if( spent != rounds ) {
            return 0;
        }
        noise = volume;
        left = gun->ammo_remaining();
        if( roll_percent( p.id, state, 43 ) >= chance ) {
            amount = 0;
        }
    } else if( a.person && a.person->get_sleepiness() > 300 ) {
        amount = std::max( 1, amount * 3 / 4 );
    }
    if( amount > 0 && ( a.person || target.unit.person ) ) {
        const int armor = victim.get_armor_type( shoot ? bullet : bash, body_part_torso.id() );
        amount = std::max( 1, amount - std::max( 0, armor ) / 2 );
    }
    automation::tracking::combat( a.creature(), victim, amount,
                                  p.id + "/" + state.target + "/" + std::to_string( state.began ),
                                  when, state.round + 1, catch_up, spent, left );
    return amount;
}

// A small household needs a shared indoor space, not just matching map
// coordinates. Never manufacture residents or an abstract attacking force.
void households( encounter &batch, int at, int now, transfers *edges,
                 const std::vector<intent> &plans, int &dt )
{
    for( auto &entry : batch.areas ) {
        area_state &area = entry.second;
        if( area.start > at ) {
            continue;
        }
        auto &group = area.house;
        group.residents.clear();
        group.unsafe = false;
        group.attacked = false;
        for( size_t i = 0; i < batch.units.size(); ++i ) {
            const participant &p = batch.units[i];
            if( &area != p.area || !available( p, at, edges ) || !independent_survivor( p.unit ) ||
                area.sm->camp || !area.sm->vehicles.empty() ) {
                continue;
            }
            npc &who = *p.unit.person;
            if( !refuge( who.pos_abs() ) ) {
                continue;
            }
            bool connected = group.residents.empty();
            bool hostile = false;
            for( npc *other : group.residents ) {
                const actor neighbor{ nullptr, other };
                hostile |= p.unit.hostile( neighbor ) || neighbor.hostile( p.unit );
                connected |= clear_lane( batch, who.pos_abs(), other->pos_abs() );
            }
            if( !connected || hostile ) {
                continue;
            }
            group.residents.push_back( &who );
            group.unsafe |= exposed( batch, who.pos_abs(), at );
            if( at < 0 ) {
                group.attacked |= plans[i].target != nullptr;
            }
        }
        if( at < 0 ) {
            for( const intent &plan : plans ) {
                if( plan.target && plan.target->area == &area && plan.target->unit.person &&
                    std::find( group.residents.begin(), group.residents.end(),
                               plan.target->unit.person ) != group.residents.end() ) {
                    group.attacked = true;
                }
            }
        }
        group.prepare( entry.first, time_point( now + at ), dt );
    }
}

// Check every pair, including distant and not-yet-active animals. Movement
// cannot create a new conflict in this case. Hunger can change every shift,
// so even a well-fed predator with potential prey requires normal planning.
bool peaceful_wildlife( const encounter &batch )
{
    for( const auto &entry : batch.areas ) {
        if( !entry.second.clock->actions.empty() ) {
            return false;
        }
    }
    for( const participant &p : batch.units ) {
        if( !p.animal ) {
            return false;
        }
    }
    if( batch.monster_conflict ) {
        for( const participant &p : batch.units ) {
            for( const participant &other : batch.units ) {
                if( &p != &other && ( p.unit.hostile( other.unit ) ||
                                      animal_needs::potential_prey( *p.unit.mon, *other.unit.mon ) ) ) {
                    return false;
                }
            }
        }
    }
    return true;
}

void advance_until( encounter &batch, time_point until, int walk_interval, transfers *edges )
{
    const int now = to_turn<int>( until );
    int at = 0;
    for( const auto &entry : batch.areas ) {
        at = std::min( at, entry.second.start );
    }
    std::sort( batch.units.begin(), batch.units.end(), []( const participant &a, const participant &b ) {
        return a.unit.creature().pos_abs() < b.unit.creature().pos_abs();
    } );
    for( participant &p : batch.units ) {
        p.original = p.area;
        if( batch.camp_rations && p.unit.person && ordinary( *p.unit.person ) ) {
            p.camp = offscreen::settlement::assigned_base( *p.unit.person );
        }
        p.survival = p.camp || ( batch.survival && independent_survivor( p.unit ) );
        if( p.unit.mon ) {
            p.horde_age = horde_simulation::age_at( *p.unit.mon, until );
            p.animal = animal_needs::managed( *p.unit.mon );
            p.id = offscreen::identity( *p.unit.mon );
        }
    }
    const bool residents = std::any_of( batch.units.begin(), batch.units.end(),
    []( const participant &p ) {
        return p.unit.person != nullptr;
    } );
    // An animal cannot open a door or start a fire during this catch-up.
    // Additional areas reached via passable() must also be free of fields.
    const bool quiet_land = !residents && std::none_of( batch.areas.begin(), batch.areas.end(),
    []( const auto &entry ) {
        return entry.second.sm->field_count && !fires_in( *entry.second.sm ).empty();
    } );
    const bool long_absence = quiet_land && at <= -86400;
    const animal_habitat::scoped_survey survey( long_absence );
    bool peaceful = long_absence && peaceful_wildlife( batch );
    std::vector<participant> transfers_after_death;
    std::vector<intent> plans( batch.units.size() );
    std::vector<int> damage( batch.units.size() );
    std::vector<int> noises( batch.units.size() );
    std::vector<monster *> hunters( batch.units.size() );
    int idle_steps = 0;
    int quiet_steps = 0;
    int shared_shift = 0;
    // Reuse the route predicate, not its result. Migration can change the
    // occupied squares and the set of available areas between two animals.
    const std::function<bool( const tripoint_abs_ms & )> route_allowed =
    [&]( const tripoint_abs_ms &to ) {
        const auto it = batch.areas.find( project_to<coords::sm>( to ) );
        return ( it == batch.areas.end() || it->second.start <= at ) &&
               passable( batch, to, edges != nullptr ) && ( quiet_land || !exposed( batch, to, at ) );
    };
    while( at < 0 ) {
        int dt = -at;
        // Once idle travel has finished, a single peaceful catch-up patch
        // has no pending arrivals, transfers or combat. Its only deadlines
        // are digestion and foraging. Still advance every animal in order,
        // including on partial shifts, and recheck eligibility each step.
        const bool grazing = peaceful && !edges && idle_steps >= 32 && batch.areas.size() == 1;
        bool aligned = grazing && !batch.units.empty();
        // Stop at each join, fire tick, or action deadline. Idle travel is
        // coarsened on long absences, never the time credit for a fight or job.
        for( const auto &entry : batch.areas ) {
            const area_state &area = entry.second;
            if( area.start > at ) {
                dt = std::min( dt, area.start - at );
                continue;
            }
            if( area.start == at ) {
                quiet_steps = 0;
            }
            if( !quiet_land && area.sm->field_count && !fires_in( *area.sm ).empty() ) {
                quiet_steps = 0;
                dt = std::min( dt, 30 - area.clock->fire_seconds );
            }
            if( !batch.units.empty() && idle_steps < 32 && ( area.people || area.monsters ) ) {
                dt = std::min( dt, walk_interval - area.clock->walk_seconds % walk_interval );
            }
        }
        // Animals that just completed a common digestion shift start the
        // next one in phase. Reuse only its length, never a meal or outcome.
        if( shared_shift ) {
            dt = std::min( dt, shared_shift );
        }
        for( size_t i = 0; !shared_shift && i < batch.units.size(); ++i ) {
            participant &p = batch.units[i];
            const simulation_performance::scope actor_time( p.unit.person ? simulation_performance::phase::npc :
                    p.animal ? simulation_performance::phase::animal : simulation_performance::phase::monster );
            if( grazing ) {
                const int left = animal_needs::deadline( *p.unit.mon, p.approaching );
                aligned &= !p.approaching && ( i == 0 || dt == left );
                dt = std::min( dt, left );
                continue;
            }
            if( p.horde_age >= 0 && available( p, at, edges ) ) {
                const int age = p.horde_age + at;
                const int left = horde_simulation::next_step( age );
                if( left > 0 ) {
                    dt = std::min( dt, left );
                }
                horde_simulation::expire_target( *p.unit.mon, age );
            }
            plans[i] = peaceful ? intent{} :
                       prepare( p, batch, at, now, edges, quiet_steps >= 64 && idle_steps >= 32 );
            if( p.survival && available( p, at, edges ) ) {
                dt = std::min( dt, offscreen::life_deadline( *p.unit.person ) );
            }
            if( p.animal && available( p, at, edges ) ) {
                dt = std::min( dt, animal_needs::deadline( *p.unit.mon, p.approaching ) );
                // Idle grazing animals do not drift away from a food patch
                // before their first meal. Preserve explicit goals and combat.
                if( !plans[i].target && !plans[i].action && !p.unit.mon->has_dest() ) {
                    plans[i].hold = true;
                }
            }
            if( plans[i].action ) {
                dt = std::min( dt, plans[i].action->duration - plans[i].action->seconds );
            }
        }
        if( residents && batch.settlements ) {
            const simulation_performance::scope village_time( simulation_performance::phase::npc );
            households( batch, at, now, edges, plans, dt );
            for( auto &entry : batch.areas ) {
                area_state &area = entry.second;
                if( area.start <= at ) {
                    area.house.advance( entry.first, *area.sm, dt, time_point( now + at + dt ), batch.occupied );
                }
            }
        }
        // Reserve all hits before changing anyone's health. A mutual lethal
        // hit is independent of map order and unordered monster buckets.
        if( !peaceful ) {
            std::fill( hunters.begin(), hunters.end(), nullptr );
            std::fill( noises.begin(), noises.end(), 0 );
        }
        std::fill( damage.begin(), damage.end(), 0 );
        for( size_t i = 0; !peaceful && i < plans.size(); ++i ) {
            participant &p = batch.units[i];
            const simulation_performance::scope actor_time( p.unit.person ? simulation_performance::phase::npc :
                    p.animal ? simulation_performance::phase::animal : simulation_performance::phase::monster );
            if( !available( p, at, edges ) ) {
                continue;
            }
            const actor &a = p.unit;
            if( !quiet_land && p.area->clock->fire_seconds + dt >= 30 &&
                p.area->sm->get_field( offset( a.creature().pos_abs() ) ).find_field( fd_fire ) &&
                !( a.mon && a.mon->has_flag( mon_flag_FIREPROOF ) ) ) {
                damage[i] += 8;
                automation::tracking::combat( a.creature(), a.creature(), 8 );
            }
            const intent &plan = plans[i];
            if( plan.work ) {
                int &left = a.person->activity.moves_left;
                if( left > 1 ) {
                    left -= std::min( left - 1, std::min( dt, 86400 ) * 100 );
                }
            }
            if( !plan.action ) {
                continue;
            }
            auto &state = *plan.action;
            state.seconds += dt;
            if( state.seconds == state.duration &&
                ( state.kind == tactic::melee || state.kind == tactic::shoot ) ) {
                const size_t victim = plan.target - batch.units.data();
                const int hit = strike( p, *plan.target, state, now + at + dt, !edges, noises[i] );
                if( p.animal && plan.target->animal && hit > 0 && damage[victim] < plan.target->unit.mon->get_hp() &&
                    damage[victim] + hit >= plan.target->unit.mon->get_hp() ) {
                    hunters[victim] = a.mon;
                }
                damage[victim] += hit;
            }
        }
        ++quiet_steps;
        bool lost_animal = false;
        bool matured = false;
        const size_t area_count = batch.areas.size();
        for( size_t i = 0; i < damage.size(); ++i ) {
            participant &p = batch.units[i];
            const simulation_performance::scope actor_time( p.unit.person ? simulation_performance::phase::npc :
                    p.animal ? simulation_performance::phase::animal : simulation_performance::phase::monster );
            if( p.survival && available( p, at, edges ) ) {
                const bool danger = damage[i] > 0 || plans[i].target ||
                                    exposed( batch, p.unit.creature().pos_abs(), at );
                damage[i] += offscreen::advance_life( *p.unit.person, dt, time_point( now + at + dt ), danger, p.camp );
            }
            // Lethal attacks and fire already reserved this death. Do not
            // also register old age or starvation at the same deadline.
            if( grazing || ( p.animal && damage[i] < p.unit.mon->get_hp() && available( p, at, edges ) ) ) {
                monster &mon = *p.unit.mon;
                const mtype *before = mon.type;
                const bool danger = !peaceful && ( damage[i] || plans[i].target || plans[i].action ||
                                                   ( !quiet_land && exposed( batch, mon.pos_abs(), at ) ) );
                tripoint_abs_ms step = mon.pos_abs();
                const time_point end( now + at + dt );
                if( !animal_needs::remote_turn( mon, dt, end, *p.area->sm, batch.occupied, danger, step,
                                                p.approaching, route_allowed ) ) {
                    damage[i] += mon.get_hp();
                }
                aligned &= !p.approaching;
                matured |= mon.type != before;
                if( step != mon.pos_abs() && p.unit.mobile() ) {
                    const auto from = mon.pos_abs_sm();
                    relocate_actor( p, step, batch, false, end );
                    animal_needs::crossed( mon, from, end );
                }
            }
            if( damage[i] ) {
                quiet_steps = 0;
                const actor &victim = batch.units[i].unit;
                victim.hurt( damage[i] );
                if( !victim.alive() ) {
                    offscreen::record_death( victim.creature(), time_point( now + at + dt ) );
                    automation::tracking::death( victim.creature() );
                    lost_animal |= p.animal;
                }
            }
        }
        // Peaceful animals already took any food-seeking step in remote_turn.
        // They have neither an attack to resolve nor an idle walk after the cap.
        for( size_t i = 0; ( !peaceful || idle_steps < 32 ) && i < plans.size(); ++i ) {
            participant &p = batch.units[i];
            const simulation_performance::scope actor_time( p.unit.person ? simulation_performance::phase::npc :
                    p.animal ? simulation_performance::phase::animal : simulation_performance::phase::monster );
            if( !peaceful && hunters[i] && !p.unit.alive() ) {
                animal_needs::kill( *hunters[i], *p.unit.mon, time_point( now + at + dt ) );
            }
            const intent &plan = plans[i];
            if( !available( p, at, edges ) || plan.work || plan.hold ||
                ( p.unit.person && p.unit.person->in_sleep_state() ) ) {
                continue;
            }
            if( plan.action ) {
                if( plan.action->seconds != plan.action->duration ) {
                    continue;
                }
                plan.action->seconds = 0;
                ++plan.action->round;
                if( plan.action->kind == tactic::melee || plan.action->kind == tactic::shoot ||
                    ( plan.target && !plan.target->unit.alive() ) ) {
                    continue;
                }
                {
                    area_state *old = p.area;
                    const int end = at + dt;
                    if( !plan.target && plan.action->kind >= tactic::survey ) {
                        finish_peaceful_action( p, batch, *plan.action, end, now + end, edges != nullptr );
                    } else if( !plan.target ) {
                        auto &action = *plan.action;
                        const bool flee = action.kind == tactic::evacuate;
                        const auto to = route_step( p, batch, end, edges != nullptr, action.target_pos,
                                                   ( flee ? refuge_range : hearing ) - action.round + 1 );
                        if( to == p.unit.creature().pos_abs() ) {
                            if( !flee ) {
                                linked_event( "stopped", "到达声源附近或通路中断", to, action.target_pos,
                                              now + end, p.id );
                            }
                            old->clock->actions.erase( p.id );
                            plans[i].action = nullptr;
                            continue;
                        }
                        relocate_actor( p, to, batch, flee, time_point( now + end ),
                                        flee ? "evacuating" : "investigating" );
                        action.attacker_pos = to;
                        if( flee && refuge( to ) && !exposed( batch, to, end ) ) {
                            action.kind = tactic::shelter;
                            action.target_pos = to;
                            linked_event( "sheltered", "幸存者进入室内避险", to, to, now + end, p.id );
                        }
                    } else {
                        const bool flee = plan.action->kind == tactic::retreat;
                        const auto to = next_step( p, *plan.target, batch, flee, end, edges );
                        relocate_actor( p, to, batch, flee, time_point( now + end ) );
                    }
                    if( old != p.area ) {
                        p.area->clock->actions[p.id] = *plan.action;
                        old->clock->actions.erase( p.id );
                        plans[i].action = nullptr;
                    }
                    continue;
                }
            } else if( p.horde_age >= 0 && horde_simulation::next_step( p.horde_age + at ) > 0 ) {
                // No free step on departure or when an unrelated action splits a tick.
                const int end_age = p.horde_age + at + dt;
                // Pursuit is faster than aimless drift. In particular an idle
                // listener must not move as a result of a shot not yet fired.
                if( dt != horde_simulation::next_step( p.horde_age + at ) ||
                    ( end_age <= 300 && end_age % 60 != 0 && !plan.target && !p.unit.mon->has_dest() ) ) {
                    continue;
                }
            } else if( idle_steps >= 32 ||
                       p.area->clock->walk_seconds % walk_interval + dt < walk_interval ) {
                continue;
            }
            move_actor( p, plan.target, batch, now + at + dt, edges );
        }
        // Movement by a tracked opponent during this interval is known. A
        // later external relocation still invalidates the pending shot.
        if( !peaceful ) {
            for( const intent &plan : plans ) {
                if( plan.action && plan.action->kind == tactic::shoot ) {
                    plan.action->target_pos = plan.target->unit.creature().pos_abs();
                }
            }
            // Issue a sound only after this interval's movement. No listener
            // earns travel time before the shot, even when the shot misses.
            for( size_t i = 0; i < noises.size(); ++i ) {
                if( noises[i] > 0 ) {
                    shot_noise( batch, batch.units[i], noises[i], at + dt, now + at + dt, edges );
                }
            }
        }
        bool walked = false;
        for( auto &entry : batch.areas ) {
            area_state &area = entry.second;
            if( area.start > at ) {
                continue;
            }
            offscreen::clock &c = *area.clock;
            walked |= c.walk_seconds % walk_interval + dt >= walk_interval;
            c.walk_seconds = ( c.walk_seconds + dt ) % 300;
            const bool fire_tick = c.fire_seconds + dt >= 30;
            c.fire_seconds = ( c.fire_seconds + dt ) % 30;
            if( !quiet_land && area.sm->field_count ) {
                burn( *area.sm, project_to<coords::ms>( entry.first ), time_duration::from_turns( dt ),
                      edges, fire_tick, time_point( now + at + dt ) );
            }
            ++area.steps;
        }
        if( walked ) {
            ++idle_steps;
        }
        // Resolve births after damage and fire, when no more plans hold
        // references into units. New animals join the next time slice.
        const size_t adults = batch.units.size();
        for( size_t i = 0; i < adults; ++i ) {
            participant &p = batch.units[i];
            const simulation_performance::scope actor_time( p.unit.person ? simulation_performance::phase::npc :
                    p.animal ? simulation_performance::phase::animal : simulation_performance::phase::monster );
            if( !p.animal || !p.unit.mon->maybe_get_value( "__eco_due" ) || !available( p, at, edges ) ) {
                continue;
            }
            monster &parent = *p.unit.mon;
            area_state *area = p.area;
            if( damage[i] || ( !quiet_land && exposed( batch, parent.pos_abs(), at + dt ) ) ) {
                parent.remove_value( "__eco_due" );
                continue;
            }
            std::vector<monster *> neighbors;
            for( const auto &other : batch.units ) {
                if( other.animal && available( other, at, edges ) ) {
                    neighbors.push_back( other.unit.mon );
                }
            }
            const time_point when( now + at + dt );
            const auto pos = animal_needs::nest( parent, when, *area->sm, neighbors, batch.occupied );
            if( !pos || exposed( batch, *pos, at + dt ) ) {
                continue;
            }
            monster &child = area->om->monster_map.emplace( area->key,
                             monster( parent.type->baby_type.baby_monster ) )->second;
            child.spawn( *pos );
            animal_needs::born( parent, child, when );
            batch.occupied.insert( *pos );
            ++area->monsters;
            batch.units.push_back( { { &child, nullptr }, area, offscreen::identity( child ), area } );
            batch.units.back().animal = animal_needs::managed( child );
        }
        const bool births = adults != batch.units.size();
        if( lost_animal ) {
            // Plans and simultaneous hits no longer refer to these slots.
            // Keep monster_map nodes and telemetry counts intact. Only a
            // migrant needs its final bucket transfer after the simulation.
            batch.units.erase( std::remove_if( batch.units.begin(), batch.units.end(),
            [&]( const participant &p ) {
                if( !p.animal || p.unit.alive() ) {
                    return false;
                }
                batch.occupied.erase( p.unit.mon->pos_abs() );
                if( p.original != p.area ) {
                    transfers_after_death.push_back( p );
                }
                return true;
            } ), batch.units.end() );
        }
        if( births || lost_animal || matured || area_count != batch.areas.size() ) {
            peaceful = long_absence && peaceful_wildlife( batch );
            aligned = false;
        }
        if( !aligned ) {
            shared_shift = 0;
        } else if( !shared_shift && at + dt < 0 ) {
            shared_shift = animal_needs::deadline( *batch.units.front().unit.mon, false );
        }
        if( births || lost_animal ) {
            plans.resize( batch.units.size() );
            damage.resize( batch.units.size() );
            noises.resize( batch.units.size() );
            hunters.resize( batch.units.size() );
            quiet_steps = 0;
        }
        at += dt;
    }
    if( residents && batch.settlements ) {
        int no_time = 0;
        households( batch, 0, now, edges, plans, no_time );
    }
    batch.units.insert( batch.units.end(), transfers_after_death.begin(), transfers_after_death.end() );
}

// Certify an outdoor escape route using the settled terrain only. Never
// read or generate another submap just to check whether a horde can form.
bool open_horde_exit( const submap &sm, const point_sm_ms &p )
{
    if( !sm.vehicles.empty() ) {
        return false;
    }
    for( const point &dir : directions ) {
        point_sm_ms tile = p;
        int clear = 0;
        while( inside( tile ) && can_enter( sm, tile ) &&
               !sm.get_ter( tile ).obj().has_flag( ter_furn_flag::TFLAG_INDOORS ) &&
               !sm.get_furn( tile ).obj().has_flag( ter_furn_flag::TFLAG_INDOORS ) ) {
            ++clear;
            tile += dir;
        }
        if( !inside( tile ) && clear >= 4 ) {
            return true;
        }
    }
    return false;
}

void simulate( overmapbuffer &buffer, overmap &om, const tripoint_om_sm &key, submap &sm,
               time_point last, time_point until, time_duration interval, transfers *edges )
{
    const simulation_performance::scope timing( simulation_performance::phase::other );
    encounter batch;
    batch.until = until;
    gather( batch, om, key, sm, last, until );
    include_neighbors( buffer, batch, until );
    advance_until( batch, until, to_turns<int>( interval ), edges );
    // Change ownership only after simulation. Node transfers preserve monster
    // addresses, character ids and inventories even when a bucket rehashes.
    for( participant &p : batch.units ) {
        if( p.horde_age >= 0 && p.unit.alive() ) {
            monster &mon = *p.unit.mon;
            horde_simulation::expire_target( mon, p.horde_age );
            if( p.horde_age >= 1800 ) {
                horde_simulation::mark_open( mon, p.unit.mobile() &&
                                             open_horde_exit( *p.area->sm, offset( mon.pos_abs() ) ) );
            }
        }
        if( p.original == p.area ) {
            continue;
        }
        if( p.unit.mon ) {
            auto &source = p.original->om->monster_map;
            const auto range = source.equal_range( p.original->key );
            const auto it = std::find_if( range.first, range.second, [&]( const auto &entry ) {
                return &entry.second == p.unit.mon;
            } );
            if( it != range.second ) {
                auto node = source.extract( it );
                node.key() = p.area->key;
                p.area->om->monster_map.insert( std::move( node ) );
            }
        } else if( p.original->om != p.area->om ) {
            auto who = p.original->om->erase_npc( p.unit.person->getID() );
            if( who ) {
                p.area->om->insert_npc( who );
            }
        }
    }
    // A creature can be relocated by the player without a local turn. Keep
    // progress only at its actual location and only for a still-live opponent.
    // Otherwise returning to an earlier square could revive a stale timer.
    std::map<std::string, const participant *> present;
    for( const participant &p : batch.units ) {
        if( available( p, 0, edges ) ) {
            present.emplace( p.id, &p );
        }
    }
    for( auto &[pos, area] : batch.areas ) {
        auto &actions = area.clock->actions;
        for( auto it = actions.begin(); it != actions.end(); ) {
            const auto source = present.find( it->first );
            const auto target = present.find( it->second.target );
            if( source == present.end() || source->second->area != &area || target == present.end() ||
                ( independent( it->second.kind ) && source != target ) ||
                ( ( it->second.kind == tactic::melee || it->second.kind == tactic::shoot ) &&
                  ( it->second.attacker_pos != source->second->unit.creature().pos_abs() ||
                    it->second.target_pos != target->second->unit.creature().pos_abs() ) ) ) {
                it = actions.erase( it );
            } else {
                ++it;
            }
        }
        auto &schedule = area.om->offscreen_updates;
        const bool remains = std::any_of( batch.units.begin(), batch.units.end(), [&]( const participant &p ) {
            return p.area == &area && p.unit.alive();
        } ) || !fires_in( *area.sm ).empty();
        area.clock->through = until;
        // A newly entered empty neighbor may have already passed its loadn
        // callback. Hand it back now or the next departure will also charge
        // time spent under local AI. Scheduled neighbors keep their callback.
        const bool handoff = !edges && until == calendar::turn && !schedule.count( area.key ) &&
                             get_map().inbounds( project_to<coords::ms>( pos ) );
        if( handoff ) {
            offscreen::release( pos );
        } else if( remains || !edges ) {
            schedule[area.key] = until;
        } else {
            schedule.erase( area.key );
            offscreen::discard( pos );
        }
        automation::tracking::processed( pos, edges == nullptr );
        if( automation::telemetry::recording() ) {
            automation::telemetry::simulated( pos, !edges, to_turns<int>( until - area.last ),
                                             area.steps, area.people, area.monsters, remains,
                                             to_turn<int>( until ), -area.start );
            if( handoff ) {
                automation::telemetry::resumed( pos, 0, true );
            }
        }
    }
}

bool occupied_at( const overmap &om, const tripoint_om_sm &key, const tripoint_abs_ms &pos )
{
    const auto range = om.monster_map.equal_range( key );
    for( auto it = range.first; it != range.second; ++it ) {
        if( it->second.pos_abs() == pos ) {
            return true;
        }
    }
    for( const auto &who : om.get_npcs() ) {
        if( who && who->pos_abs() == pos ) {
            return true;
        }
    }
    return false;
}

// A wandering horde passing a defended area can commit one of its actual
// members. Never synthesize a monster from an abstract population count.
void engage_horde( overmapbuffer &buffer, overmap &om, const tripoint_om_sm &key, const submap &sm )
{
    const simulation_performance::scope timing( simulation_performance::phase::monster );
    const tripoint_abs_sm pos = project_combine( om.pos(), key );
    const auto &people = om.get_npcs();
    const auto defender = std::find_if( people.begin(), people.end(), [&]( const auto &who ) {
        return who && who->pos_abs_sm() == pos && !who->is_active() && !who->is_dead() &&
               !who->marked_for_death && !who->has_companion_mission() &&
               who->mission != NPC_MISSION_TRAVELLING;
    } );
    if( defender == people.end() ) {
        return;
    }
    for( mongroup *group : buffer.groups_at( pos ) ) {
        if( !group->horde || group->behaviour == mongroup::horde_behaviour::nemesis ||
            group->monsters.empty() || group->population != 0 ) {
            continue;
        }
        monster &attacker = group->monsters.back();
        if( attacker.is_dead() || !attacker.mission_ids.empty() ||
            attacker.attitude_to( **defender ) != Creature::Attitude::HOSTILE ) {
            continue;
        }
        const tripoint_abs_ms origin = project_to<coords::ms>( pos );
        for( int x = 0; x < SEEX; ++x ) {
            for( int y = 0; y < SEEY; ++y ) {
                const point_sm_ms p( x, y );
                const tripoint_abs_ms to = origin + p.raw();
                if( ( x != 0 && x != SEEX - 1 && y != 0 && y != SEEY - 1 ) ||
                    !can_enter( sm, p ) || sm.get_ter( p ).obj().has_flag( ter_furn_flag::TFLAG_INDOORS ) ||
                    occupied_at( om, key, to ) ) {
                    continue;
                }
                attacker.spawn( to );
                attacker.on_unload();
                om.monster_map.emplace( key, std::move( attacker ) );
                group->monsters.pop_back();
                return;
            }
        }
    }
}

struct due_area {
    overmap *om;
    tripoint_om_sm key;
    time_duration interval;
    time_point last;
};
} // namespace

void overmapbuffer::track_offscreen( const tripoint_abs_sm &pos )
{
    if( !get_option<bool>( "OFFSCREEN_SIMULATION" ) ) {
        return;
    }
    point_abs_om region;
    tripoint_om_sm key;
    std::tie( region, key ) = project_remain<coords::om>( pos );
    if( get( region ).offscreen_updates.emplace( key, calendar::turn ).second ) {
        offscreen::history::arrive( project_to<coords::omt>( pos ) );
        offscreen::progress( pos, calendar::turn );
        automation::telemetry::scheduled( pos );
    }
}

void overmapbuffer::track_offscreen_fire( const tripoint_abs_sm &pos, const submap &sm )
{
    if( pos.z() == 0 ) {
        animal_region::leave( pos );
        offscreen::anomaly::refresh( project_to<coords::omt>( pos ) );
    }
    if( sm.field_count && !fires_in( sm ).empty() ) {
        track_offscreen( pos );
    }
}

// Advance a returning patch without handing it back to local AI yet.
void animal_population::advance_site( const tripoint_abs_sm &pos, time_point when )
{
    point_abs_om region;
    tripoint_om_sm key;
    std::tie( region, key ) = project_remain<coords::om>( pos );
    overmap *om = overmap_buffer.get_existing( region );
    if( !om ) {
        return;
    }
    const auto it = om->offscreen_updates.find( key );
    if( it != om->offscreen_updates.end() && it->second < when ) {
        if( submap *sm = MAPBUFFER.lookup_submap( pos ) ) {
            simulate( overmap_buffer, *om, key, *sm, it->second, when, regional_tick, nullptr );
        }
    }
}

void overmapbuffer::resume_submap( const tripoint_abs_sm &pos, submap &sm )
{
    const simulation_performance::scope timing( simulation_performance::phase::other );
    animal_population::resumed( pos );
    point_abs_om region;
    tripoint_om_sm key;
    std::tie( region, key ) = project_remain<coords::om>( pos );
    overmap *om = get_existing( region );
    if( !om ) {
        return;
    }
    auto &pending = om->offscreen_updates;
    const auto it = pending.find( key );
    if( it == pending.end() ) {
        animal_habitat::grow( pos, sm, calendar::turn, false );
        offscreen::wild::resume( pos, sm );
        offscreen::anomaly::resume( pos, sm );
        return;
    }
    const time_duration elapsed = calendar::turn - it->second;
    offscreen::sync_option();
    const bool ran = elapsed > 0_turns && get_option<bool>( "OFFSCREEN_SIMULATION" );
    if( ran ) {
        simulate( *this, *om, key, sm, it->second, calendar::turn, regional_tick, nullptr );
    }
    pending.erase( key );
    animal_habitat::grow( pos, sm, calendar::turn, false );
    offscreen::wild::resume( pos, sm );
    offscreen::anomaly::resume( pos, sm );
    offscreen::release( pos );
    automation::telemetry::resumed( pos, to_turns<int>( elapsed ), ran );
}

void overmapbuffer::process_offscreen( const tripoint_abs_ms &player )
{
    const simulation_performance::scope timing( simulation_performance::phase::other );
    const auto started = std::chrono::steady_clock::now();
    int active = 0;
    int processed = 0;
    offscreen::sync_option();
    {
        const simulation_performance::scope cost( simulation_performance::phase::region );
        animal_region::background();
    }
    const bool enabled = get_option<bool>( "OFFSCREEN_SIMULATION" );
    map &here = reality_bubble();
    std::vector<due_area> due;
    // Only loaded overmaps whose submap centers could fall in the
    // simulation square are relevant. Never load a distant overmap here.
    const point half_submap( SEEX / 2, SEEY / 2 );
    const point range_limit( regional_range, regional_range );
    const point_abs_om low = project_to<coords::om>( player.xy() - half_submap - range_limit );
    const point_abs_om high = project_to<coords::om>( player.xy() - half_submap + range_limit );
    for( int x = low.x(); enabled && x <= high.x(); ++x ) {
        for( int y = low.y(); y <= high.y(); ++y ) {
            const auto found = overmaps.find( point_abs_om( x, y ) );
            if( found == overmaps.end() ) {
                continue;
            }
            overmap &om = *found->second;
            for( const auto &[key, last] : om.offscreen_updates ) {
                const tripoint_abs_sm pos = project_combine( om.pos(), key );
                const tripoint_abs_ms origin = project_to<coords::ms>( pos );
                // The bubble is a square aligned to submaps, not a radius check.
                if( here.inbounds( origin ) ) {
                    continue;
                }
                const int range = std::max( std::abs( origin.x() + SEEX / 2 - player.x() ),
                                            std::abs( origin.y() + SEEY / 2 - player.y() ) );
                const time_duration interval = range <= near_range ? tick : regional_tick;
                if( range <= regional_range ) {
                    ++active;
                    if( calendar::turn - last >= interval ) {
                        due.push_back( { &om, key, interval, last } );
                    }
                }
            }
        }
    }
    // Oldest due first so dense cities cannot starve later submaps.
    const size_t count = std::min<size_t>( work_budget, due.size() );
    std::partial_sort( due.begin(), due.begin() + count, due.end(),
    []( const due_area &a, const due_area &b ) {
        if( a.last + a.interval != b.last + b.interval ) {
            return a.last + a.interval < b.last + b.interval;
        }
        return project_combine( a.om->pos(), a.key ) < project_combine( b.om->pos(), b.key );
    } );
    transfers edges;
    for( size_t i = 0; i < count; ++i ) {
        const due_area &area = due[i];
        const auto current = area.om->offscreen_updates.find( area.key );
        if( current == area.om->offscreen_updates.end() || current->second != area.last ) {
            if( current == area.om->offscreen_updates.end() || current->second == calendar::turn ) {
                ++processed;
            }
            continue; // already included in a neighboring encounter
        }
        const tripoint_abs_sm pos = project_combine( area.om->pos(), area.key );
        submap *sm = MAPBUFFER.lookup_submap( pos );
        if( !sm ) {
            // Uniform terrain is deliberately omitted from saves. Recreate
            // only a previously tracked uniform tile, never run mapgen.
            const tripoint_abs_omt tile = project_to<coords::omt>( pos );
            const auto uniform = ter( tile )->get_uniform_terrain();
            if( uniform && generate_uniform( pos, *uniform ) ) {
                sm = MAPBUFFER.lookup_submap( pos );
            }
        }
        if( !sm ) {
            continue;
        }
        // Limit background work without advancing a cursor past unpaid time.
        // A reload, in contrast, must finish all due actions before handoff.
        const time_duration owed = offscreen::enabled_elapsed( area.last, calendar::turn );
        const time_point until = owed > 32 * tick ? area.last + 32 * tick : calendar::turn;
        if( until == calendar::turn ) {
            ++processed;
        }
        if( get_option<bool>( "WANDER_SPAWNS" ) && owed >= tick ) {
            engage_horde( *this, *area.om, area.key, *sm );
        }
        simulate( *this, *area.om, area.key, *sm, area.last, until, area.interval, &edges );
    }

    for( const auto &[mon, to] : edges.moves ) {
        if( mon->is_dead() ) {
            continue;
        }
        point_abs_om from_region;
        tripoint_om_sm from_key;
        std::tie( from_region, from_key ) = project_remain<coords::om>( mon->pos_abs_sm() );
        auto &source = overmaps.at( from_region )->monster_map;
        const auto range = source.equal_range( from_key );
        const auto found = std::find_if( range.first, range.second, [mon]( const auto &entry ) {
            return &entry.second == mon;
        } );
        if( found == range.second ) {
            continue;
        }
        if( here.inbounds( to ) ) {
            // Only an existing goal can lead a monster back into the live bubble.
            // Normal placement checks terrain and active creatures before transfer.
            if( mon->has_dest() && here.inbounds( mon->get_dest() ) ) {
                monster *placed = g->place_critter_at( make_shared_fast<monster>( *mon ), here.get_bub( to ) );
                if( placed ) {
                    placed->set_dest( mon->get_dest() );
                    horde_region::moved( *placed, mon->pos_abs() );
                    horde_simulation::arrive( *placed );
                    source.erase( found );
                    placed->on_load();
                    placed->set_moves( 0 );
                }
            }
            continue;
        }
        const tripoint_abs_sm pos = project_to<coords::sm>( to );
        point_abs_om region;
        tripoint_om_sm key;
        std::tie( region, key ) = project_remain<coords::om>( pos );
        auto dest = overmaps.find( region );
        if( dest == overmaps.end() || occupied_at( *dest->second, key, to ) ) {
            continue;
        }
        submap *sm = MAPBUFFER.lookup_submap( pos );
        if( !sm || !can_enter( *sm, offset( to ) ) ||
            ( horde_simulation::age_seconds( *mon ) >= 0 && !sm->vehicles.empty() ) ) {
            continue;
        }
        if( horde_simulation::age_seconds( *mon ) >= 0 ) {
            horde_simulation::mark_open( *mon, false );
        }
        actor{ mon, nullptr }.move( to );
        auto node = source.extract( found );
        node.key() = key;
        dest->second->monster_map.insert( std::move( node ) );
        track_offscreen( pos );
    }
    for( const auto &[to, left] : edges.sparks ) {
        const tripoint_abs_sm pos = project_to<coords::sm>( to );
        if( here.inbounds( to ) ) {
            const tripoint_bub_ms local = here.get_bub( to );
            const submap *target = MAPBUFFER.lookup_submap( pos );
            const bool natural = target && offscreen::wild::fuel( to, *target, offset( to ) );
            if( !here.has_field_at( local, fd_fire ) &&
                !here.has_flag( ter_furn_flag::TFLAG_FIRE_CONTAINER, local ) &&
                !here.has_flag( ter_furn_flag::TFLAG_SEALED, local ) &&
                !here.has_flag( ter_furn_flag::TFLAG_SWIMMABLE, local ) &&
                ( natural || ( left < 0 && ( here.ter( local ).obj().is_flammable() ||
                                             here.furn( local ).obj().is_flammable() ) ) ) ) {
                here.add_field( local, fd_fire, 1 );
            }
            continue;
        }
        if( !overmaps.count( project_to<coords::om>( pos.xy() ) ) ) {
            continue;
        }
        submap *sm = MAPBUFFER.lookup_submap( pos );
        if( sm && ignite( *sm, offset( to ), to, left ) ) {
            track_offscreen( pos );
        }
    }
    if( enabled ) {
        animal_population::background( player );
    }
    if( automation::telemetry::recording() ) {
        const auto elapsed = std::chrono::steady_clock::now() - started;
        automation::telemetry::performance( active, static_cast<int>( due.size() ), processed,
                                            std::chrono::duration<double, std::milli>( elapsed ).count() );
    }
}
