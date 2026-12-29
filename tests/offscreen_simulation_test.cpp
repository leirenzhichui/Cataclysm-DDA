#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <sstream>
#include <tuple>

#include "activity_actor_definitions.h"
#include "animal_needs.h"
#include "animal_habitat.h"
#include "animal_population.h"
#include "animal_region.h"
#include "automation_ecology.h"
#include "avatar.h"
#include "basecamp.h"
#include "faction.h"
#include "stomach.h"
#include "calendar.h"
#include "cata_catch.h"
#include "cata_scope_helpers.h"
#include "coordinates.h"
#include "creature_tracker.h"
#include "field.h"
#include "field_type.h"
#include "game.h"
#include "horde_simulation.h"
#include "item.h"
#include "json.h"
#include "json_loader.h"
#include "item_location.h"
#include "line.h"
#include "map.h"
#include "map_helpers.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "math_parser_diag_value.h"
#include "memory_fast.h"
#include "mongroup.h"
#include "monster.h"
#include "mtype.h"
#include "npc.h"
#include "offscreen_events.h"
#include "offscreen_history.h"
#include "offscreen_life.h"
#include "offscreen_anomaly.h"
#include "offscreen_wilderness.h"
#include "trap.h"
#include "offscreen_region.h"
#include "offscreen_region_events.h"
#include "omdata.h"
#include "options_helpers.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "player_activity.h"
#include "point.h"
#include "submap.h"
#include "type_id.h"

namespace
{
const ter_str_id dirt( "t_dirt" );
const ter_str_id floor_wood( "t_floor" );
const ter_str_id solid( "t_rock" );
const mtype_id zombie( "mon_zombie" );

submap &remote_ground( const tripoint_abs_sm &pos )
{
    submap *sm = MAPBUFFER.lookup_submap( pos );
    if( !sm ) {
        auto ground = std::make_unique<submap>();
        sm = ground.get();
        REQUIRE( MAPBUFFER.add_submap( pos, ground ) );
    }
    return *sm;
}
} // namespace

TEST_CASE( "offscreen_regions", "[offscreen][overmap]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    std::stringstream original;
    JsonOut state( original );
    offscreen::save( state );
    offscreen::clear();
    on_out_of_scope reset_events( [&]() {
        const JsonValue value = json_loader::from_string( original.str() );
        offscreen::load( value.get_object() );
    } );
    const tripoint_abs_sm pos = get_map().get_abs_sub() + point( MAPSIZE + 10, 0 );
    const tripoint_abs_ms origin = project_to<coords::ms>( pos );
    REQUIRE_FALSE( get_map().inbounds( origin ) );
    point_abs_om region;
    tripoint_om_sm key;
    std::tie( region, key ) = project_remain<coords::om>( pos );
    overmap &om = overmap_buffer.get( region );
    restore_on_out_of_scope restore_monsters( std::move( om.monster_map ) );
    restore_on_out_of_scope restore_schedule( std::move( om.offscreen_updates ) );
    submap &sm = remote_ground( pos );
    restore_on_out_of_scope restore_sm( std::move( sm ) );
    sm = submap();
    sm.set_all_ter( dirt.id() );
    const tripoint_abs_ms player = origin - point( 200, 0 );
    const tripoint_abs_ms start = origin + point( 3, 4 );
    monster walker( zombie );
    walker.spawn( start );
    walker.set_dest( start + point( 7, 0 ) );
    walker.on_unload();
    overmap_buffer.despawn_monster( walker );
    REQUIRE( om.offscreen_updates.count( key ) == 1 );
    monster &saved = om.monster_map.find( key )->second;

    SECTION( "30 second ticks and no double settlement on return" ) {
        calendar::turn += 29_seconds;
        overmap_buffer.process_offscreen( player );
        CHECK( saved.pos_abs() == start );
        calendar::turn += 1_seconds;
        overmap_buffer.process_offscreen( player );
        CHECK( saved.pos_abs() == start + point::east );
        overmap_buffer.process_offscreen( player );
        overmap_buffer.resume_submap( pos, sm );
        CHECK( saved.pos_abs() == start + point::east );
        CHECK( om.offscreen_updates.count( key ) == 0 );
    }
    SECTION( "fire deadlines survive partial settlement without duplicate actions" ) {
        const point_sm_ms p( 5, 6 );
        sm.set_ter( p, floor_wood.id() );
        sm.set_ter( p + point::east, floor_wood.id() );
        sm.set_ter( p + point( 2, 0 ), floor_wood.id() );
        REQUIRE( sm.get_field( p ).add_field( fd_fire, 2 ) );
        ++sm.field_count;
        const int initial_turn = to_turn<int>( calendar::turn );
        calendar::turn += 56_seconds;
        overmap_buffer.process_offscreen( player );
        REQUIRE( saved.pos_abs() == start + point::east );
        REQUIRE( sm.field_count == 2 );
        SECTION( "before the second deadline" ) {
            calendar::turn += 3_seconds;
            overmap_buffer.resume_submap( pos, sm );
            CHECK( sm.field_count == 2 );
            CHECK_FALSE( sm.get_field( p + point( 2, 0 ) ).find_field( fd_fire ) );
        }
        SECTION( "at the second deadline" ) {
            calendar::turn += 4_seconds;
            overmap_buffer.resume_submap( pos, sm );
            REQUIRE( sm.get_field( p + point( 2, 0 ) ).find_field( fd_fire ) );
            CHECK( sm.get_field( p + point( 2, 0 ) ).find_field( fd_fire )->get_field_age() == 0_seconds );
        }
        SECTION( "six seconds after the second deadline" ) {
            calendar::turn += 10_seconds;
            overmap_buffer.resume_submap( pos, sm );
            CHECK( om.offscreen_updates.count( key ) == 0 );
            overmap_buffer.resume_submap( pos, sm );
            REQUIRE( sm.get_field( p ).find_field( fd_fire ) );
            CHECK( sm.get_field( p ).find_field( fd_fire )->get_field_age() == 66_seconds );
            CHECK( sm.field_count == 3 );
            REQUIRE( sm.get_field( p + point( 2, 0 ) ).find_field( fd_fire ) );
            CHECK( sm.get_field( p + point( 2, 0 ) ).find_field( fd_fire )->get_field_age() == 6_seconds );
        }
        const int elapsed = to_turns<int>( calendar::turn - time_point( initial_turn ) );
        CHECK( saved.pos_abs() == start + point( elapsed / 30, 0 ) );
    }
    SECTION( "one second away does not grant melee or a fire damage tick" ) {
        const point_sm_ms p( 3, 4 );
        REQUIRE( sm.get_field( p ).add_field( fd_fire, 2 ) );
        ++sm.field_count;
        monster rival( zombie );
        rival.spawn( start + point::east );
        rival.friendly = -1;
        saved.anger = 100;
        overmap_buffer.despawn_monster( rival );
        calendar::turn += 1_seconds;
        overmap_buffer.resume_submap( pos, sm );
        REQUIRE( sm.get_field( p ).find_field( fd_fire ) );
        CHECK( sm.get_field( p ).find_field( fd_fire )->get_field_age() == 1_seconds );
        for( const auto &entry : om.monster_map ) {
            CHECK( entry.second.get_hp() == walker.get_hp() );
        }
    }
    SECTION( "regional updates wait five minutes" ) {
        const tripoint_abs_ms far = origin - point( 700, 0 );
        calendar::turn += 299_seconds;
        overmap_buffer.process_offscreen( far );
        CHECK( saved.pos_abs() == start );
        calendar::turn += 1_seconds;
        overmap_buffer.process_offscreen( far );
        // Regional dispatch still waits five minutes, but pays the same
        // pursuit steps as ten nearby ticks. Check against a separate run.
        const auto end = saved.pos_abs();
        CHECK_FALSE( saved.has_dest() );
        CHECK( horde_simulation::age_seconds( saved ) == 300 );
        CHECK( rl_dist( start, end ) >= 4 );
        CHECK( rl_dist( start, end ) <= 10 );
    }
    SECTION( "an idle zombie starts wandering after one minute" ) {
        saved.unset_dest();
        calendar::turn += 30_seconds;
        overmap_buffer.process_offscreen( player );
        CHECK( saved.pos_abs() == start );
        calendar::turn += 30_seconds;
        overmap_buffer.process_offscreen( player );
        CHECK( rl_dist( saved.pos_abs(), start ) == 1 );
    }
    SECTION( "a heard destination is remembered through a split two minute pursuit" ) {
        saved.unset_dest();
        saved.wander_to( start + point( 8, 0 ), 300 );
        horde_simulation::depart( saved );
        REQUIRE( saved.get_dest() == start + point( 8, 0 ) );
        const std::string identity = offscreen::identity( saved );
        SECTION( "four independent ticks" ) {
            for( int i = 1; i <= 4; ++i ) {
                calendar::turn += 30_seconds;
                overmap_buffer.process_offscreen( player );
                CHECK( saved.pos_abs() == start + point( i, 0 ) );
            }
        }
        SECTION( "return after 120 seconds" ) {
            calendar::turn += 120_seconds;
        }
        overmap_buffer.resume_submap( pos, sm );
        CHECK( saved.pos_abs() == start + point( 4, 0 ) );
        CHECK( offscreen::identity( saved ) == identity );
        CHECK( om.monster_map.size() == 1 );
        CHECK_FALSE( horde_simulation::can_rejoin( saved ) );
    }
    SECTION( "sealed rooms retain a zombie even after the rejoin delay" ) {
        for( const auto &d : { point::north, point::south, point::west, point::east } ) {
            sm.set_ter( point_sm_ms( 3, 4 ) + d, solid.id() );
        }
        calendar::turn += 1_days;
        overmap_buffer.resume_submap( pos, sm );
        CHECK( saved.pos_abs() == start );
        CHECK_FALSE( saved.has_dest() );
        CHECK_FALSE( horde_simulation::can_rejoin( saved ) );
    }
    SECTION( "outdoor zombies can return to a group after the delay" ) {
        calendar::turn += 6_hours;
        overmap_buffer.resume_submap( pos, sm );
        CHECK( horde_simulation::can_rejoin( saved ) );
    }
    SECTION( "very distant areas settle elapsed time only on return" ) {
        calendar::turn += 10_minutes;
        overmap_buffer.process_offscreen( origin - point( 3000, 0 ) );
        CHECK( saved.pos_abs() == start );
        overmap_buffer.resume_submap( pos, sm );
        const auto after_search = saved.pos_abs();
        CHECK_FALSE( saved.has_dest() );
        CHECK( rl_dist( start, after_search ) >= 2 );
        CHECK( horde_simulation::age_seconds( saved ) == 600 );
        overmap_buffer.resume_submap( pos, sm );
        CHECK( saved.pos_abs() == after_search );
    }
    SECTION( "five years of blocked pursuit do not replay every thirty second deadline" ) {
        monster rival( zombie );
        rival.spawn( start + point( 3, 0 ) );
        rival.friendly = -1;
        saved.anger = 100;
        overmap_buffer.despawn_monster( rival );
        sm.set_ter( point_sm_ms( 4, 4 ), solid.id() );
        sm.set_ter( point_sm_ms( 5, 4 ), solid.id() );
        const int hp = saved.get_hp();
        calendar::turn += 1825_days;
        overmap_buffer.resume_submap( pos, sm );
        CHECK( saved.pos_abs() == start );
        CHECK( saved.get_hp() == hp );
        CHECK( om.monster_map.count( key ) == 2 );
        CHECK( om.offscreen_updates.count( key ) == 0 );
    }
    SECTION( "blocked squares are not crossed" ) {
        sm.set_ter( point_sm_ms( 4, 4 ), solid.id() );
        calendar::turn += 30_seconds;
        overmap_buffer.process_offscreen( player );
        CHECK( saved.pos_abs() == start );
    }
    SECTION( "crossing a submap rekeys one monster exactly once" ) {
        const tripoint_abs_sm next = pos + point::east;
        submap &neighbor = remote_ground( next );
        restore_on_out_of_scope restore_neighbor( std::move( neighbor ) );
        neighbor = submap();
        neighbor.set_all_ter( dirt.id() );
        saved.spawn( origin + point( SEEX - 1, 4 ) );
        saved.set_dest( origin + point( SEEX + 2, 4 ) );
        calendar::turn += 30_seconds;
        overmap_buffer.process_offscreen( player );
        CHECK( saved.pos_abs() == origin + point( SEEX, 4 ) );
        CHECK( om.monster_map.count( key ) == 0 );
        CHECK( om.monster_map.size() == 1 );
        CHECK( om.monster_map.count( key + point::east ) == 1 );
    }
    SECTION( "a hostile encounter has a persistent casualty" ) {
        monster rival( zombie );
        rival.spawn( start + point::east );
        rival.friendly = -1;
        rival.set_hp( 1 );
        saved.anger = 100;
        overmap_buffer.despawn_monster( rival );
        calendar::turn += 30_seconds;
        overmap_buffer.process_offscreen( player );
        int casualties = 0;
        for( const auto &entry : om.monster_map ) {
            casualties += entry.second.is_dead() ? 1 : 0;
        }
        CHECK( casualties == 1 );
    }
    SECTION( "an NPC advances timed work without placing remote items" ) {
        om.monster_map.clear();
        auto worker = make_shared_fast<npc>();
        worker->normalize();
        worker->setID( g->assign_npc_id(), false );
        worker->spawn_at_precise( start );
        worker->assign_activity( chop_logs_activity_actor( 6000, item_location() ) );
        om.insert_npc( worker );
        on_out_of_scope remove_worker( [&]() {
            om.erase_npc( worker->getID() );
        } );
        REQUIRE( worker->activity.moves_left == 6000 );
        calendar::turn += 30_seconds;
        overmap_buffer.process_offscreen( player );
        CHECK( worker->activity.moves_left == 3000 );
        SECTION( "short return credits only the elapsed work" ) {
            calendar::turn += 10_seconds;
            overmap_buffer.resume_submap( pos, sm );
            CHECK( worker->activity.moves_left == 2000 );
        }
        SECTION( "finishing work waits for local item placement" ) {
            calendar::turn += 30_seconds;
            overmap_buffer.process_offscreen( player );
            CHECK( worker->activity.moves_left == 1 );
        }
        CHECK( worker->pos_abs() == start );
    }
    SECTION( "a passing horde transfers a real attacker to a guarded area only once" ) {
        override_option wandering( "WANDER_SPAWNS", "true" );
        om.monster_map.clear();
        auto guard = make_shared_fast<npc>();
        guard->normalize();
        guard->setID( g->assign_npc_id(), false );
        guard->spawn_at_precise( origin + point::east );
        guard->mission = NPC_MISSION_GUARD;
        om.insert_npc( guard );
        on_out_of_scope remove_guard( [&]() {
            om.erase_npc( guard->getID() );
        } );
        mongroup group( mongroup_id( "GROUP_ZOMBIE" ), pos, 0 );
        group.horde = true;
        group.monsters.emplace_back( zombie );
        group.monsters.back().anger = 100;
        om.debug_force_add_group( group );
        calendar::turn += 30_seconds;
        overmap_buffer.process_offscreen( player );
        REQUIRE( om.monster_map.size() == 1 );
        CHECK( om.monster_map.begin()->second.pos_abs() == origin );
        for( const mongroup *remaining : overmap_buffer.groups_at( pos ) ) {
            CHECK_FALSE( remaining->horde );
        }
        calendar::turn += 30_seconds;
        overmap_buffer.process_offscreen( player );
        CHECK( om.monster_map.size() == 1 );
    }
    SECTION( "fire spreads once per tick and does not consume the item clock" ) {
        om.monster_map.clear();
        om.offscreen_updates.clear();
        const time_point touched = sm.last_touched;
        const point_sm_ms p( 5, 5 );
        sm.set_ter( p, floor_wood.id() );
        sm.set_ter( p + point::east, floor_wood.id() );
        sm.set_ter( p + point( 2, 0 ), floor_wood.id() );
        REQUIRE( sm.get_field( p ).add_field( fd_fire, 2 ) );
        ++sm.field_count;
        overmap_buffer.track_offscreen_fire( pos, sm );
        calendar::turn += 30_seconds;
        overmap_buffer.process_offscreen( player );
        CHECK( sm.field_count == 2 );
        CHECK( sm.get_field( p + point::east ).find_field( fd_fire ) );
        CHECK_FALSE( sm.get_field( p + point( 2, 0 ) ).find_field( fd_fire ) );
        calendar::turn += 6_minutes;
        overmap_buffer.process_offscreen( player );
        CHECK( sm.get_ter( p ) == dirt.id() );
        CHECK( sm.field_count == 0 );
        CHECK( sm.last_touched == touched );
        CHECK( om.offscreen_updates.empty() );
    }
    SECTION( "disabled areas do not accumulate a backlog" ) {
        {
            override_option disabled( "OFFSCREEN_SIMULATION", "false" );
            offscreen::sync_option();
            calendar::turn += 5_minutes;
            overmap_buffer.process_offscreen( player );
            CHECK( saved.pos_abs() == start );
        }
        offscreen::sync_option();
        overmap_buffer.resume_submap( pos, sm );
        CHECK( saved.pos_abs() == start );
        CHECK( om.offscreen_updates.empty() );
    }
    SECTION( "save round trip preserves time and absolute monster position" ) {
        calendar::turn += 30_seconds;
        overmap_buffer.process_offscreen( player );
        std::stringstream save;
        om.serialize( save );
        auto loaded = std::make_unique<overmap>( region );
        loaded->unserialize( save );
        REQUIRE( loaded->offscreen_updates == om.offscreen_updates );
        REQUIRE( loaded->monster_map.count( key ) == 1 );
        monster &restored = loaded->monster_map.find( key )->second;
        CHECK( restored.pos_abs() == saved.pos_abs() );
        CHECK( restored.get_dest() == saved.get_dest() );
        CHECK( offscreen::identity( restored ) == offscreen::identity( saved ) );
        CHECK( horde_simulation::age_seconds( restored ) == 30 );
    }
}

TEST_CASE( "offscreen_destination_reactivates_an_edge_npc_twice", "[offscreen][overmap]" )
{
    clear_map();
    map &here = get_map();
    const tripoint_abs_ms edge = here.get_abs( tripoint_bub_ms( MAPSIZE_X - 2, MAPSIZE_Y - 2, 0 ) );
    overmap &om = overmap_buffer.get( project_to<coords::om>( edge.xy() ) );
    auto worker = make_shared_fast<npc>();
    worker->normalize();
    worker->setID( g->assign_npc_id(), false );
    worker->spawn_at_precise( edge );
    om.insert_npc( worker );
    on_out_of_scope cleanup( [&]() {
        g->remove_npc( worker->getID() );
        om.erase_npc( worker->getID() );
    } );
    for( int visit = 0; visit < 2; ++visit ) {
        REQUIRE_FALSE( worker->is_active() );
        g->load_npcs( &here );
        REQUIRE( worker->is_active() );
        CHECK( worker->pos_abs() == edge );
        worker->on_unload();
        g->remove_npc( worker->getID() );
    }
}

TEST_CASE( "offscreen_pursuit_crosses_back_into_the_bubble", "[offscreen][overmap]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    clear_map();
    map &here = get_map();
    const tripoint_bub_ms edge( MAPSIZE_X - 1, 5, 0 );
    const tripoint_abs_ms start = here.get_abs( edge ) + point::east;
    const tripoint_abs_sm pos = project_to<coords::sm>( start );
    submap &sm = remote_ground( pos );
    restore_on_out_of_scope restore_sm( std::move( sm ) );
    sm = submap();
    sm.set_all_ter( dirt.id() );
    overmap &om = overmap_buffer.get( project_to<coords::om>( pos.xy() ) );
    restore_on_out_of_scope restore_monsters( std::move( om.monster_map ) );
    restore_on_out_of_scope restore_schedule( std::move( om.offscreen_updates ) );
    on_out_of_scope cleanup( []() {
        clear_creatures();
    } );
    monster walker( zombie );
    walker.spawn( start );
    walker.set_dest( start + point( -3, 0 ) );
    walker.on_unload();
    overmap_buffer.despawn_monster( walker );
    calendar::turn += 30_seconds;
    overmap_buffer.process_offscreen( here.get_abs( edge ) );
    CHECK( om.monster_map.empty() );
    CHECK( get_creature_tracker().creature_at<monster>( edge ) != nullptr );
}

TEST_CASE( "fixed_ecology_survey", "[offscreen][animal]" )
{
    namespace eco = automation::ecology;
    clear_map();
    override_option needs( "OFFSCREEN_ANIMAL_NEEDS", "true" );
    restore_on_out_of_scope restore_time( calendar::turn );
    on_out_of_scope reset( []() {
        eco::clear();
    } );
    const auto read_stats = []() {
        std::ostringstream data;
        JsonOut out( data );
        out.start_object();
        eco::write( out );
        out.end_object();
        return data.str();
    };
    eco::clear();
    CHECK( eco::command( "sample" ) == 0 );
    REQUIRE( eco::command( "start" ) == 1 );
    const tripoint_abs_ms center = get_avatar().pos_abs();
    monster rabbit( mtype_id( "mon_wild_rabbit" ) );
    rabbit.spawn( center + point( 1, 0 ) );
    eco::moved( rabbit, center );
    eco::moved( rabbit, center + point( 6 * SEEX, 0 ) );
    offscreen::record_death( rabbit, calendar::turn );
    offscreen::record_death( rabbit, calendar::turn );
    const std::string result = read_stats();
    CHECK( result == read_stats() );
    const JsonValue value = json_loader::from_string( result );
    const JsonObject stats = value.get_object().get_object( "ecology" );
    stats.allow_omitted_members();
    REQUIRE( stats.get_bool( "local" ) );
    REQUIRE( stats.get_array( "species" ).size() == 1 );
    const JsonObject row = stats.get_array( "species" ).get_object( 0 );
    row.allow_omitted_members();
    CHECK( row.get_int( "in" ) == 1 );
    CHECK( row.get_int( "dead" ) == 1 );
    CHECK( row.get_int( "alive" ) == 0 );
    CHECK( row.get_int( "added" ) == 0 );
    for( int i = 0; i < 70; ++i ) {
        calendar::turn += 1_days;
        eco::command( "sample" );
    }
    const JsonValue end = json_loader::from_string( read_stats() );
    const JsonObject final_stats = end.get_object().get_object( "ecology" );
    final_stats.allow_omitted_members();
    const JsonArray history = final_stats.get_array( "history" );
    REQUIRE( history.size() == 64 );
    CHECK( history.get_array( 0 ).get_int( 0 ) == 0 );
    CHECK( history.get_array( 63 ).get_int( 0 ) == 70 * 86400 );
    eco::command( "start" );
    const JsonValue fresh = json_loader::from_string( read_stats() );
    const JsonObject restarted = fresh.get_object().get_object( "ecology" );
    restarted.allow_omitted_members();
    CHECK( restarted.get_array( "species" ).empty() );
}

TEST_CASE( "animal_hunger_and_foraging", "[offscreen][overmap][animal]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    override_option needs( "OFFSCREEN_ANIMAL_NEEDS", "true" );
    std::stringstream original;
    JsonOut state( original );
    offscreen::save( state );
    offscreen::clear();
    on_out_of_scope reset_events( [&]() {
        const JsonValue value = json_loader::from_string( original.str() );
        offscreen::load( value.get_object() );
    } );
    const tripoint_abs_sm pos = get_map().get_abs_sub() + point( MAPSIZE + 10, 0 );
    const tripoint_abs_ms start = project_to<coords::ms>( pos ) + point( 3, 4 );
    overmap &om = overmap_buffer.get( project_to<coords::om>( pos.xy() ) );
    restore_on_out_of_scope restore_monsters( std::move( om.monster_map ) );
    restore_on_out_of_scope restore_schedule( std::move( om.offscreen_updates ) );
    submap &sm = remote_ground( pos );
    restore_on_out_of_scope restore_sm( std::move( sm ) );
    sm = submap();
    sm.set_all_ter( dirt.id() );
    const time_point began = calendar::turn;
    const auto place = [&]( const std::string &id, int dx ) -> monster & {
        monster animal( mtype_id{ id } );
        animal.spawn( start + point( dx, 0 ) );
        animal.on_unload();
        overmap_buffer.despawn_monster( animal );
        for( auto &entry : om.monster_map ) {
            if( entry.second.pos_abs() == start + point( dx, 0 ) ) {
                return entry.second;
            }
        }
        FAIL( "Animal was not stored" );
        return om.monster_map.begin()->second;
    };
    const auto advance = [&]( time_duration elapsed ) {
        calendar::turn += elapsed;
        overmap_buffer.resume_submap( pos, sm );
        overmap_buffer.track_offscreen( pos );
    };
    using animal_needs::inspect;
    using animal_needs::diet;
    const ter_str_id grass( "t_grass" );
    const ter_str_id grazed( "t_grass_grazed" );
    const point_sm_ms pen( 3, 4 );
    SECTION( "seasonal recovery follows elapsed time, not visits or season boundaries" ) {
        const time_duration season = calendar::season_length();
        for( int i = 0; i < 4; ++i ) {
            CAPTURE( i );
            const time_point start_of_season = calendar::turn_zero + season * i;
            const int speed[] = { 15, 10, 6, 1 };
            const int seconds = 7 * 86400 * 10 / speed[i];
            // The default winter lasts 91 days. Skip the constant-rate
            // assertion for custom seasons shorter than the recovery time.
            if( seconds >= to_turns<int>( season ) ) {
                continue;
            }
            sm.set_ter( pen, grass.id() );
            REQUIRE( animal_habitat::graze( sm, start, start_of_season, false ) );
            const time_point due = start_of_season + time_duration::from_seconds( seconds );
            animal_habitat::grow( pos, sm, due - 1_seconds, false );
            CHECK( sm.get_ter( pen ) == grazed );
            animal_habitat::grow( pos, sm, due, false );
            CHECK( sm.get_ter( pen ) == grass );
            CHECK_FALSE( animal_habitat::pending( start ) );
        }
    }
    SECTION( "the season boundary credits only the time actually spent in each season" ) {
        const auto summer = calendar::turn_zero + calendar::season_length();
        sm.set_ter( pen, grass.id() );
        REQUIRE( animal_habitat::graze( sm, start, summer - 2_days, false ) );
        // Two spring days earn three summer days' growth. Four more days are required.
        animal_habitat::grow( pos, sm, summer + 4_days - 1_seconds, false );
        REQUIRE( sm.get_ter( pen ) == grazed );
        animal_habitat::grow( pos, sm, summer + 4_days, false );
        CHECK( sm.get_ter( pen ) == grass );
    }
    SECTION( "blood does not cancel regrowth but fire does" ) {
        sm.set_ter( pen, grass.id() );
        REQUIRE( animal_habitat::graze( sm, start, began, false ) );
        sm.get_field( pen ).add_field( fd_blood, 1 );
        animal_habitat::grow( pos, sm, began + 90_days, false );
        CHECK( sm.get_ter( pen ) == grass );
        REQUIRE( animal_habitat::graze( sm, start, began + 90_days, false ) );
        sm.get_field( pen ).add_field( fd_fire, 1 );
        animal_habitat::grow( pos, sm, began + 180_days, false );
        CHECK( sm.get_ter( pen ) == grazed );
        CHECK_FALSE( animal_habitat::pending( start ) );
    }
    SECTION( "original grass height returns after a save and never replaces a building" ) {
        const ter_str_id tall( "t_grass_tall" );
        sm.set_ter( pen, tall.id() );
        for( int i = 0; i < 3; ++i ) {
            REQUIRE( animal_habitat::graze( sm, start, began, false ) );
        }
        CHECK( sm.get_ter( pen ) == grazed );
        animal_habitat::grow( pos, sm, began + 2_days, false );
        std::stringstream saved;
        JsonOut writer( saved );
        offscreen::save( writer );
        offscreen::load( json_loader::from_string( saved.str() ).get_object() );
        REQUIRE( animal_habitat::pending( start ) );
        animal_habitat::grow( pos, sm, began + 365_days, false );
        CHECK( sm.get_ter( pen ) == tall );
        CHECK( animal_habitat::inspect( pos ).restored == 1 );
        REQUIRE( animal_habitat::graze( sm, start, began + 365_days, false ) );
        sm.set_ter( pen, floor_wood.id() );
        animal_habitat::grow( pos, sm, began + 7300_days, false );
        CHECK( sm.get_ter( pen ) == floor_wood );
        CHECK_FALSE( animal_habitat::pending( start ) );
    }
    SECTION( "wild rabbits share one finite range, a pen and a pet cannot use it" ) {
        const auto tile = project_to<coords::omt>( pos );
        const auto old = overmap_buffer.ter( tile );
        on_out_of_scope restore_tile( [&]() {
            overmap_buffer.ter_set( tile, old );
        } );
        overmap_buffer.ter_set( tile, oter_str_id( "field" ).id() );
        sm.set_all_ter( grass.id() );
        monster &wild = place( "mon_wild_rabbit", 0 );
        monster &second = place( "mon_wild_rabbit", 2 );
        REQUIRE( animal_habitat::open_range( wild, sm ) );
        REQUIRE( animal_habitat::feed( wild, sm, began, false ) );
        REQUIRE( animal_habitat::feed( second, sm, began, false ) );
        auto area = animal_habitat::inspect( pos );
        REQUIRE( area.limit == 336 );
        CHECK( area.portions == area.limit - 1 );
        std::stringstream saved;
        JsonOut writer( saved );
        offscreen::save( writer );
        offscreen::load( json_loader::from_string( saved.str() ).get_object() );
        CHECK( animal_habitat::inspect( pos ).portions == area.limit - 1 );
        second.friendly = -1;
        CHECK_FALSE( animal_habitat::feed( second, sm, began, false ) );
        int remaining = ( area.limit - 1 ) * 2;
        while( remaining && animal_habitat::feed( wild, sm, began, false ) ) {
            --remaining;
        }
        CHECK_FALSE( animal_habitat::feed( wild, sm, began, false ) );
        const auto low = animal_habitat::inspect( pos );
        CHECK( low.portions == remaining / 2 );
        CHECK( low.portions <= low.winter_store + 1 );
        animal_habitat::grow( pos, sm, began + 1_days, false );
        CHECK( animal_habitat::inspect( pos ).portions <= remaining / 2 + 6 );
        sm.set_ter( pen, dirt.id() );
        for( const point &d : { point::north, point::south, point::east, point::west } ) {
            sm.set_ter( pen + d, solid.id() );
        }
        CHECK_FALSE( animal_habitat::open_range( wild, sm ) );
        advance( 10_days );
        CHECK( wild.is_dead() );
        CHECK( offscreen::death_time( wild ) == began + 4_days );
        CHECK( animal_needs::natural_meals( wild ) == 0 );
    }
    SECTION( "empty habitat recovery preserves provenance and respects isolation" ) {
        const auto next = pos + point::east;
        const auto far = next + point::east;
        const std::set<tripoint_abs_sm> region{ pos, next, far };
        submap &east = remote_ground( next );
        submap &other = remote_ground( far );
        restore_on_out_of_scope restore_east( std::move( east ) );
        restore_on_out_of_scope restore_far( std::move( other ) );
        east = submap();
        other = submap();
        const auto first = project_to<coords::omt>( pos );
        const auto second = project_to<coords::omt>( far );
        const auto old1 = overmap_buffer.ter( first );
        const auto old2 = overmap_buffer.ter( second );
        on_out_of_scope restore_tile( [&]() {
            overmap_buffer.ter_set( first, old1 );
            overmap_buffer.ter_set( second, old2 );
        } );
        overmap_buffer.ter_set( first, oter_str_id( "field" ).id() );
        overmap_buffer.ter_set( second, oter_str_id( "field" ).id() );
        for( submap *ground : { &sm, &east, &other } ) {
            ground->set_all_ter( grass.id() );
        }
        monster &dead = place( "mon_wild_rabbit", 0 );
        const std::string previous = offscreen::identity( dead );
        dead.set_hp( 0 );
        offscreen::record_death( dead, began );
        const auto residents = [&]( const tripoint_abs_sm &where ) {
            std::set<std::string> result;
            for( auto &entry : om.monster_map ) {
                monster &m = entry.second;
                if( !m.is_dead() && m.pos_abs_sm() == where ) {
                    result.insert( offscreen::identity( m ) );
                }
            }
            return result;
        };
        const auto setup = [&]( int offset, int num ) {
            for( int i = 0; i < num; ++i ) {
                monster &mon = place( "mon_squirrel", offset * SEEX + i );
                animal_needs::arrive( mon );
            }
        };
        const auto resolve = [&]( time_duration elapsed ) {
            calendar::turn += elapsed;
            // This unit test isolates the region pass after all three clocks
            // are synchronized. The live fixtures use the full meal scheduler.
            for( auto &entry : om.offscreen_updates ) {
                entry.second = calendar::turn;
            }
            animal_population::regional( region );
        };
        REQUIRE( residents( pos ).empty() );
        SECTION( "two lone wolves can reunite without cloning or shuttling" ) {
            animal_needs::arrive( place( "mon_wolf", SEEX ) );
            animal_needs::arrive( place( "mon_wolf", 2 * SEEX ) );
            auto expected = residents( next );
            expected.insert( *residents( far ).begin() );
            resolve( 89_days );
            REQUIRE( residents( next ).size() == 1 );
            resolve( 1_days );
            CHECK( residents( next ) == expected );
            CHECK( residents( far ).empty() );
            resolve( 0_seconds );
            CHECK( residents( next ) == expected );
        }
        SECTION( "a lone deer receives a real mate while a pair stays behind" ) {
            for( int i = 0; i < 3; ++i ) {
                animal_needs::arrive( place( "mon_deer", SEEX + i ) );
            }
            animal_needs::arrive( place( "mon_deer", 2 * SEEX ) );
            const auto before = residents( next );
            REQUIRE( before.size() == 3 );
            resolve( 89_days );
            CHECK( residents( next ) == before );
            CHECK( residents( far ).size() == 1 );
            resolve( 1_days );
            REQUIRE( residents( next ).size() == 2 );
            REQUIRE( residents( far ).size() == 2 );
            for( const auto &id : before ) {
                CHECK( residents( next ).count( id ) + residents( far ).count( id ) == 1 );
            }
            resolve( 0_seconds );
            CHECK( residents( far ).size() == 2 );
        }
        SECTION( "historical settlements have a clock and cannot replay on the same return" ) {
            calendar::turn += 12 * 364_days;
            animal_population::catch_up( pos, 1 );
            const auto checkpoints = animal_population::checkpoints( began );
            REQUIRE_FALSE( checkpoints.empty() );
            const auto latest = checkpoints.back();
            CHECK( latest < calendar::turn );
            CHECK( latest >= calendar::turn - 364_days );
            REQUIRE( om.offscreen_updates.at( project_remain<coords::om>( pos ).remainder_tripoint ) == latest );
            const auto before = residents( pos );
            const auto entities = om.monster_map.size();
            CHECK( entities > 1 );
            animal_population::catch_up( pos, 1 );
            CHECK( residents( pos ) == before );
            CHECK( om.monster_map.size() == entities );
        }
        SECTION( "annual dispersal uses visited vacancies only once on the incoming strip" ) {
            calendar::turn = calendar::turn_zero + 60_days;
            setup( 1, 3 );
            const auto before = residents( next );
            REQUIRE( before.size() == 3 );
            other.last_touched = calendar::turn;
            bool eligible = false;
            SECTION( "vacant ground at departure" ) {
                eligible = true;
            }
            SECTION( "no history for the destination" ) {
                other.last_touched = calendar::turn_zero;
            }
            SECTION( "destination still local at the boundary" ) {
                other.last_touched = calendar::turn + 364_days;
            }
            SECTION( "active fields at destination" ) {
                other.get_field( pen ).add_field( fd_fire, 1 );
                other.field_count = 1;
            }
            calendar::turn += 364_days;
            const auto settle_strip = [&]() {
                animal_population::catch_up( next, 2, point_rel_sm( 0, -1 ) );
            };
            settle_strip();
            const auto arrived = residents( far );
            CHECK( arrived.size() == ( eligible ? 1 : 0 ) );
            CHECK( residents( next ).size() + arrived.size() == 3 );
            for( const auto &id : arrived ) {
                CHECK( before.count( id ) == 1 );
            }
            settle_strip();
            CHECK( residents( far ) == arrived );
        }
        SECTION( "nearby surplus disperses without hunger" ) {
            setup( 1, 3 );
            const auto before = residents( next );
            REQUIRE( before.size() == 3 );
            resolve( 13_days );
            CHECK( residents( pos ).empty() );
            resolve( 1_days );
            REQUIRE( residents( pos ).size() == 1 );
            CHECK( before.count( *residents( pos ).begin() ) == 1 );
            CHECK( residents( next ).size() == 2 );
            CHECK( om.monster_map.size() == 4 );
            resolve( 0_seconds );
            CHECK( residents( next ).size() == 2 );
        }
        SECTION( "regional transfers require a connected route and keep the original id" ) {
            setup( 2, 2 );
            const auto before = residents( far );
            east.set_all_ter( solid.id() );
            resolve( 84_days );
            CHECK( residents( pos ).empty() );
            CHECK( residents( far ) == before );
            east.set_all_ter( grass.id() );
            resolve( 7300_days );
            REQUIRE( residents( pos ).size() == 1 );
            CHECK( before.count( *residents( pos ).begin() ) == 1 );
            CHECK( residents( far ).size() == 1 );
        }
        SECTION( "new wildlife after isolation never restores the dead individual" ) {
            resolve( 89_days );
            CHECK( residents( pos ).empty() );
            std::stringstream saved;
            JsonOut writer( saved );
            offscreen::save( writer );
            offscreen::load( json_loader::from_string( saved.str() ).get_object() );
            resolve( 7300_days );
            const auto after = residents( pos );
            REQUIRE( after.size() == 1 );
            CHECK( !after.count( previous ) );
            CHECK( dead.is_dead() );
            resolve( 0_seconds );
            resolve( 365_days );
            CHECK( residents( pos ) == after );
        }
        SECTION( "closed ground and the feature switch prohibit introductions" ) {
            sm.set_all_ter( solid.id() );
            resolve( 7300_days );
            CHECK( residents( pos ).empty() );
            sm.set_all_ter( grass.id() );
            override_option off( "OFFSCREEN_ANIMAL_NEEDS", "false" );
            resolve( 730_days );
            CHECK( residents( pos ).empty() );
        }
    }
    SECTION( "hungering animals cross once on foot and keep their identity" ) {
        const auto dest = pos + point::east;
        submap &east = remote_ground( dest );
        restore_on_out_of_scope restore_east( std::move( east ) );
        east = submap();
        east.set_all_ter( grass.id() );
        const auto tile = project_to<coords::omt>( dest );
        const auto old = overmap_buffer.ter( tile );
        on_out_of_scope restore_tile( [&]() {
            overmap_buffer.ter_set( tile, old );
        } );
        overmap_buffer.ter_set( tile, oter_str_id( "field" ).id() );
        sm.set_all_ter( solid.id() );
        for( int x = 9; x < SEEX; ++x ) {
            sm.set_ter( point_sm_ms( x, 4 ), dirt.id() );
        }
        monster &rabbit = place( "mon_wild_rabbit", 6 );
        const std::string id = offscreen::identity( rabbit );
        SECTION( "a wall blocks even a starving rabbit" ) {
            sm.set_ter( point_sm_ms( 11, 4 ), solid.id() );
            advance( 5_days );
            CHECK( rabbit.is_dead() );
            CHECK( animal_needs::history( rabbit ).crossings == 0 );
        }
        SECTION( "a reachable patch across the boundary saves the rabbit" ) {
            advance( 18_hours );
            REQUIRE( rabbit.pos_abs() == start + point( 7, 0 ) );
            advance( 10_minutes );
            CHECK( rabbit.pos_abs_sm() == pos );
            advance( 7_hours );
            REQUIRE( rabbit.pos_abs_sm() == dest );
            CHECK( animal_needs::history( rabbit ).crossings == 1 );
            CHECK( animal_needs::natural_meals( rabbit ) > 0 );
            CHECK( om.monster_map.size() == 1 );
            CHECK( offscreen::identity( rabbit ) == id );
        }
    }
    SECTION( "wildlife shares finite adjacent resources over connected terrain" ) {
        const auto east = pos + point::east;
        const auto west = pos + point::west;
        const auto north = pos + point::north;
        const auto south = pos + point::south;
        submap &e = remote_ground( east );
        submap &w = remote_ground( west );
        submap &n = remote_ground( north );
        submap &s = remote_ground( south );
        restore_on_out_of_scope restore_e( std::move( e ) );
        restore_on_out_of_scope restore_w( std::move( w ) );
        restore_on_out_of_scope restore_n( std::move( n ) );
        restore_on_out_of_scope restore_s( std::move( s ) );
        std::map<tripoint_abs_omt, oter_id> original_tiles;
        on_out_of_scope restore_tiles( [&]() {
            for( const auto &entry : original_tiles ) {
                overmap_buffer.ter_set( entry.first, entry.second );
            }
        } );
        for( const auto &key : { pos, east, west, north, south } ) {
            const auto tile = project_to<coords::omt>( key );
            original_tiles.emplace( tile, overmap_buffer.ter( tile ) );
            overmap_buffer.ter_set( tile, oter_str_id( "field" ).id() );
            submap &ground = remote_ground( key );
            ground = submap();
            ground.set_all_ter( key == east || key == pos ? grass.id() : solid.id() );
        }
        SECTION( "minutes allow bounded movement without replacing individual animals" ) {
            std::map<std::string, tripoint_abs_ms> seen;
            for( int i = 0; i < 6; ++i ) {
                monster &m = place( "mon_deer", i );
                seen.emplace( offscreen::identity( m ), m.pos_abs() );
            }
            calendar::turn += 5_minutes;
            animal_region::prepare( pos, 1 );
            CHECK_FALSE( animal_region::active( pos ) );
            animal_region::return_to_map( { pos } );
            int moved = 0;
            std::set<tripoint_abs_ms> occupied;
            for( auto &entry : om.monster_map ) {
                monster &m = entry.second;
                const auto &before = seen.at( offscreen::identity( m ) );
                CHECK( rl_dist( m.pos_abs(), before ) <= 5 );
                CHECK( m.pos_abs_sm() == pos );
                CHECK( occupied.insert( m.pos_abs() ).second );
                moved += before != m.pos_abs();
            }
            CHECK( moved > 0 );
            CHECK( occupied.size() == 6 );
        }
        SECTION( "named wildlife keeps its identity after a long absence" ) {
            monster &m = place( "mon_deer", 0 );
            m.nickname = "Doe";
            calendar::turn += 364_days;
            animal_region::prepare( pos, 1 );
            CHECK_FALSE( animal_region::active( pos ) );
            REQUIRE( om.monster_map.size() == 1 );
            CHECK( om.monster_map.begin()->second.nickname == "Doe" );
        }
        SECTION( "regional wildlife persists and monthly results are independent of polling" ) {
            const auto snapshot = []() {
                std::stringstream saved;
                JsonOut writer( saved );
                offscreen::save( writer );
                return saved.str();
            };
            const auto indices = [&]() {
                std::stringstream data;
                JsonOut out( data );
                out.start_object();
                animal_population::write_region( out, pos, 0 );
                out.end_object();
                return data.str();
            };
            const std::string first = offscreen::identity( place( "mon_deer", 0 ) );
            place( "mon_deer", 1 );
            calendar::turn += 3_days;
            animal_region::prepare( pos, 1 );
            CHECK_FALSE( animal_region::active( pos ) );
            REQUIRE( om.monster_map.size() == 2 );
            calendar::turn += 4_days;
            animal_region::prepare( pos, 1 );
            REQUIRE( animal_region::active( pos ) );
            REQUIRE( om.monster_map.empty() );
            const auto saved = snapshot();
            calendar::turn = began + 12012_days;
            animal_region::prepare( pos, 1 );
            const auto direct = indices();
            const JsonObject region = json_loader::from_string( direct ).get_object().get_object( "region" );
            CHECK( region.get_int( "cells" ) == 1 );
            CHECK( region.get_int( "active" ) == 1 );
            CHECK( region.get_int( "months" ) > 300 );
            CHECK( region.get_int( "through" ) <= to_turn<int>( calendar::turn ) );
            for( const char *key : { "deer", "wolves", "rabbits", "squirrels", "vegetation", "prey",
                                     "pressure", "threat" } ) {
                const int value = region.get_int( key );
                CHECK( value >= 0 );
                CHECK( value <= 100 );
            }
            calendar::turn = began + 7_days;
            offscreen::load( json_loader::from_string( saved ).get_object() );
            REQUIRE( animal_region::active( pos ) );
            for( int i = 1; i <= 33; ++i ) {
                calendar::turn = began + i * 364_days;
                animal_region::prepare( pos, 1 );
            }
            CHECK( indices() == direct );
            animal_region::return_to_map( { pos } );
            CHECK_FALSE( animal_region::active( pos ) );
            const size_t size = om.monster_map.size();
            REQUIRE( size > 0 );
            for( auto &entry : om.monster_map ) {
                CHECK( offscreen::identity( entry.second ) != first );
            }
            animal_region::return_to_map( { pos } );
            CHECK( om.monster_map.size() == size );
        }
        SECTION( "a pup consumes half a portion locally and across the boundary" ) {
            monster &pup = place( "mon_wolf_pup", 0 );
            pup.set_value( "__eco_age", 0 );
            REQUIRE( animal_needs::juvenile( pup ) );
            for( int i = 0; i < 2; ++i ) {
                REQUIRE( animal_habitat::small_prey( pup, sm, began ) );
                REQUIRE( animal_habitat::range_meal( pup, sm, began ) );
            }
            CHECK( animal_habitat::prey_stock( pos ) == 83 );
            CHECK( animal_habitat::prey_stock( east ) == 83 );
            std::stringstream saved;
            JsonOut writer( saved );
            REQUIRE( animal_habitat::small_prey( pup, sm, began ) );
            offscreen::save( writer );
            offscreen::load( json_loader::from_string( saved.str() ).get_object() );
            REQUIRE( animal_habitat::small_prey( pup, sm, began ) );
            CHECK( animal_habitat::prey_stock( pos ) == 82 );
            pup.set_value( "__eco_age", pup.type->age_grow * 4 - 1 );
            advance( 6_hours );
            REQUIRE( pup.type->id == mtype_id( "mon_wolf" ) );
            CHECK_FALSE( animal_needs::juvenile( pup ) );
            REQUIRE( animal_habitat::small_prey( pup, sm, calendar::turn ) );
            CHECK( animal_habitat::prey_stock( pos ) == 81 );
        }
        SECTION( "a full but isolated patch cannot sustain a new wolf family" ) {
            e.set_all_ter( solid.id() );
            monster &wolf = place( "mon_wolf", 0 );
            REQUIRE( animal_habitat::food_score( pos, began, true ) == 84 );
            CHECK_FALSE( animal_habitat::supports_family( wolf, sm, began, true, 3 ) );
            CHECK( animal_habitat::food_score( pos, began, true ) == 84 );
        }
        SECTION( "a stranded pup has no free meals or immunity to starvation" ) {
            sm.set_all_ter( solid.id() );
            sm.set_ter( pen, dirt.id() );
            monster &pup = place( "mon_wolf_pup", 0 );
            pup.set_value( "__eco_age", 0 );
            advance( 8_days );
            CHECK( pup.is_dead() );
            CHECK( animal_needs::history( pup ).small_prey == 0 );
            CHECK( animal_habitat::prey_stock( east ) == 0 );
        }
        SECTION( "a wolf pair raises a pup on a connected forest range" ) {
            for( const auto &key : { pos, east, west, north, south } ) {
                overmap_buffer.ter_set( project_to<coords::omt>( key ), oter_str_id( "forest" ).id() );
                remote_ground( key ).set_all_ter( grass.id() );
            }
            monster &a = place( "mon_wolf", 0 );
            monster &b = place( "mon_wolf", 1 );
            advance( 365_days );
            REQUIRE( animal_needs::history( a ).births + animal_needs::history( b ).births == 1 );
            REQUIRE( om.monster_map.size() == 3 );
            advance( 42_days );
            int grown = 0;
            for( const auto &entry : om.monster_map ) {
                const monster &wolf = entry.second;
                if( wolf.maybe_get_value( "__eco_parent" ) ) {
                    CHECK_FALSE( animal_needs::juvenile( wolf ) );
                    CHECK( wolf.type->id == mtype_id( "mon_wolf" ) );
                    ++grown;
                }
            }
            CHECK( grown == 1 );
        }
        SECTION( "one trip debits the neighbor and cannot cross a wall or exhaust its reserve" ) {
            monster &deer = place( "mon_deer", 0 );
            const int before = animal_habitat::food_score( east, began, false );
            REQUIRE( animal_habitat::range_meal( deer, sm, began ) );
            CHECK( animal_habitat::food_score( east, began, false ) == before - 2 );
            CHECK( animal_habitat::inspect( pos ).meals == 0 );
            CHECK( deer.pos_abs() == start );
            for( int y = 0; y < SEEY; ++y ) {
                e.set_ter( point_sm_ms( 0, y ), solid.id() );
            }
            CHECK_FALSE( animal_habitat::range_meal( deer, sm, began ) );
            e.set_all_ter( grass.id() );
            deer.friendly = -1;
            CHECK_FALSE( animal_habitat::range_meal( deer, sm, began ) );
            deer.friendly = 0;
            monster &rabbit = place( "mon_wild_rabbit", 1 );
            CHECK_FALSE( animal_habitat::range_meal( rabbit, sm, began ) );
            animal_habitat::scoped_survey survey( true );
            int meals = 1;
            while( meals < 200 && animal_habitat::range_meal( deer, sm, began ) ) {
                ++meals;
            }
            const auto r = animal_habitat::inspect( east );
            CHECK( meals < 200 );
            CHECK( r.meals == meals );
            CHECK( r.portions == r.limit - meals * 2 );
            CHECK( r.portions >= r.limit / 4 );
            CHECK( r.portions >= r.winter_store );
        }
        SECTION( "a wolf cannot spend tomorrow's prey and consumes no grass" ) {
            monster &wolf = place( "mon_wolf", 0 );
            REQUIRE( animal_habitat::range_meal( wolf, sm, began + 1_days ) );
            CHECK_FALSE( animal_habitat::range_meal( wolf, sm, began ) );
            CHECK( animal_habitat::prey_stock( east ) == 83 );
            CHECK( animal_habitat::inspect( east ).meals == 0 );
        }
        SECTION( "one smoke snapshot cannot starve the whole region retroactively" ) {
            monster &deer = place( "mon_deer", 0 );
            for( int y = 0; y < SEEY; ++y ) {
                for( int x = 0; x < SEEX; ++x ) {
                    sm.get_field( point_sm_ms( x, y ) ).add_field( fd_smoke, 1 );
                }
            }
            calendar::turn += 365_days;
            const animal_habitat::scoped_survey survey( true );
            CHECK_FALSE( animal_habitat::natural_step( start, sm ) );
            CHECK_FALSE( animal_habitat::feed( deer, sm, calendar::turn, false ) );
            CHECK( animal_habitat::feed( deer, sm, began, false ) );
            CHECK( animal_habitat::range_meal( deer, sm, began ) );
            CHECK_FALSE( animal_habitat::range_meal( deer, sm, calendar::turn ) );
            CHECK_FALSE( animal_habitat::feed( deer, sm, calendar::turn - 6_hours + 1_seconds, false ) );
            CHECK( sm.get_field( pen ).find_field( fd_smoke ) != nullptr );
        }
        SECTION( "fire blocks access even during a long catch-up" ) {
            monster &deer = place( "mon_deer", 0 );
            sm.get_field( pen ).add_field( fd_fire, 2 );
            calendar::turn += 365_days;
            CHECK_FALSE( animal_habitat::feed( deer, sm, began, false ) );
            CHECK_FALSE( animal_habitat::range_meal( deer, sm, began ) );
        }
        SECTION( "a sealed deer still consumes its reserves" ) {
            sm.set_all_ter( solid.id() );
            sm.set_ter( pen, dirt.id() );
            monster &deer = place( "mon_deer", 0 );
            advance( 9_days );
            CHECK_FALSE( deer.is_dead() );
            advance( 1_days );
            CHECK( deer.is_dead() );
            CHECK( offscreen::death_time( deer ) == began + 10_days );
            CHECK( animal_habitat::inspect( east ).meals == 0 );
        }
        SECTION( "one year in hourly and six hour steps gives the same food ledger" ) {
            for( submap *ground : { &w, &n, &s } ) {
                ground->set_all_ter( grass.id() );
            }
            const auto simulate_diet = [&]( int seconds ) {
                animal_habitat::clear();
                sm.set_all_ter( grass.id() );
                monster deer( mtype_id( "mon_deer" ) );
                deer.spawn( start );
                bool approaching = false;
                auto step = start;
                const int year = to_turns<int>( calendar::season_length() * 4 );
                int elapsed = 0;
                animal_habitat::scoped_survey survey( seconds == 21600 );
                while( elapsed < year ) {
                    const int dt = std::min( seconds, year - elapsed );
                    elapsed += dt;
                    const bool alive = animal_needs::remote_turn( deer, dt,
                                       began + time_duration::from_seconds( elapsed ), sm, {}, false, step,
                                       approaching, []( const tripoint_abs_ms & ) { return false; } );
                    if( !alive || step != start ) {
                        break;
                    }
                }
                std::vector<int> result{ elapsed, animal_needs::natural_meals( deer ),
                                         inspect( deer ).fullness, inspect( deer ).reserve };
                for( const auto &key : { pos, east, west, north, south } ) {
                    const auto r = animal_habitat::inspect( key );
                    result.push_back( r.meals );
                    result.push_back( r.portions );
                }
                return result;
            };
            const auto slow = simulate_diet( 3600 );
            const auto fast = simulate_diet( 21600 );
            CHECK( slow == fast );
            CHECK( fast[1] == to_days<int>( calendar::season_length() ) * 8 );
        }
        SECTION( "a well supplied family can outlive both parents across different visit intervals" ) {
            // Remove encounters and habitat differences from the visit comparison.
            submap &ne = remote_ground( north + point::east );
            submap &nw = remote_ground( north + point::west );
            submap &se = remote_ground( south + point::east );
            submap &sw = remote_ground( south + point::west );
            restore_on_out_of_scope restore_ne( std::move( ne ) );
            restore_on_out_of_scope restore_nw( std::move( nw ) );
            restore_on_out_of_scope restore_se( std::move( se ) );
            restore_on_out_of_scope restore_sw( std::move( sw ) );
            for( int x = -1; x <= 1; ++x ) {
                for( int y = -1; y <= 1; ++y ) {
                    const auto key = pos + point( x, y );
                    const auto tile = project_to<coords::omt>( key );
                    original_tiles.emplace( tile, overmap_buffer.ter( tile ) );
                    overmap_buffer.ter_set( tile, oter_str_id( "forest" ).id() );
                    submap &ground = remote_ground( key );
                    ground = submap();
                    ground.set_all_ter( grass.id() );
                }
            }
            for( const std::string &id : { std::string( "mon_deer" ), std::string( "mon_wolf" ) } ) {
                DYNAMIC_SECTION( id ) {
                    const auto run = [&]( int years ) {
                        calendar::turn = began;
                        om.monster_map.clear();
                        om.offscreen_updates.clear();
                        offscreen::clear();
                        monster &first = place( id, 0 );
                        monster &second = place( id, 1 );
                        animal_population::observe( first );
                        animal_population::observe( second );
                        for( int i = 0; i < 33; i += years ) {
                            calendar::turn += 364_days * years;
                            animal_population::catch_up( pos, 1 );
                            overmap_buffer.resume_submap( pos, sm );
                            overmap_buffer.track_offscreen( pos );
                        }
                        CHECK( first.is_dead() );
                        CHECK( second.is_dead() );
                        const auto last_parent = std::max( offscreen::death_time( first ),
                                                           offscreen::death_time( second ) );
                        std::map<std::string, std::vector<int>> family;
                        int living = 0;
                        int replacements = 0;
                        for( auto &entry : om.monster_map ) {
                            monster &mon = entry.second;
                            // Small wildlife may settle after the family dies out.
                            if( mon.type->id.str() != id && mon.type->id != first.type->baby_type.baby_monster ) {
                                continue;
                            }
                            const auto end = offscreen::death_time( mon );
                            const auto meals = animal_needs::history( mon );
                            family[offscreen::identity( mon )] = { to_turn<int>( end ), meals.births,
                                                                  meals.small_prey, animal_needs::natural_meals( mon ), mon.get_hp() };
                            if( end > last_parent ) {
                                CHECK( mon.maybe_get_value( "__eco_parent" ) != nullptr );
                                ++replacements;
                            }
                            living += !mon.is_dead();
                        }
                        CAPTURE( id, years, living, replacements );
                        CHECK( replacements >= 2 );
                        CHECK( living <= 4 );
                        if( id == "mon_deer" ) {
                            CHECK( living >= 2 );
                        }
                        return family;
                    };
                    const auto annual = run( 1 );
                    const auto continuous = run( 33 );
                    CHECK( annual == continuous );
                }
            }
        }
        SECTION( "several years of shifts do not require the animal to leave its range" ) {
            for( const std::string &id : { std::string( "mon_deer" ), std::string( "mon_wolf" ) } ) {
                DYNAMIC_SECTION( id ) {
                    for( submap *ground : { &w, &n, &s } ) {
                        ground->set_all_ter( grass.id() );
                    }
                    monster &animal = place( id, 0 );
                    // Isolate food supply from the finite wildlife clock.
                    animal.set_value( "__eco_life", 100000 );
                    const auto length = calendar::season_length() * 4;
                    advance( length * 10 );
                    CHECK_FALSE( animal.is_dead() );
                    CHECK( animal_needs::history( animal ).crossings == 0 );
                    CHECK( animal.pos_abs() == start );
                    const auto meals = animal_needs::natural_meals( animal ) +
                                       animal_needs::history( animal ).small_prey;
                    CHECK( meals >= to_days<int>( length ) * 20 - 1 );
                    advance( 0_seconds );
                    CHECK( animal_needs::natural_meals( animal ) +
                           animal_needs::history( animal ).small_prey == meals );
                }
            }
        }
    }
    SECTION( "small prey are finite and independent of plant stock" ) {
        const auto tile = project_to<coords::omt>( pos );
        const auto old = overmap_buffer.ter( tile );
        on_out_of_scope restore_tile( [&]() {
            overmap_buffer.ter_set( tile, old );
        } );
        overmap_buffer.ter_set( tile, oter_str_id( "forest" ).id() );
        sm.set_all_ter( grass.id() );
        monster &wolf = place( "mon_wolf", 0 );
        advance( 12_hours );
        CHECK( animal_needs::history( wolf ).small_prey == 0 );
        advance( 6_hours );
        REQUIRE( animal_needs::history( wolf ).small_prey == 1 );
        const int stock = animal_habitat::food_score( pos, calendar::turn, true );
        REQUIRE( stock == 167 );
        for( int i = 0; i < stock; ++i ) {
            REQUIRE( animal_habitat::small_prey( wolf, sm, calendar::turn ) );
        }
        CHECK_FALSE( animal_habitat::small_prey( wolf, sm, calendar::turn ) );
        std::stringstream saved;
        JsonOut writer( saved );
        offscreen::save( writer );
        offscreen::load( json_loader::from_string( saved.str() ).get_object() );
        CHECK( animal_habitat::food_score( pos, calendar::turn, true ) == 0 );
        CHECK( animal_habitat::food_score( pos, calendar::turn, false ) > 0 );
        CHECK( animal_habitat::food_score( pos, calendar::turn + 1_days, true ) <= 3 );
        const time_point winter = calendar::turn_zero + 7 * calendar::season_length();
        REQUIRE( animal_habitat::small_prey( wolf, sm, winter ) );
        CHECK_FALSE( animal_habitat::small_prey( wolf, sm, winter - 1_days ) );
        CHECK( animal_habitat::food_score( pos, winter - 1_days, true ) == 0 );
        for( int i = 0; i < 167; ++i ) {
            REQUIRE( animal_habitat::small_prey( wolf, sm, winter ) );
        }
        CHECK( animal_habitat::food_score( pos, winter + 10_days, true ) == 10 );
    }
    for( const std::string &terrain : { std::string( "field" ), std::string( "forest" ),
                                       std::string( "farm_1_north" ) } ) {
        for( const bool damaged : { false, true } ) {
            DYNAMIC_SECTION( terrain << " habitat loss " << damaged ) {
                const auto tile = project_to<coords::omt>( pos );
                const auto old = overmap_buffer.ter( tile );
                on_out_of_scope restore_tile( [&]() {
                    overmap_buffer.ter_set( tile, old );
                } );
                overmap_buffer.ter_set( tile, oter_str_id( terrain ).id() );
                sm.set_all_ter( grass.id() );
                monster &a = place( "mon_wild_rabbit", 0 );
                monster &b = place( "mon_wild_rabbit", 1 );
                REQUIRE( animal_needs::controls_birth( a ) );
                advance( 28_days - 1_seconds );
                REQUIRE( om.monster_map.size() == 2 );
                advance( 1_seconds );
                REQUIRE( animal_needs::history( a ).births + animal_needs::history( b ).births == 1 );
                REQUIRE( om.monster_map.size() == 3 );
                const auto babies = [&]() {
                    return std::count_if( om.monster_map.begin(), om.monster_map.end(), []( const auto &it ) {
                        return !it.second.is_dead() && animal_needs::juvenile( it.second );
                    } );
                };
                CHECK( babies() == 1 );
                // On damaged terrain the first juvenile can be the only
                // survivor. Keep its lifetime outside this food-only test too.
                for( auto &entry : om.monster_map ) {
                    entry.second.set_value( "__eco_life", 100000 );
                }
                advance( 23_days );
                CHECK( babies() == 0 );
                REQUIRE( om.monster_map.size() == 3 );
                if( damaged ) {
                    // Remove half the cover and exhaust the available plant reserve.
                    for( int y = SEEY / 2; y < SEEY; ++y ) {
                        for( int x = 0; x < SEEX; ++x ) {
                            sm.set_ter( point_sm_ms( x, y ), dirt.id() );
                        }
                    }
                    for( int n = 0; n < 672 && animal_habitat::feed( a, sm, calendar::turn, false ); ++n ) {
                    }
                }
                for( const int year : { 1, 5, 10, 20 } ) {
                    advance( calendar::season_length() * ( 4 * year ) - ( calendar::turn - began ) );
                    int dead = 0;
                    int births = 0;
                    int moves = 0;
                    for( const auto &entry : om.monster_map ) {
                        dead += entry.second.is_dead();
                        const auto history = animal_needs::history( entry.second );
                        births += history.births;
                        moves += history.crossings;
                    }
                    const auto area = animal_habitat::inspect( pos );
                    int cover = 0;
                    for( int y = 0; y < SEEY; ++y ) {
                        for( int x = 0; x < SEEX; ++x ) {
                            cover += sm.get_ter( point_sm_ms( x, y ) ) == grass;
                        }
                    }
                    const int alive = static_cast<int>( om.monster_map.size() ) - dead;
                    std::printf( "P545 %s loss=%d y=%d adults=%d young=%d births=%d dead=%d moves=%d cover=%d stock=%d\n",
                                 terrain.c_str(), damaged, year, alive - static_cast<int>( babies() ),
                                 static_cast<int>( babies() ), births, dead, moves, cover, area.portions );
                    CHECK( alive + dead == 2 + births );
                    CHECK( alive >= ( damaged ? 1 : 2 ) );
                    CHECK( alive <= 3 );
                    CHECK( area.limit == ( damaged ? 168 : 336 ) );
                    CHECK( cover >= ( damaged ? 72 : 144 ) - 8 );
                    CHECK( area.portions <= area.limit );
                }
            }
        }
    }
    SECTION( "high stocking density cannot strip a natural field" ) {
        const auto tile = project_to<coords::omt>( pos );
        const auto old = overmap_buffer.ter( tile );
        on_out_of_scope restore_tile( [&]() {
            overmap_buffer.ter_set( tile, old );
        } );
        overmap_buffer.ter_set( tile, oter_str_id( "field" ).id() );
        sm.set_all_ter( grass.id() );
        for( int i = 0; i < 6; ++i ) {
            place( "mon_wild_rabbit", i );
        }
        advance( 30_days );
        const auto after_month = animal_habitat::inspect( pos );
        REQUIRE( after_month.meals > 0 );
        CHECK( after_month.portions < after_month.limit );
        CHECK( after_month.recovering <= 8 );
        advance( 335_days );
        int short_grass = 0;
        for( int y = 0; y < SEEY; ++y ) {
            for( int x = 0; x < SEEX; ++x ) {
                short_grass += sm.get_ter( point_sm_ms( x, y ) ) == grazed ? 1 : 0;
            }
        }
        int alive = 0;
        for( const auto &entry : om.monster_map ) {
            alive += entry.second.is_dead() ? 0 : 1;
        }
        CAPTURE( alive, short_grass );
        CHECK( short_grass <= 8 );
        CHECK( alive < 6 );
        CHECK( alive > 0 );
    }
    SECTION( "a wild grazer can overwinter in an open field for twenty years" ) {
        const auto tile = project_to<coords::omt>( pos );
        const auto old = overmap_buffer.ter( tile );
        on_out_of_scope restore_tile( [&]() {
            overmap_buffer.ter_set( tile, old );
        } );
        overmap_buffer.ter_set( tile, oter_str_id( "field" ).id() );
        sm.set_all_ter( grass.id() );
        monster &wild = place( "mon_wild_rabbit", 0 );
        wild.set_value( "__eco_life", 100000 );
        advance( 7300_days );
        REQUIRE_FALSE( wild.is_dead() );
        CHECK( animal_needs::natural_meals( wild ) == 14600 );
        const auto area = animal_habitat::inspect( pos );
        CHECK( area.meals == 14600 );
        CHECK( area.recovering <= 4 );
        CHECK( area.restored > 0 );
        CHECK( area.portions > 0 );
    }
    SECTION( "a lifetime is not reset at handoff or by saving" ) {
        monster &adult = place( "mon_deer", 0 );
        adult.set_value( "__eco_life", 2 );
        advance( 6_hours );
        REQUIRE_FALSE( adult.is_dead() );
        std::stringstream serialized;
        JsonOut out( serialized );
        adult.serialize( out );
        monster loaded;
        const JsonValue data = json_loader::from_string( serialized.str() );
        loaded.deserialize( data.get_object() );
        animal_needs::arrive( loaded );
        calendar::turn += 6_hours - 1_seconds;
        animal_needs::local_turn( loaded );
        CHECK_FALSE( loaded.is_dead() );
        calendar::turn += 1_seconds;
        animal_needs::local_turn( loaded );
        CHECK( loaded.is_dead() );
        CHECK( offscreen::death_time( loaded ) == began + 12_hours );
        animal_needs::local_turn( loaded );
        CHECK( offscreen::death_time( loaded ) == began + 12_hours );
    }
    SECTION( "a pet is exempt from the wildlife clock" ) {
        monster &animal = place( "mon_wolf", 0 );
        animal.set_value( "__eco_life", 1 );
        animal.friendly = -1;
        advance( 6_hours );
        CHECK_FALSE( animal.is_dead() );
        animal.friendly = 0;
        advance( 6_hours );
        CHECK( animal.is_dead() );
        CHECK( offscreen::death_time( animal ) == began + 12_hours );
    }
    SECTION( "old age precedes a pending birth and only fires once" ) {
        monster &animal = place( "mon_wild_rabbit", 0 );
        animal.set_value( "__eco_life", 1 );
        animal.set_value( "__eco_due", to_turn<int>( began ) );
        advance( 12_hours );
        CHECK( animal.is_dead() );
        CHECK_FALSE( animal.maybe_get_value( "__eco_due" ) );
        CHECK( offscreen::death_time( animal ) == began + 6_hours );
        advance( 1_days );
        CHECK( offscreen::death_time( animal ) == began + 6_hours );
        CHECK( om.monster_map.size() == 1 );
    }
    SECTION( "descendants keep their own identity and generation at maturity" ) {
        const auto tile = project_to<coords::omt>( pos );
        const auto old = overmap_buffer.ter( tile );
        on_out_of_scope restore_tile( [&]() {
            overmap_buffer.ter_set( tile, old );
        } );
        overmap_buffer.ter_set( tile, oter_str_id( "field" ).id() );
        sm.set_all_ter( grass.id() );
        monster &a = place( "mon_wild_rabbit", 0 );
        monster &b = place( "mon_wild_rabbit", 3 );
        a.set_value( "__eco_generation", 1 );
        b.set_value( "__eco_generation", 1 );
        SECTION( "a closed barrier prevents a pairing" ) {
            for( int y = 0; y < SEEY; ++y ) {
                sm.set_ter( point_sm_ms( 5, y ), solid.id() );
            }
            advance( 28_days );
            CHECK( om.monster_map.size() == 2 );
        }
        SECTION( "one successful pairing creates a single generation two animal" ) {
            advance( 28_days );
            REQUIRE( om.monster_map.size() == 3 );
            for( auto &entry : om.monster_map ) {
                monster &child = entry.second;
                if( &child == &a || &child == &b ) {
                    continue;
                }
                const std::string id = offscreen::identity( child );
                REQUIRE( animal_needs::juvenile( child ) );
                CHECK( id != offscreen::identity( a ) );
                CHECK( id != offscreen::identity( b ) );
                REQUIRE( child.maybe_get_value( "__eco_parent" ) );
                advance( 23_days );
                CHECK_FALSE( animal_needs::juvenile( child ) );
                CHECK( id == offscreen::identity( child ) );
                REQUIRE( child.maybe_get_value( "__eco_generation" ) );
                CHECK( child.maybe_get_value( "__eco_generation" )->dbl() == 2 );
                break;
            }
        }
    }
    SECTION( "typed animals only and no simulation when disabled" ) {
        monster &rabbit = place( "mon_rabbit", 0 );
        CHECK( inspect( rabbit ).kind == diet::herbivore );
        CHECK( inspect( monster( zombie ) ).kind == diet::none );
        override_option disabled( "OFFSCREEN_ANIMAL_NEEDS", "false" );
        CHECK_FALSE( animal_needs::managed( rabbit ) );
        advance( 30_days );
        CHECK_FALSE( rabbit.is_dead() );
    }
    SECTION( "local and distant time share one remainder across a save" ) {
        monster local( mtype_id( "mon_rabbit" ) );
        local.spawn( start );
        animal_needs::arrive( local );
        calendar::turn += 6_hours - 1_seconds;
        local.on_unload();
        overmap_buffer.despawn_monster( local );
        monster &animal = om.monster_map.begin()->second;
        CHECK( inspect( animal ).fullness == 100 );
        advance( 1_seconds );
        REQUIRE( inspect( animal ).fullness == 75 );
        advance( 6_hours );
        CHECK( inspect( animal ).fullness == 50 );
        std::stringstream serialized;
        JsonOut out( serialized );
        animal.serialize( out );
        monster loaded;
        const JsonValue value = json_loader::from_string( serialized.str() );
        loaded.deserialize( value.get_object() );
        animal_needs::arrive( loaded );
        animal_needs::local_turn( loaded );
        CHECK( inspect( loaded ).fullness == 50 );
        calendar::turn += 6_hours;
        animal_needs::local_turn( loaded );
        CHECK( inspect( loaded ).fullness == 25 );
        animal_needs::fed( loaded, calendar::turn );
        CHECK( inspect( loaded ).fullness == 75 );
    }
    SECTION( "move to one real patch and stop when eaten" ) {
        monster &rabbit = place( "mon_rabbit", 0 );
        sm.set_ter( pen + point( 3, 0 ), grass.id() );
        advance( 12_hours );
        CHECK( rabbit.pos_abs() == start + point::east );
        CHECK( inspect( rabbit ).fullness == 50 );
        advance( 20_minutes - 1_seconds );
        CHECK( sm.get_ter( pen + point( 3, 0 ) ) == grass );
        advance( 1_seconds );
        REQUIRE( sm.get_ter( pen + point( 3, 0 ) ) == grazed );
        CHECK( inspect( rabbit ).fullness == 100 );
        advance( 2_days );
        CHECK( inspect( rabbit ).reserve < 100 );
    }
    SECTION( "sealed rabbit cannot eat through a wall and dies at its actual deadline" ) {
        monster &rabbit = place( "mon_rabbit", 0 );
        sm.set_all_ter( solid.id() );
        sm.set_ter( pen, dirt.id() );
        sm.set_ter( pen + point( 2, 0 ), grass.id() );
        advance( 4_days - 1_seconds );
        REQUIRE_FALSE( rabbit.is_dead() );
        CHECK( inspect( rabbit ).fullness == 0 );
        advance( 7300_days );
        CHECK( rabbit.is_dead() );
        CHECK( offscreen::death_time( rabbit ) == began + 4_days );
        CHECK( sm.get_ter( pen + point( 2, 0 ) ) == grass );
    }
    SECTION( "one matching feed portion, favorite preserved" ) {
        monster &hen = place( "mon_chicken", 0 );
        REQUIRE( inspect( hen ).kind == diet::omnivore );
        auto &pile = sm.get_items( pen );
        item feed( itype_id( "kernels" ), calendar::turn, 1 );
        pile.insert( feed );
        feed.is_favorite = true;
        pile.insert( feed );
        advance( 12_hours );
        CHECK( inspect( hen ).fullness == 100 );
        REQUIRE( pile.size() == 1 );
        CHECK( pile.begin()->is_favorite );
        advance( 12_hours );
        CHECK( inspect( hen ).fullness == 50 );
        CHECK( pile.size() == 1 );
    }
    SECTION( "only a hungry wolf hunts and a kill feeds it once" ) {
        override_option combat( "OFFSCREEN_MONSTER_CONFLICT", "true" );
        monster &wolf = place( "mon_wolf", 0 );
        monster &rabbit = place( "mon_wild_rabbit", 1 );
        REQUIRE( inspect( wolf ).kind == diet::carnivore );
        CHECK_FALSE( animal_needs::hunting( wolf, rabbit ) );
        advance( 12_hours );
        REQUIRE_FALSE( rabbit.is_dead() );
        REQUIRE( animal_needs::hunting( wolf, rabbit ) );
        advance( 29_seconds );
        CHECK( rabbit.get_hp() == rabbit.get_hp_max() );
        advance( 31_seconds );
        REQUIRE( rabbit.is_dead() );
        CHECK( inspect( wolf ).fullness == 100 );
        advance( 6_hours );
        animal_needs::kill( wolf, rabbit, calendar::turn );
        CHECK( inspect( wolf ).fullness == 75 );
    }
}

TEST_CASE( "offscreen_survival", "[offscreen][overmap][survival]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    std::stringstream original;
    JsonOut state( original );
    offscreen::save( state );
    offscreen::clear();
    on_out_of_scope reset_events( [&]() {
        const JsonValue value = json_loader::from_string( original.str() );
        offscreen::load( value.get_object() );
    } );
    const tripoint_abs_sm pos = get_map().get_abs_sub() + point( MAPSIZE + 10, 0 );
    const tripoint_abs_ms origin = project_to<coords::ms>( pos );
    const tripoint_abs_ms start = origin + point( SEEX - 1, 5 );
    overmap &om = overmap_buffer.get( project_to<coords::om>( pos.xy() ) );
    restore_on_out_of_scope restore_monsters( std::move( om.monster_map ) );
    restore_on_out_of_scope restore_schedule( std::move( om.offscreen_updates ) );
    submap &sm = remote_ground( pos );
    submap &east = remote_ground( pos + point::east );
    restore_on_out_of_scope restore_sm( std::move( sm ) );
    restore_on_out_of_scope restore_east( std::move( east ) );
    sm = submap();
    east = submap();
    sm.set_all_ter( dirt.id() );
    east.set_all_ter( dirt.id() );
    auto who = make_shared_fast<npc>();
    who->normalize();
    who->setID( g->assign_npc_id(), false );
    who->spawn_at_precise( start );
    who->mission = NPC_MISSION_GUARD;
    om.insert_npc( who );
    on_out_of_scope remove_worker( [&]() {
        om.erase_npc( who->getID() );
    } );
    overmap_buffer.track_offscreen( pos );
    const auto spawn = [&]( int dx ) -> monster & {
        monster z( zombie );
        z.spawn( start + point( dx, 0 ) );
        z.anger = 100;
        z.on_unload();
        overmap_buffer.despawn_monster( z );
        return om.monster_map.begin()->second;
    };
    const auto advance = [&]( time_duration elapsed ) {
        calendar::turn += elapsed;
        overmap_buffer.resume_submap( pos, sm );
        overmap_buffer.track_offscreen( pos );
    };
    item gun( itype_id( "glock_19" ) );
    gun.ammo_set( itype_id( "9mm" ), 2 );
    REQUIRE( gun.ammo_remaining() == 2 );
    who->set_wielded_item( gun );
    SECTION( "idle camp guards draw real rations only when enabled" ) {
        override_option needs( "NO_NPC_FOOD", "false" );
        override_option life( "OFFSCREEN_SURVIVAL", "true" );
        override_option meals( "OFFSCREEN_CAMP_RATIONS", "false" );
        const auto location = who->pos_abs_omt();
        REQUIRE_FALSE( overmap_buffer.find_camp( location.xy() ) );
        basecamp camp( "Test", location );
        who->set_fac( faction_id( "free_merchants" ) );
        who->assigned_camp = location;
        faction &owner = *who->get_faction();
        camp.set_owner( owner.id );
        overmap_buffer.add_camp( camp );
        on_out_of_scope remove_base( [&]() {
            overmap_buffer.remove_camp( camp );
        } );
        restore_on_out_of_scope food( std::move( owner.debug_food_supply() ) );
        restore_on_out_of_scope consume( owner.consumes_food );
        owner.consumes_food = true;
        owner.empty_food_supply();
        nutrients stock;
        stock.calories = 1100000;
        owner.add_to_food_supply( { { calendar::turn_zero, stock } } );
        who->set_hunger( 0 );
        advance( 1_days );
        REQUIRE( owner.food_supply().kcal() == 1100 );
        override_option enable( "OFFSCREEN_CAMP_RATIONS", "true" );
        const int cost = std::clamp( who->get_bmr() / 3, 400, 1000 );
        advance( 8_hours - 1_seconds );
        REQUIRE( owner.food_supply().kcal() == 1100 );
        advance( 1_seconds );
        REQUIRE( owner.food_supply().kcal() == 1100 - cost );
        SECTION( "unassigned or travelling guards cannot draw rations" ) {
            who->assigned_camp.reset();
            advance( 8_hours );
            who->assigned_camp = location;
            who->mission = NPC_MISSION_TRAVELLING;
            advance( 8_hours );
            CHECK( owner.food_supply().kcal() == 1100 - cost );
        }
        SECTION( "stock cannot be overdrawn" ) {
            advance( 1_days );
            CHECK( owner.food_supply().kcal() == 0 );
        }
    }
    SECTION( "settlement uses its residents and physical inventory" ) {
        override_option enabled_homes( "OFFSCREEN_SETTLEMENTS", "true" );
        override_option no_needs( "NO_NPC_FOOD", "true" );
        override_option settle_indoors( "OFFSCREEN_MIGRATION", "true" );
        override_option no_gather( "OFFSCREEN_SCAVENGE", "false" );
        who->mission = NPC_MISSION_NULL;
        who->set_fac( faction_id( "no_faction" ) );
        auto other = make_shared_fast<npc>();
        other->normalize();
        other->setID( g->assign_npc_id(), false );
        other->spawn_at_precise( start + point::west );
        other->mission = NPC_MISSION_NULL;
        other->set_fac( faction_id( "no_faction" ) );
        om.insert_npc( other );
        on_out_of_scope remove( [&]() {
            om.erase_npc( other->getID() );
        } );
        const point_sm_ms room( SEEX - 1, 5 );
        const auto window = room + point::north;
        const ter_str_id empty( "t_window_empty" );
        const ter_str_id boarded( "t_window_boarded_noglass" );
        sm.set_ter( room, floor_wood.id() );
        sm.set_ter( room + point::west, floor_wood.id() );
        sm.set_ter( window, empty.id() );
        auto &pile = sm.get_items( room );
        const itype_id nail( "nail" );
        const itype_id tablet( "pur_tablets" );
        const itype_id clean( "water_clean" );
        REQUIRE( other->wear_item( item( itype_id( "backpack" ) ), false ) );
        item raw( itype_id( "water" ), calendar::turn, 2 );
        REQUIRE( other->try_add( raw.in_its_container(), nullptr, nullptr, false ) );
        REQUIRE( other->try_add( item( tablet, calendar::turn, 1 ), nullptr, nullptr, false ) );
        for( int i = 0; i < 6; ++i ) {
            item it( itype_id( i < 4 ? "2x4" : i == 4 ? "hammer" : "nail" ),
                     calendar::turn, i == 5 ? 11 : 1 );
            offscreen::history::mark_food( it, start, i );
            pile.insert( it );
        }
        const auto snapshot = [&]() {
            std::stringstream stream;
            JsonOut out( stream );
            offscreen::save( out );
            return json_loader::from_string( stream.str() );
        };
        const auto homes = []( const JsonValue &state ) {
            JsonObject root = state.get_object();
            root.allow_omitted_members();
            return root.get_array( "settlements" );
        };
        const auto household = [&]( const JsonValue &state ) {
            const JsonArray rows = homes( state );
            REQUIRE( rows.size() == 1 );
            JsonObject home = rows.get_object( 0 );
            home.allow_omitted_members();
            return home;
        };
        const auto check_finished = [&]() {
            CHECK( sm.get_ter( window ) == boarded );
            CHECK( pile.size() == 2 );
            for( const item &it : pile ) {
                CHECK( ( it.typeId() == nail ? it.charges == 3 : it.typeId() == itype_id( "hammer" ) ) );
            }
            CHECK_FALSE( other->has_item_with( [&]( const item &it ) {
                return it.typeId() == tablet;
            } ) );
            CHECK( other->has_item_with( [&]( const item &it ) {
                return it.typeId() == clean && it.charges == 2;
            } ) );
        };
        SECTION( "disabled and solo residents do not build" ) {
            {
                override_option disable( "OFFSCREEN_SETTLEMENTS", "false" );
                advance( 1_days );
            }
            other->mission = NPC_MISSION_GUARD;
            advance( 365_days );
            CHECK( homes( snapshot() ).empty() );
            CHECK( pile.size() == 6 );
        }
        SECTION( "a protected board prevents even partial material consumption" ) {
            for( item &it : pile ) {
                if( it.typeId() == itype_id( "2x4" ) ) {
                    it.is_favorite = true;
                    break;
                }
            }
            advance( 30_days );
            CHECK( sm.get_ter( window ) == empty );
            CHECK( pile.size() == 6 );
        }
        SECTION( "a real enemy interrupts work" ) {
            advance( 32_hours - 1_seconds );
            spawn( -2 );
            advance( 1_seconds );
            REQUIRE( sm.get_ter( window ) == empty );
            CHECK( household( snapshot() ).get_bool( "attacked" ) );
        }
        SECTION( "save and reload at both deadlines and revisit twenty years later" ) {
            advance( 1_days - 1_seconds );
            const auto before = snapshot();
            REQUIRE_FALSE( household( before ).get_bool( "established" ) );
            offscreen::load( before.get_object() );
            advance( 1_seconds );
            REQUIRE( household( snapshot() ).get_bool( "established" ) );
            advance( 8_hours - 1_seconds );
            REQUIRE( sm.get_ter( window ) == empty );
            const auto pending = snapshot();
            offscreen::load( pending.get_object() );
            advance( 1_seconds );
            check_finished();
            advance( 7300_days );
            check_finished();
            other->mission = NPC_MISSION_GUARD;
            advance( 1_seconds );
            CHECK( household( snapshot() ).get_array( "members" ).size() == 1 );
            who->mission = NPC_MISSION_GUARD;
            advance( 1_seconds );
            CHECK( homes( snapshot() ).empty() );
        }
    }
    SECTION( "hostile survivors use real ammunition across the edge" ) {
        override_option conflict( "OFFSCREEN_NPC_CONFLICT", "true" );
        auto rival = make_shared_fast<npc>();
        rival->normalize();
        rival->setID( g->assign_npc_id(), false );
        rival->spawn_at_precise( start + point( 3, 0 ) );
        rival->mission = NPC_MISSION_GUARD;
        rival->set_wielded_item( gun );
        who->set_fac( faction_id( "free_merchants" ) );
        rival->set_fac( faction_id( "hells_raiders" ) );
        om.insert_npc( rival );
        on_out_of_scope remove( [&]() {
            om.erase_npc( rival->getID() );
        } );
        overmap_buffer.track_offscreen( pos + point::east );
        advance( 29_seconds );
        REQUIRE( who->get_wielded_item()->ammo_remaining() == 2 );
        SECTION( "real opponents" ) {
            advance( 1_seconds );
            CHECK( who->get_wielded_item()->ammo_remaining() == 1 );
            CHECK( rival->get_wielded_item()->ammo_remaining() == 1 );
        }
        SECTION( "a friendly faction is not attacked" ) {
            rival->set_fac( faction_id( "free_merchants" ) );
            advance( 1_minutes );
            CHECK( who->get_wielded_item()->ammo_remaining() == 2 );
            CHECK( rival->get_wielded_item()->ammo_remaining() == 2 );
        }
        SECTION( "a new obstacle interrupts the exchange" ) {
            east.set_ter( point_sm_ms( 0, 5 ), solid.id() );
            advance( 1_minutes );
            CHECK( who->get_wielded_item()->ammo_remaining() == 2 );
            CHECK( rival->get_wielded_item()->ammo_remaining() == 2 );
        }
        SECTION( "protected NPC" ) {
            rival->set_unique_id( "offscreen_unique_test" );
            advance( 1_minutes );
            CHECK( who->get_wielded_item()->ammo_remaining() == 2 );
            CHECK( rival->get_wielded_item()->ammo_remaining() == 2 );
        }
        SECTION( "disabled" ) {
            override_option off( "OFFSCREEN_NPC_CONFLICT", "false" );
            advance( 1_minutes );
            CHECK( who->get_wielded_item()->ammo_remaining() == 2 );
            CHECK( rival->get_wielded_item()->ammo_remaining() == 2 );
        }
    }
    SECTION( "an idle survivor moves and collects actual stock once" ) {
        override_option homes( "OFFSCREEN_MIGRATION", "true" );
        override_option food( "OFFSCREEN_SCAVENGE", "true" );
        who->mission = NPC_MISSION_NULL;
        who->set_wielded_item( item() );
        const point_sm_ms door( 0, 5 );
        const point_sm_ms room( 1, 5 );
        const auto goal = start + point( 2, 0 );
        east.set_all_ter( solid.id() );
        east.set_ter( door, ter_str_id( "t_door_c" ).id() );
        east.set_ter( room, floor_wood.id() );
        auto &pile = east.get_items( room );
        item apple( itype_id( "apple" ) );
        offscreen::history::mark_food( apple, goal, 0 );
        REQUIRE( offscreen::history::original_food( apple, goal ) );
        REQUIRE_FALSE( offscreen::history::original_food( apple, start ) );
        pile.insert( apple );
        item unmarked( itype_id( "apple" ) );
        pile.insert( unmarked );
        item mission( apple );
        mission.mission_id = 42;
        pile.insert( mission );
        const auto has_food = []( const npc &person ) {
            return person.has_item_with( []( const item &it ) {
                return it.has_var( "__offscreen_transfer" );
            } );
        };
        const auto reload = []() {
            std::ostringstream data;
            JsonOut out( data );
            offscreen::save( out );
            offscreen::load( json_loader::from_string( data.str() ).get_object() );
        };
        SECTION( "a picked up item loses provenance" ) {
            apple.on_pickup( get_avatar() );
            CHECK_FALSE( offscreen::history::original_food( apple, goal ) );
        }
        SECTION( "migration disabled" ) {
            override_option off( "OFFSCREEN_MIGRATION", "false" );
            advance( 1_hours );
            CHECK( who->pos_abs() != goal );
            CHECK( pile.size() == 3 );
        }
        SECTION( "no storage" ) {
            advance( 1_hours );
            CHECK( who->pos_abs() == goal );
            CHECK( pile.size() == 3 );
            CHECK_FALSE( has_food( *who ) );
        }
        SECTION( "late obstruction" ) {
            advance( 30_minutes );
            east.set_ter( door, solid.id() );
            advance( 5_seconds );
            CHECK( who->pos_abs() == start );
            CHECK( pile.size() == 3 );
        }
        SECTION( "stock disabled" ) {
            override_option off( "OFFSCREEN_SCAVENGE", "false" );
            REQUIRE( who->wear_item( item( itype_id( "backpack" ) ), false ) );
            advance( 1_hours );
            CHECK( who->pos_abs() == goal );
            CHECK( pile.size() == 3 );
        }
        SECTION( "deadlines, handoff and next day" ) {
            override_option no_needs( "NO_NPC_FOOD", "true" );
            REQUIRE( who->wear_item( item( itype_id( "backpack" ) ), false ) );
            advance( 1799_seconds );
            REQUIRE( who->pos_abs() == start );
            reload();
            advance( 1_seconds );
            CHECK( who->pos_abs() == start );
            advance( 5_seconds );
            REQUIRE( who->pos_abs() == start + point::east );
            CHECK( east.get_ter( door ) == ter_str_id( "t_door_o" ).id() );
            reload();
            const auto update = [&]( time_duration elapsed ) {
                calendar::turn += elapsed;
                overmap_buffer.resume_submap( pos + point::east, east );
                overmap_buffer.track_offscreen( pos + point::east );
            };
            update( 604_seconds );
            REQUIRE( who->pos_abs() == goal );
            CHECK( pile.size() == 3 );
            reload();
            update( 1_seconds );
            REQUIRE( pile.size() == 2 );
            CHECK( has_food( *who ) );
            update( 1_days );
            CHECK( pile.size() == 2 );
            CHECK( who->pos_abs() == goal );
            CHECK( overmap_buffer.find_npc( who->getID() ).get() == who.get() );
            std::stringstream data;
            om.serialize( data );
            auto restored = std::make_unique<overmap>( om.pos() );
            restored->unserialize( data );
            const auto person = restored->find_npc( who->getID() );
            REQUIRE( person );
            CHECK( person->pos_abs() == goal );
            CHECK( has_food( *person ) );
        }
    }
    SECTION( "independent survivor physiology" ) {
        override_option simulation( "OFFSCREEN_SURVIVAL", "true" );
        override_option no_travel( "OFFSCREEN_MIGRATION", "false" );
        override_option no_gather( "OFFSCREEN_SCAVENGE", "false" );
        override_option needs( "NO_NPC_FOOD", "false" );
        who->mission = NPC_MISSION_NULL;
        who->set_fac( faction_id( "no_faction" ) );
        who->set_thirst( 0 );
        who->set_hunger( 0 );
        who->set_sleepiness( 0 );
        const int healthy = who->get_part_hp_max( body_part_torso );
        who->set_part_hp_cur( body_part_torso, healthy - 10 );
        const time_point began = calendar::turn;
        const int kcal = who->get_stored_kcal();
        REQUIRE( who->needs_food() );
        SECTION( "sustained searches use real inventory" ) {
            override_option travel( "OFFSCREEN_MIGRATION", "true" );
            override_option gather( "OFFSCREEN_SCAVENGE", "true" );
            override_option resupply( "OFFSCREEN_RESUPPLY", "true" );
            REQUIRE( who->wear_item( item( itype_id( "backpack" ) ), false ) );
            const point_sm_ms room( SEEX - 1, 5 );
            sm.set_ter( room, floor_wood.id() );
            auto &pile = sm.get_items( room );
            const itype_id clean( "water_clean" );
            const ter_str_id dispenser( "t_water_dispenser" );
            const auto resume = [&]( time_duration elapsed ) {
                const auto here = who->pos_abs_sm();
                calendar::turn += elapsed;
                overmap_buffer.resume_submap( here, here == pos ? sm : east );
                overmap_buffer.track_offscreen( who->pos_abs_sm() );
            };
            SECTION( "two food transfers with separate identities, no player goods" ) {
                for( int i = 0; i < 4; ++i ) {
                    item apple( itype_id( "apple" ) );
                    if( i != 3 ) {
                        offscreen::history::mark_food( apple, start, i );
                    }
                    apple.is_favorite = i == 2;
                    pile.insert( apple );
                }
                resume( 1_hours );
                REQUIRE( pile.size() == 3 );
                resume( 15_hours );
                REQUIRE( pile.size() == 3 );
                resume( 20_minutes );
                CHECK( pile.size() == 2 );
                resume( 24_hours );
                CHECK( pile.size() == 2 );
                CHECK( who->get_value( "__offscreen_collected" ).str() == start.to_string() + "/1" );
            }
            SECTION( "only an intact marked bottle is carried" ) {
                item water( clean, calendar::turn, 2 );
                item bottle = water.in_its_container();
                offscreen::history::mark_food( bottle, start, 0 );
                REQUIRE( offscreen::history::original_supply( bottle, start, true ) );
                CHECK_FALSE( offscreen::history::original_supply( bottle, start + point::north, true ) );
                pile.insert( bottle );
                bottle.on_pickup( get_avatar() );
                pile.insert( bottle );
                item dirty( itype_id( "water" ), calendar::turn, 2 );
                offscreen::history::mark_food( dirty, start, 2 );
                pile.insert( dirty );
                resume( 8_hours + 10_minutes );
                CHECK( pile.size() == 2 );
                CHECK( who->has_item_with( [&]( const item &it ) {
                    return it.typeId() == clean && it.charges == 2;
                } ) );
                resume( 8_hours );
                CHECK( who->get_thirst() == 60 );
                CHECK( pile.size() == 2 );
            }
            SECTION( "adjacent dispenser cannot refill itself" ) {
                const point_sm_ms pt( SEEX - 2, 5 );
                sm.set_ter( pt, dispenser.id() );
                item water( clean, calendar::turn, 3 );
                offscreen::history::mark_food( water, start + point::west, 1 );
                auto &stock = sm.get_items( pt );
                stock.insert( water );
                resume( 8_hours + 599_seconds );
                REQUIRE( stock.begin()->charges == 3 );
                resume( 1_seconds );
                REQUIRE( stock.begin()->charges == 2 );
                CHECK( who->get_thirst() == 30 );
                resume( 8_hours );
                CHECK( stock.empty() );
                CHECK( who->get_thirst() == 10 );
                resume( 8_hours );
                CHECK( who->get_thirst() == 90 );
            }
            SECTION( "disabled resupply preserves inventory" ) {
                override_option off( "OFFSCREEN_RESUPPLY", "false" );
                item bottle = item( clean, calendar::turn, 2 ).in_its_container();
                offscreen::history::mark_food( bottle, start, 0 );
                pile.insert( bottle );
                resume( 2_days );
                CHECK( pile.size() == 1 );
                CHECK( who->get_thirst() == 480 );
            }
            SECTION( "expand after two failures and resume an interrupted crossing" ) {
                const point_sm_ms pt( 10, 5 );
                const auto goal = start + point( 11, 0 );
                east.set_ter( pt, dispenser.id() );
                item water( clean, calendar::turn, 8 );
                offscreen::history::mark_food( water, goal, 0 );
                auto &stock = east.get_items( pt );
                stock.insert( water );
                resume( 1_days + 10_minutes );
                CHECK( who->pos_abs() == start );
                const auto state = [&]() {
                    const auto &actions = offscreen::progress( who->pos_abs_sm(), calendar::turn ).actions;
                    return actions.at( "n" + std::to_string( who->getID().get_value() ) );
                };
                REQUIRE( state().kind == offscreen::tactic::trek );
                REQUIRE( state().route == std::string( 10, '1' ) );
                resume( time_duration::from_turns( state().duration ) );
                REQUIRE( who->pos_abs() == start + point::east );
                const int step = state().duration;
                resume( 1_seconds );
                std::ostringstream saved;
                JsonOut out( saved );
                offscreen::save( out );
                offscreen::load( json_loader::from_string( saved.str() ).get_object() );
                REQUIRE( state().route.size() == 9 );
                CHECK( state().seconds == 1 );
                CHECK( state().water );
                SECTION( "obstruction after saving" ) {
                    east.set_ter( point_sm_ms( 1, 5 ), solid.id() );
                    resume( time_duration::from_turns( step ) );
                    CHECK( who->pos_abs() == start + point::east );
                    CHECK( stock.begin()->charges == 8 );
                }
                SECTION( "unavailable source after saving" ) {
                    stock.begin()->is_favorite = true;
                    resume( time_duration::from_turns( step ) );
                    CHECK( who->pos_abs() == start + point::east );
                    CHECK( stock.begin()->charges == 8 );
                }
                SECTION( "move again when the first source runs dry" ) {
                    stock.begin()->charges = 1;
                    resume( time_duration::from_turns( step * 9 - 1 ) + 10_minutes );
                    REQUIRE( stock.empty() );
                    REQUIRE( who->pos_abs() == goal + point::west );
                    const point_sm_ms second( 3, 5 );
                    east.set_ter( second, dispenser.id() );
                    item more( clean, calendar::turn, 6 );
                    offscreen::history::mark_food( more, start + point( 4, 0 ), 0 );
                    auto &reserve = east.get_items( second );
                    reserve.insert( more );
                    resume( 9_hours );
                    REQUIRE( who->pos_abs() == start + point( 5, 0 ) );
                    CHECK( reserve.begin()->charges == 4 );
                    CHECK( who->get_thirst() == 170 );
                    CHECK( overmap_buffer.find_npc( who->getID() ).get() == who.get() );
                }
                SECTION( "arrive and collect only once" ) {
                    resume( time_duration::from_turns( step * 9 - 1 ) );
                    CHECK( who->pos_abs() == goal + point::west );
                    CHECK( stock.begin()->charges == 8 );
                    resume( 10_minutes );
                    CHECK( stock.begin()->charges == 6 );
                    CHECK( who->get_thirst() == 140 );
                    CHECK( overmap_buffer.find_npc( who->getID() ).get() == who.get() );
                    resume( 7300_days );
                    CHECK( stock.empty() );
                    CHECK( who->marked_for_death );
                    CHECK( offscreen::death_time( *who ) == began + 160_hours );
                }
            }
        }
        SECTION( "partial intervals survive overmap serialization" ) {
            advance( 8_hours - 1_seconds );
            CHECK( who->get_thirst() == 0 );
            CHECK( who->get_stored_kcal() == kcal );
            std::stringstream data;
            om.serialize( data );
            auto restored = std::make_unique<overmap>( om.pos() );
            restored->unserialize( data );
            const auto person = restored->find_npc( who->getID() );
            REQUIRE( person );
            CHECK( offscreen::life_deadline( *person ) == 1 );
            advance( 1_seconds );
            CHECK( who->get_thirst() == 80 );
            CHECK( who->get_hunger() == 60 );
            CHECK( who->get_sleepiness() == 96 );
            CHECK( who->get_stored_kcal() < kcal );
            advance( 16_hours );
            CHECK( who->get_sleepiness() == 0 );
            CHECK( who->get_thirst() == 240 );
            CHECK( who->get_part_hp_cur( body_part_torso ) == healthy - 9 );
            CHECK( offscreen::body_through( *who ) == calendar::turn );
        }
        SECTION( "only real supplies can be consumed" ) {
            REQUIRE( who->wear_item( item( itype_id( "backpack" ) ), false ) );
            item apple( itype_id( "apple" ) );
            item saved( apple );
            saved.is_favorite = true;
            REQUIRE( who->try_add( saved, nullptr, nullptr, false ) );
            REQUIRE( who->try_add( apple, nullptr, nullptr, false ) );
            item water( itype_id( "water_clean" ), calendar::turn, 2 );
            REQUIRE( who->try_add( water.in_its_container(), nullptr, nullptr, false ) );
            advance( 8_hours );
            CHECK( who->get_thirst() <= 30 );
            CHECK( who->get_hunger() < 60 );
            CHECK( who->has_item_with( []( const item &it ) {
                return it.is_favorite && it.typeId() == itype_id( "apple" );
            } ) );
            advance( 16_hours );
            CHECK_FALSE( who->has_item_with( []( const item &it ) {
                return it.typeId() == itype_id( "water_clean" );
            } ) );
            CHECK( who->get_thirst() >= 100 );
        }
        SECTION( "dehydration uses the same deadline even after twenty years" ) {
            advance( 4_days );
            CHECK_FALSE( who->marked_for_death );
            CHECK( who->get_part_hp_cur( body_part_torso ) < healthy - 10 );
            advance( 7296_days );
            REQUIRE( who->marked_for_death );
            CHECK( offscreen::death_time( *who ) == began + 5_days );
        }
        SECTION( "depleted energy can be lethal before thirst" ) {
            who->set_stored_kcal( 300 );
            advance( 8_hours );
            CHECK( who->marked_for_death );
        }
        SECTION( "no NPC food still permits rest and healing" ) {
            override_option exempt( "NO_NPC_FOOD", "true" );
            advance( 7300_days );
            CHECK_FALSE( who->marked_for_death );
            CHECK( who->get_part_hp_cur( body_part_torso ) == healthy );
            CHECK( who->get_thirst() == 0 );
            CHECK( who->get_stored_kcal() == kcal );
        }
        SECTION( "assigned guard is protected" ) {
            who->mission = NPC_MISSION_GUARD;
            advance( 365_days );
            CHECK( who->get_stored_kcal() == kcal );
            CHECK_FALSE( who->marked_for_death );
        }
        SECTION( "disabled world option" ) {
            override_option disable( "OFFSCREEN_SURVIVAL", "false" );
            advance( 365_days );
            CHECK_FALSE( who->marked_for_death );
            CHECK( who->get_thirst() == 0 );
            CHECK( who->get_stored_kcal() == kcal );
        }
    }
    SECTION( "gunfire alerts an existing listener only after a shot" ) {
        override_option noise( "OFFSCREEN_GUNFIRE", "true" );
        spawn( -1 );
        spawn( 9 );
        const auto found = std::find_if( om.monster_map.begin(), om.monster_map.end(),
        [&]( const auto &pair ) {
            return pair.second.pos_abs() == start + point( 9, 0 );
        } );
        REQUIRE( found != om.monster_map.end() );
        auto &listener = found->second;
        const auto initial = listener.pos_abs();
        const auto id = offscreen::identity( listener );
        const auto dest = listener.pos_abs_sm();
        const auto actions = [&]() -> auto & {
            return offscreen::progress( dest, calendar::turn ).actions;
        };
        advance( 29_seconds );
        REQUIRE( listener.pos_abs() == initial );
        CHECK_FALSE( actions().count( id ) );
        SECTION( "late obstruction cancels a route already in progress" ) {
            advance( 1_seconds );
            REQUIRE( actions().count( id ) );
            for( int y = 0; y < SEEY; ++y ) {
                east.set_ter( point_sm_ms( 6, y ), solid.id() );
            }
            advance( 20_seconds );
            CHECK( listener.pos_abs() == initial );
            CHECK_FALSE( actions().count( id ) );
        }
        SECTION( "a listener continues when the first shot spent the last round" ) {
            who->get_wielded_item()->ammo_set( itype_id( "9mm" ), 1 );
            advance( 1_seconds );
            REQUIRE( who->get_wielded_item()->ammo_remaining() == 0 );
            REQUIRE( actions().count( id ) );
            advance( time_duration::from_turns( actions().at( id ).duration ) );
            CHECK( listener.pos_abs() == initial + point::west );
        }
        SECTION( "a closed wall prevents dispatch" ) {
            for( int y = 0; y < SEEY; ++y ) {
                east.set_ter( point_sm_ms( 6, y ), solid.id() );
            }
            advance( 1_seconds );
            CHECK_FALSE( actions().count( id ) );
        }
        SECTION( "disabled sound does not cancel real combat" ) {
            override_option quiet( "OFFSCREEN_GUNFIRE", "false" );
            advance( 1_seconds );
            CHECK( who->get_wielded_item()->ammo_remaining() == 1 );
            CHECK_FALSE( actions().count( id ) );
        }
        SECTION( "progress survives serialization and only contact starts a new attack" ) {
            advance( 1_seconds );
            REQUIRE( actions().count( id ) );
            CHECK( actions().at( id ).kind == offscreen::tactic::investigate );
            REQUIRE( listener.pos_abs() == initial );
            const int seconds = actions().at( id ).duration;
            advance( time_duration::from_turns( seconds - 1 ) );
            REQUIRE( listener.pos_abs() == initial );
            std::ostringstream data;
            JsonOut writer( data );
            offscreen::save( writer );
            offscreen::load( json_loader::from_string( data.str() ).get_object() );
            REQUIRE( actions().at( id ).seconds == seconds - 1 );
            advance( 1_seconds );
            CHECK( listener.pos_abs() == initial + point::west );
            advance( time_duration::from_turns( 2 * seconds + 1 ) );
            CHECK( listener.pos_abs() == initial + point( -3, 0 ) );
            REQUIRE( actions().count( id ) );
            CHECK( actions().at( id ).kind == offscreen::tactic::pursue );
            CHECK( who->get_part_hp_cur( body_part_torso ) > 0 );
            CHECK( om.monster_map.size() == 2 );
        }
    }
    SECTION( "a fresh shot redirects a real wandering group without adding monsters" ) {
        override_option wandering( "WANDER_SPAWNS", "true" );
        override_option sound( "OFFSCREEN_HORDE_SOUND", "true" );
        const auto location = pos + point( 2, 0 );
        mongroup group( mongroup_id( "GROUP_ZOMBIE" ), location, 0 );
        group.horde = true;
        group.monsters.emplace_back( zombie );
        om.debug_force_add_group( group );
        spawn( -1 );
        advance( 29_seconds );
        const auto groups = overmap_buffer.groups_at( location );
        REQUIRE_FALSE( groups.empty() );
        auto *horde = groups.back();
        on_out_of_scope cleanup( [&]() {
            horde->clear();
        } );
        REQUIRE( horde->target == location.xy() );
        SECTION( "recent shot" ) {
            advance( 1_seconds );
            CHECK( horde->target == pos.xy() );
            CHECK( horde->interest > 0 );
        }
        SECTION( "disabled group signal" ) {
            override_option disabled( "OFFSCREEN_HORDE_SOUND", "false" );
            advance( 1_seconds );
            CHECK( horde->target == location.xy() );
        }
        SECTION( "do not wake a current group with yesterday's sound" ) {
            advance( 1_days );
            CHECK( horde->target == location.xy() );
        }
        CHECK( horde->monsters.size() == 1 );
        CHECK( om.monster_map.size() == 1 );
    }
    SECTION( "a fire-only submap due first also wakes a neighboring resident" ) {
        override_option evacuate( "OFFSCREEN_ESCAPE", "true" );
        who->mission = NPC_MISSION_NULL;
        who->spawn_at_precise( start + point::east );
        overmap_buffer.track_offscreen( pos + point::east );
        east.set_ter( point_sm_ms( 1, 5 ), floor_wood.id() );
        REQUIRE( sm.get_field( point_sm_ms( SEEX - 1, 5 ) ).add_field( fd_fire, 1 ) );
        ++sm.field_count;
        advance( 10_seconds );
        CHECK( who->pos_abs() == start + point( 2, 0 ) );
    }
    SECTION( "a civilian escapes a nearby fire through a real ordinary door" ) {
        override_option evacuate( "OFFSCREEN_ESCAPE", "true" );
        who->mission = NPC_MISSION_NULL;
        sm.set_all_ter( solid.id() );
        east.set_all_ter( solid.id() );
        const point_sm_ms fire( SEEX - 2, 5 );
        sm.set_ter( fire, dirt.id() );
        sm.set_ter( point_sm_ms( SEEX - 1, 5 ), dirt.id() );
        REQUIRE( sm.get_field( fire ).add_field( fd_fire, 1 ) );
        ++sm.field_count;
        const point_sm_ms door( 0, 5 );
        east.set_ter( door, ter_str_id( "t_door_c" ).id() );
        east.set_ter( point_sm_ms( 1, 5 ), floor_wood.id() );
        const auto id = who->getID();
        advance( 1_seconds );
        REQUIRE( who->pos_abs() == start );
        SECTION( "opening leaves a durable trace and the same survivor" ) {
            advance( 1_days );
            CHECK( who->pos_abs() == start + point( 2, 0 ) );
            CHECK( east.get_ter( door ) == ter_str_id( "t_door_o" ).id() );
            CHECK( overmap_buffer.find_npc( id ).get() == who.get() );
            CHECK_FALSE( who->marked_for_death );
            CHECK( who->get_wielded_item()->ammo_remaining() == 2 );
        }
        SECTION( "the planned exit catches fire before the first step" ) {
            REQUIRE( east.get_field( door ).add_field( fd_fire, 1 ) );
            ++east.field_count;
            advance( 20_seconds );
            CHECK( who->pos_abs() == start );
            CHECK( east.get_ter( door ) == ter_str_id( "t_door_c" ).id() );
        }
        SECTION( "a locked entrance stays locked" ) {
            east.set_ter( door, ter_str_id( "t_door_locked" ).id() );
            advance( 20_seconds );
            CHECK( who->pos_abs() == start );
            CHECK( east.get_ter( door ) == ter_str_id( "t_door_locked" ).id() );
        }
    }
    SECTION( "cross-boundary shot waits for its deadline and consumes a real round" ) {
        monster &z = spawn( 4 );
        const int before = z.get_hp();
        advance( 29_seconds );
        CHECK( who->get_wielded_item()->ammo_remaining() == 2 );
        CHECK( z.get_hp() == before );
        advance( 1_seconds );
        CHECK( who->get_wielded_item()->ammo_remaining() == 1 );
        advance( 30_seconds );
        CHECK( who->get_wielded_item()->ammo_remaining() == 0 );
        CHECK( z.get_hp() < before );
        const int after = z.get_hp();
        advance( 1_seconds );
        CHECK( z.get_hp() == after );
    }
    SECTION( "wall built before a pending shot cancels it" ) {
        monster &z = spawn( 4 );
        advance( 29_seconds );
        east.set_ter( point_sm_ms( 0, 5 ), solid.id() );
        advance( 1_minutes );
        CHECK( who->get_wielded_item()->ammo_remaining() == 2 );
        CHECK( z.get_hp() == z.get_hp_max() );
    }
    SECTION( "disarming the shooter before the deadline cancels the shot" ) {
        monster &z = spawn( 1 );
        advance( 29_seconds );
        who->set_wielded_item( item() );
        advance( 1_seconds );
        CHECK( z.get_hp() == z.get_hp_max() );
    }
    SECTION( "a dead zombie does not regenerate and retains the date of the killing blow" ) {
        monster &z = spawn( 1 );
        z.set_hp( 1 );
        who->set_wielded_item( item() );
        const auto death = calendar::turn + 30_seconds;
        advance( 1_days );
        REQUIRE( z.is_dead() );
        CHECK( offscreen::death_time( z ) == death );
        std::stringstream save;
        om.serialize( save );
        auto restored = std::make_unique<overmap>( om.pos() );
        restored->unserialize( save );
        REQUIRE( restored->monster_map.size() == 1 );
        const monster &saved = restored->monster_map.begin()->second;
        CHECK( saved.is_dead() );
        CHECK( offscreen::death_time( saved ) == death );
    }
    SECTION( "a casualty keeps their weapon and the remaining ammunition through a save" ) {
        spawn( 1 );
        who->set_part_hp_cur( body_part_torso, 1 );
        const auto death = calendar::turn + 30_seconds;
        advance( 1_days );
        REQUIRE( who->marked_for_death );
        CHECK( offscreen::death_time( *who ) == death );
        CHECK( who->get_wielded_item()->ammo_remaining() == 1 );
        std::stringstream save;
        om.serialize( save );
        auto restored = std::make_unique<overmap>( om.pos() );
        restored->unserialize( save );
        const auto saved = restored->find_npc( who->getID() );
        REQUIRE( saved );
        CHECK( saved->marked_for_death );
        CHECK( offscreen::death_time( *saved ) == death );
        CHECK( saved->get_wielded_item()->ammo_remaining() == 1 );
    }
    SECTION( "rescue before combat cancels a fatal attack" ) {
        spawn( 1 );
        who->set_part_hp_cur( body_part_torso, 1 );
        advance( 29_seconds );
        om.monster_map.clear();
        advance( 1_minutes );
        CHECK_FALSE( who->marked_for_death );
        CHECK( who->get_part_hp_cur( body_part_torso ) == 1 );
        CHECK( who->get_wielded_item()->ammo_remaining() == 2 );
    }
    SECTION( "unarmed wounded civilian escapes across a submap using the same identity" ) {
        spawn( -1 );
        who->mission = NPC_MISSION_NULL;
        who->set_wielded_item( item() );
        who->set_part_hp_cur( body_part_torso, 1 );
        advance( 1_seconds );
        CHECK( who->pos_abs() == start );
        advance( 1_minutes );
        CHECK_FALSE( who->marked_for_death );
        CHECK( who->pos_abs().x() > start.x() );
        CHECK( overmap_buffer.find_npc( who->getID() ).get() == who.get() );
        point_abs_om region;
        tripoint_om_sm key;
        std::tie( region, key ) = project_remain<coords::om>( pos + point::east );
        CHECK( om.offscreen_updates.count( key ) == 1 );
    }
    SECTION( "two opposite threats leave an open flank" ) {
        spawn( -2 );
        spawn( 2 );
        who->mission = NPC_MISSION_NULL;
        who->set_part_hp_cur( body_part_torso, 8 );
        advance( 4_seconds );
        CHECK( who->pos_abs().x() == start.x() );
        CHECK( who->pos_abs().y() != start.y() );
        CHECK( who->get_wielded_item()->ammo_remaining() == 2 );
    }
    SECTION( "no escape through closed walls" ) {
        spawn( 1 );
        who->mission = NPC_MISSION_NULL;
        who->set_part_hp_cur( body_part_torso, 1 );
        sm.set_all_ter( solid.id() );
        sm.set_ter( point_sm_ms( SEEX - 1, 5 ), dirt.id() );
        advance( 30_seconds );
        CHECK( who->marked_for_death );
        CHECK( who->pos_abs() == start );
    }
}

TEST_CASE( "offscreen_wolf_revives_only_once", "[offscreen][overmap][animal]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option revive( "ZOMBIFY_INTO_ENABLED", "true" );
    clear_map();
    // The test harness leaves the world in the startup phase, where
    // game::revive_corpse refuses to place monsters on a partial map.
    restore_on_out_of_scope restore_startup( g->new_game );
    g->new_game = false;
    map &here = get_map();
    const tripoint_bub_ms square = get_avatar().pos_bub() == tripoint_bub_ms( 61, 61, 0 ) ?
                                   tripoint_bub_ms( 62, 61, 0 ) : tripoint_bub_ms( 61, 61, 0 );
    here.ter_set( square, dirt.id() );
    on_out_of_scope cleanup( [&]() {
        here.i_clear( square );
        clear_creatures();
    } );
    // The ordinary corpse burn roll can fail even for an unburnt body.
    // Retry independent deaths only until the first successful revival.
    const time_point died = calendar::turn;
    calendar::turn += 30_days;
    const monster *revived = nullptr;
    for( int attempt = 0; !revived && attempt < 5; ++attempt ) {
        here.i_clear( square );
        monster wolf( mtype_id( "mon_wolf" ) );
        wolf.spawn( here.get_abs( square ) );
        wolf.set_hp( 0 );
        offscreen::record_death( wolf, died );
        REQUIRE( offscreen::death_time( wolf ) == died );
        wolf.die( &here, nullptr );
        revived = get_creature_tracker().creature_at<monster>( square );
    }
    REQUIRE( revived );
    CHECK( revived->type->id == mtype_id( "mon_zolf" ) );
    for( const item &body : here.i_at( square ) ) {
        CHECK_FALSE( body.is_corpse() );
    }
    calendar::turn += 335_days;
    here.process_items();
    CHECK( get_creature_tracker().creature_at<monster>( square ) == revived );
    CHECK( g->num_creatures() == 2 );
}

TEST_CASE( "returning_survivor_keeps_its_square_before_a_wolf_revives",
           "[offscreen][overmap][animal]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option revive( "ZOMBIFY_INTO_ENABLED", "true" );
    clear_map();
    restore_on_out_of_scope restore_startup( g->new_game );
    g->new_game = false;
    map &here = get_map();
    const tripoint_bub_ms square( 64, 64, 0 );
    const auto pos = here.get_abs( square );
    here.ter_set( square, dirt.id() );
    overmap &om = overmap_buffer.get( project_to<coords::om>( pos.xy() ) );
    restore_on_out_of_scope restore_monsters( std::move( om.monster_map ) );
    restore_on_out_of_scope restore_schedule( std::move( om.offscreen_updates ) );
    on_out_of_scope cleanup( [&]() {
        here.i_clear( square );
        clear_creatures();
    } );
    monster deer( mtype_id( "mon_deer" ) );
    deer.spawn( pos );
    const std::string id = offscreen::identity( deer );
    monster wolf( mtype_id( "mon_wolf" ) );
    wolf.spawn( pos );
    wolf.set_hp( 0 );
    offscreen::record_death( wolf, calendar::turn );
    calendar::turn += 30_days;
    overmap_buffer.despawn_monster( deer );
    overmap_buffer.despawn_monster( wolf );
    overmap_buffer.spawn_monster( deer.pos_abs_sm(), false );
    monster *survivor = get_creature_tracker().creature_at<monster>( square );
    REQUIRE( survivor );
    CHECK( offscreen::identity( *survivor ) == id );
    CHECK( om.monster_map.empty() );
}

TEST_CASE( "offscreen_next_day_handoff", "[offscreen][overmap][survival]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    clear_map();
    map &here = get_map();
    const tripoint_bub_ms square( 15, 15, 0 );
    const auto where = here.get_abs( square );
    const auto death = calendar::turn;
    calendar::turn += 1_days;
    overmap &om = overmap_buffer.get( project_to<coords::om>( where.xy() ) );
    on_out_of_scope cleanup( [&]() {
        here.i_clear( square );
        clear_creatures();
    } );
    SECTION( "two NPC loads leave one body with one weapon" ) {
        auto victim = make_shared_fast<npc>();
        victim->normalize();
        victim->setID( g->assign_npc_id(), false );
        victim->spawn_at_precise( where );
        item gun( itype_id( "glock_19" ) );
        gun.ammo_set( itype_id( "9mm" ), 3 );
        victim->set_wielded_item( gun );
        victim->set_part_hp_cur( body_part_torso, 0 );
        victim->marked_for_death = true;
        offscreen::record_death( *victim, death );
        om.insert_npc( victim );
        g->load_npcs( &here );
        g->load_npcs( &here );
        CHECK_FALSE( overmap_buffer.find_npc( victim->getID() ) );
        int guns = 0;
        for( const item &body : here.i_at( square ) ) {
            for( const item *it : body.all_items_ptr() ) {
                if( it->typeId() == gun.typeId() ) {
                    ++guns;
                    CHECK( it->ammo_remaining() == 3 );
                }
            }
        }
        CHECK( guns == 1 );
    }
    SECTION( "two monster loads leave one corpse without running regeneration" ) {
        monster z( zombie );
        z.spawn( where );
        z.set_hp( 0 );
        offscreen::record_death( z, death );
        restore_on_out_of_scope restore_monsters( std::move( om.monster_map ) );
        restore_on_out_of_scope restore_schedule( std::move( om.offscreen_updates ) );
        overmap_buffer.despawn_monster( z );
        overmap_buffer.spawn_monster( z.pos_abs_sm(), false );
        overmap_buffer.spawn_monster( z.pos_abs_sm(), false );
        CHECK( om.monster_map.empty() );
    }
    int bodies = 0;
    for( const item &body : here.i_at( square ) ) {
        if( body.is_corpse() ) {
            ++bodies;
            CHECK( body.birthday() == death );
        }
    }
    CHECK( bodies == 1 );
}

TEST_CASE( "offscreen_escape_into_already_loaded_neighbor", "[offscreen][overmap][survival]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    clear_map();
    map &here = get_map();
    const auto start = here.get_abs( tripoint_bub_ms( SEEX * 3 - 1, SEEY * 3 + 5, 0 ) );
    const auto pos = project_to<coords::sm>( start );
    overmap &om = overmap_buffer.get( project_to<coords::om>( pos.xy() ) );
    restore_on_out_of_scope restore_monsters( std::move( om.monster_map ) );
    restore_on_out_of_scope restore_schedule( std::move( om.offscreen_updates ) );
    auto runner = make_shared_fast<npc>();
    runner->normalize();
    runner->setID( g->assign_npc_id(), false );
    runner->spawn_at_precise( start );
    runner->set_part_hp_cur( body_part_torso, 5 );
    om.insert_npc( runner );
    on_out_of_scope cleanup( [&]() {
        om.erase_npc( runner->getID() );
        offscreen::discard( pos );
        offscreen::discard( pos + point::east );
    } );
    monster z( zombie );
    z.spawn( start + point::west );
    z.anger = 100;
    overmap_buffer.despawn_monster( z );
    calendar::turn += 4_seconds;
    overmap_buffer.resume_submap( pos, remote_ground( pos ) );
    REQUIRE( runner->pos_abs() == start + point::east );
    CHECK( om.offscreen_updates.empty() );
    calendar::turn += 1_hours;
    offscreen::sync_option();
    overmap_buffer.track_offscreen( runner->pos_abs_sm() );
    REQUIRE( om.offscreen_updates.size() == 1 );
    CHECK( om.offscreen_updates.begin()->second == calendar::turn );
}

TEST_CASE( "offscreen_encounters_share_a_clock_across_boundaries", "[offscreen][overmap]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    std::stringstream original;
    JsonOut state( original );
    offscreen::save( state );
    offscreen::clear();
    on_out_of_scope reset_events( [&]() {
        const JsonValue value = json_loader::from_string( original.str() );
        offscreen::load( value.get_object() );
    } );
    const tripoint_abs_sm base = get_map().get_abs_sub() + point( MAPSIZE + 10, 0 );
    const tripoint_abs_ms origin = project_to<coords::ms>( base );
    const tripoint_abs_ms player = origin - point( 200, 0 );
    overmap &om = overmap_buffer.get( project_to<coords::om>( base.xy() ) );
    restore_on_out_of_scope restore_monsters( std::move( om.monster_map ) );
    restore_on_out_of_scope restore_schedule( std::move( om.offscreen_updates ) );
    submap &left = remote_ground( base );
    restore_on_out_of_scope restore_left( std::move( left ) );
    left = submap();
    left.set_all_ter( dirt.id() );
    const tripoint_abs_ms start = origin + point( SEEX - 1, SEEY - 1 );
    monster attacker( zombie );
    attacker.spawn( start );
    attacker.anger = 100;
    attacker.on_unload();
    overmap_buffer.despawn_monster( attacker );
    const auto deploy = [&]( const tripoint_abs_ms &where ) {
        monster target( zombie );
        target.friendly = -1;
        target.spawn( where );
        target.on_unload();
        overmap_buffer.despawn_monster( target );
    };
    const auto hp = [&]( const tripoint_abs_ms &where ) {
        for( const auto &entry : om.monster_map ) {
            if( entry.second.pos_abs() == where ) {
                return entry.second.get_hp();
            }
        }
        return -1;
    };
    SECTION( "hostile monsters close the distance across submaps before melee" ) {
        submap &east = remote_ground( base + point::east );
        restore_on_out_of_scope restore_east( std::move( east ) );
        east = submap();
        east.set_all_ter( dirt.id() );
        monster rival( mtype_id( "mon_triffid" ) );
        rival.spawn( start + point( 3, 0 ) );
        rival.anger = 100;
        rival.on_unload();
        overmap_buffer.despawn_monster( rival );
        const auto total_hp = [&]() {
            int total = 0;
            for( const auto &entry : om.monster_map ) {
                total += entry.second.get_hp();
            }
            return total;
        };
        const int initial = total_hp();
        SECTION( "arrive and fight" ) {
            calendar::turn += 12_seconds;
            overmap_buffer.resume_submap( base, left );
            CHECK( total_hp() == initial );
            CHECK( hp( start ) == -1 );
            calendar::turn += 30_seconds;
            overmap_buffer.resume_submap( base + point::east, east );
            CHECK( total_hp() < initial );
            CHECK( om.monster_map.size() == 2 );
        }
        SECTION( "option off" ) {
            override_option off( "OFFSCREEN_MONSTER_CONFLICT", "false" );
            calendar::turn += 60_seconds;
            overmap_buffer.resume_submap( base, left );
            CHECK( total_hp() == initial );
        }
    }
    SECTION( "save and restore a half-finished exchange and generation record" ) {
        deploy( start + point::west );
        const auto tile = project_to<coords::omt>( base );
        offscreen::generated( tile, calendar::turn, 1U );
        const int generated = offscreen::generation_turn( tile, 0 );
        calendar::turn += 15_seconds;
        overmap_buffer.resume_submap( base, left );
        overmap_buffer.track_offscreen( base );
        offscreen::generated( tile, calendar::turn, 3U );
        std::stringstream metadata;
        JsonOut writer( metadata );
        overmap_buffer.serialize_overmap_global_state( writer );
        std::stringstream save;
        om.serialize( save );
        auto restored = std::make_unique<overmap>( om.pos() );
        restored->unserialize( save );
        om.monster_map.swap( restored->monster_map );
        om.offscreen_updates.swap( restored->offscreen_updates );
        offscreen::clear();
        const JsonValue value = json_loader::from_string( metadata.str() );
        overmap_buffer.deserialize_overmap_global_state( value.get_object() );
        CHECK( offscreen::generation_turn( tile, 0 ) == generated );
        CHECK( offscreen::generation_turn( tile, 1 ) == to_turn<int>( calendar::turn ) );
        calendar::turn += 15_seconds;
        overmap_buffer.resume_submap( base, left );
        CHECK( hp( start + point::west ) == attacker.get_hp() - 4 );
    }
    SECTION( "disabled time freezes the remaining combat delay" ) {
        deploy( start + point::west );
        calendar::turn += 10_seconds;
        {
            override_option disabled( "OFFSCREEN_SIMULATION", "false" );
            offscreen::sync_option();
            calendar::turn += 6_hours;
            overmap_buffer.process_offscreen( player );
        }
        offscreen::sync_option();
        calendar::turn += 19_seconds;
        overmap_buffer.resume_submap( base, left );
        REQUIRE( hp( start + point::west ) == attacker.get_hp() );
        overmap_buffer.track_offscreen( base );
        calendar::turn += 1_seconds;
        overmap_buffer.resume_submap( base, left );
        CHECK( hp( start + point::west ) == attacker.get_hp() - 4 );
    }
    SECTION( "background retains its backlog for handoff" ) {
        deploy( start + point::west );
        for( auto &entry : om.monster_map ) {
            entry.second.set_hp( 1000 );
        }
        calendar::turn += 20_minutes;
        overmap_buffer.process_offscreen( player );
        CHECK( hp( start + point::west ) == 872 );
        overmap_buffer.resume_submap( base, left );
        CHECK( hp( start + point::west ) == 840 );
    }
    SECTION( "a later arrival cannot be attacked retroactively" ) {
        calendar::turn += 19_seconds;
        submap &east = remote_ground( base + point::east );
        restore_on_out_of_scope restore_east( std::move( east ) );
        east = submap();
        east.set_all_ter( dirt.id() );
        deploy( start + point::east );
        calendar::turn += 11_seconds;
        overmap_buffer.process_offscreen( player );
        CHECK( hp( start + point::east ) == attacker.get_hp() );
    }
    SECTION( "more than 32 rounds are not discarded on a long return" ) {
        deploy( start + point::west );
        for( auto &entry : om.monster_map ) {
            entry.second.set_hp( 1000 );
        }
        calendar::turn += 20_minutes;
        overmap_buffer.resume_submap( base, left );
        CHECK( hp( start + point::west ) == 840 );
    }
    SECTION( "diagonal contacts respect closed corners" ) {
        submap &east = remote_ground( base + point::east );
        submap &south = remote_ground( base + point::south );
        submap &diagonal = remote_ground( base + point::south_east );
        restore_on_out_of_scope restore_east( std::move( east ) );
        restore_on_out_of_scope restore_south( std::move( south ) );
        restore_on_out_of_scope restore_diagonal( std::move( diagonal ) );
        east = submap();
        south = submap();
        diagonal = submap();
        east.set_all_ter( solid.id() );
        south.set_all_ter( solid.id() );
        diagonal.set_all_ter( dirt.id() );
        deploy( start + point::south_east );
        SECTION( "open corner" ) {
            east.set_ter( point_sm_ms( 0, SEEY - 1 ), dirt.id() );
            calendar::turn += 30_seconds;
            overmap_buffer.resume_submap( base, left );
            CHECK( hp( start + point::south_east ) == attacker.get_hp() - 4 );
        }
        SECTION( "two walls" ) {
            calendar::turn += 30_seconds;
            overmap_buffer.resume_submap( base, left );
            CHECK( hp( start + point::south_east ) == attacker.get_hp() );
        }
    }
    SECTION( "moving the same opponent to another adjacent square cancels a queued hit" ) {
        deploy( start + point::west );
        calendar::turn += 29_seconds;
        overmap_buffer.resume_submap( base, left );
        for( auto &entry : om.monster_map ) {
            if( entry.second.pos_abs() == start + point::west ) {
                entry.second.spawn( start + point::north );
            }
        }
        overmap_buffer.track_offscreen( base );
        calendar::turn += 1_seconds;
        overmap_buffer.resume_submap( base, left );
        CHECK( hp( start + point::north ) == attacker.get_hp() );
        CHECK( hp( start ) == attacker.get_hp() );
        overmap_buffer.track_offscreen( base );
        calendar::turn += 29_seconds;
        overmap_buffer.resume_submap( base, left );
        CHECK( hp( start + point::north ) == attacker.get_hp() - 4 );
    }
    SECTION( "crossing an edge and moving back cannot restore the first 29 seconds" ) {
        submap &east = remote_ground( base + point::east );
        restore_on_out_of_scope restore_east( std::move( east ) );
        east = submap();
        east.set_all_ter( dirt.id() );
        deploy( start + point::west );
        calendar::turn += 29_seconds;
        overmap_buffer.resume_submap( base, left );
        const auto relocate = [&]( const tripoint_abs_ms &dest ) {
            const auto it = std::find_if( om.monster_map.begin(), om.monster_map.end(),
            []( const auto &entry ) {
                return entry.second.friendly == -1;
            } );
            REQUIRE( it != om.monster_map.end() );
            monster moved = it->second;
            om.monster_map.erase( it );
            moved.spawn( dest );
            overmap_buffer.despawn_monster( moved );
            overmap_buffer.track_offscreen( base );
        };
        relocate( start + point::east );
        calendar::turn += 1_seconds;
        overmap_buffer.resume_submap( base, left );
        overmap_buffer.resume_submap( base + point::east, east );
        REQUIRE( hp( start ) == attacker.get_hp() );
        REQUIRE( offscreen::progress( base, calendar::turn ).actions.size() == 1 );
        relocate( start + point::west );
        calendar::turn += 1_seconds;
        overmap_buffer.resume_submap( base, left );
        CHECK( hp( start ) == attacker.get_hp() );
        CHECK( hp( start + point::west ) == attacker.get_hp() );
    }
    SECTION( "changing a target cancels an unfinished hit" ) {
        deploy( start + point::west );
        calendar::turn += 29_seconds;
        overmap_buffer.resume_submap( base, left );
        for( auto &entry : om.monster_map ) {
            if( entry.second.friendly == -1 ) {
                entry.second.friendly = 0;
            }
        }
        overmap_buffer.track_offscreen( base );
        calendar::turn += 1_seconds;
        overmap_buffer.resume_submap( base, left );
        CHECK( hp( start + point::west ) == attacker.get_hp() );
    }
    SECTION( "two minutes on return are four exchanges, not one regional action" ) {
        deploy( start + point::west );
        calendar::turn += 120_seconds;
        overmap_buffer.resume_submap( base, left );
        CHECK( hp( start + point::west ) == attacker.get_hp() - 16 );
    }
    SECTION( "repeated short returns neither lose time nor prepay an attack" ) {
        deploy( start + point::west );
        calendar::turn += 15_seconds;
        overmap_buffer.resume_submap( base, left );
        REQUIRE( hp( start + point::west ) == attacker.get_hp() );
        overmap_buffer.track_offscreen( base );
        calendar::turn += 15_seconds;
        overmap_buffer.resume_submap( base, left );
        CHECK( hp( start + point::west ) == attacker.get_hp() - 4 );
    }
    SECTION( "a shared edge has a single exchange, even if both areas are due" ) {
        submap &east = remote_ground( base + point::east );
        restore_on_out_of_scope restore_east( std::move( east ) );
        east = submap();
        east.set_all_ter( dirt.id() );
        deploy( start + point::east );
        calendar::turn += 30_seconds;
        overmap_buffer.process_offscreen( player );
        overmap_buffer.resume_submap( base + point::east, east );
        overmap_buffer.resume_submap( base, left );
        CHECK( hp( start + point::east ) == attacker.get_hp() - 4 );
    }
    SECTION( "reloading the other side first does not matter" ) {
        submap &east = remote_ground( base + point::east );
        restore_on_out_of_scope restore_east( std::move( east ) );
        east = submap();
        east.set_all_ter( dirt.id() );
        deploy( start + point::east );
        calendar::turn += 60_seconds;
        overmap_buffer.resume_submap( base + point::east, east );
        overmap_buffer.resume_submap( base, left );
        CHECK( hp( start + point::east ) == attacker.get_hp() - 8 );
    }
}

TEST_CASE( "offscreen_contact_across_overmaps", "[offscreen][overmap]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    const point_abs_om next = project_to<coords::om>( get_map().get_abs_sub().xy() ) + point::east;
    const tripoint_abs_sm to( project_to<coords::sm>( next ) + point( 0, 10 ), 0 );
    const tripoint_abs_sm from = to + point::west;
    overmap &first = overmap_buffer.get( next + point::west );
    overmap &second = overmap_buffer.get( next );
    restore_on_out_of_scope m1( std::move( first.monster_map ) );
    restore_on_out_of_scope m2( std::move( second.monster_map ) );
    restore_on_out_of_scope s1( std::move( first.offscreen_updates ) );
    restore_on_out_of_scope s2( std::move( second.offscreen_updates ) );
    submap &left = remote_ground( from );
    submap &right = remote_ground( to );
    restore_on_out_of_scope restore_left( std::move( left ) );
    restore_on_out_of_scope restore_right( std::move( right ) );
    left = submap();
    right = submap();
    left.set_all_ter( dirt.id() );
    right.set_all_ter( dirt.id() );
    const tripoint_abs_ms dest = project_to<coords::ms>( to ) + point( 0, 3 );
    monster attacker( zombie );
    attacker.spawn( dest + point::west );
    attacker.anger = 100;
    monster victim( zombie );
    victim.spawn( dest );
    victim.friendly = -1;
    overmap_buffer.despawn_monster( attacker );
    overmap_buffer.despawn_monster( victim );
    calendar::turn += 30_seconds;
    overmap_buffer.resume_submap( from, left );
    overmap_buffer.resume_submap( to, right );
    REQUIRE( second.monster_map.size() == 1 );
    CHECK( second.monster_map.begin()->second.get_hp() == victim.get_hp() - 4 );
    offscreen::discard( from );
    offscreen::discard( to );
}


TEST_CASE( "offscreen_town_evacuation_budget", "[offscreen][history][evacuation]" )
{
    using namespace offscreen::evacuation;
    const tile origin( 179, -1, 0 );
    std::array<lane, 4> roads{};
    const auto add = [&]( int direction, int steps, const std::string &name ) {
        std::vector<tile> path;
        for( int i = 1; i <= steps; ++i ) {
            path.push_back( origin + point( direction == 1 ? i : -i, 0 ) );
        }
        const tile pos = path.back() + point::south;
        roads[direction].targets.push_back( { pos, pos, name, path } );
    };
    add( 1, 1, "s_grocery" );
    add( 1, 3, "house_01" );
    add( 3, 1, "trailer_commercial_10" );
    add( 3, 2, "s_gas_1" );
    add( 3, 6, "farm_2" );
    SECTION( "both roads open, two opportunities each" ) {
        const wave w = allocate( origin, 3, roads );
        REQUIRE( w.stops.size() == 4 );
        CHECK( w.stops[0].minutes == 15 );
        CHECK( w.stops[2].minutes == 40 );
        CHECK( w.stops.back().terrain == "s_gas_1" );
    }
    SECTION( "broken bridge known in advance" ) {
        roads[1] = lane{ {}, 0, true };
        const wave w = allocate( origin, 3, roads );
        REQUIRE( w.stops.size() == 3 );
        CHECK( w.stops.back().terrain == "farm_2" );
        CHECK( w.stops.back().minutes == 75 );
        CHECK( w.blocked == 2 );
        roads[3] = lane{ {}, 0, true };
        CHECK( allocate( origin, 3, roads ).stops.empty() );
    }
    SECTION( "a return trip costs time and can miss the deadline" ) {
        roads[1] = lane{ {}, 1, true };
        const wave w = allocate( origin, 3, roads );
        REQUIRE( w.stops.size() == 2 );
        CHECK( w.stops.front().delay == 0 );
        roads[3].targets.back().path.pop_back();
        roads[3].targets.back().path.pop_back();
        const wave nearer = allocate( origin, 3, roads );
        REQUIRE( nearer.stops.size() == 3 );
        CHECK( nearer.stops.back().delay == 20 );
        CHECK( nearer.stops.back().minutes == 75 );
        CHECK( w.late == 2 );
        CHECK( w.stops.back().terrain == "s_gas_1" );
    }
    SECTION( "two approaches never reserve the same building twice" ) {
        roads[1].targets = roads[3].targets;
        CHECK( allocate( origin, 3, roads ).stops.size() == 3 );
    }
    for( int entrance = 0; entrance < 9; ++entrance ) {
        const auto id = []( int i ) {
            return "megastore_" + std::to_string( i % 3 ) + "_" + std::to_string( i / 3 ) + "_0";
        };
        int total = 0;
        for( int part = 8; part >= 0; --part ) {
            total += share( id( part ), id( entrance ) );
        }
        CHECK( total == 8 );
        CHECK( share( id( entrance ), id( entrance ) ) == 1 );
    }
    CHECK( share( "house_44_0_0", "" ) == 4 );
    CHECK( share( "s_gas_1_1", "" ) == 2 );
}

TEST_CASE( "offscreen_town_routes_across_overmaps", "[offscreen][history][evacuation]" )
{
    using namespace offscreen::evacuation;
    namespace history = offscreen::history;
    const auto snapshot = []() {
        std::stringstream s;
        JsonOut out( s );
        history::save( out );
        return s.str();
    };
    const auto restore = []( const std::string &data ) {
        const JsonValue v = json_loader::from_string( data );
        history::load( v.get_object() );
    };
    const std::string old = snapshot();
    const auto key = project_to<coords::om>( get_map().get_abs_sub().xy() );
    overmap &west = overmap_buffer.get( key );
    overmap &east = overmap_buffer.get( key + point::east );
    restore_on_out_of_scope backup_west( std::move( west.cities ) );
    restore_on_out_of_scope backup_east( std::move( east.cities ) );
    west.cities.clear();
    east.cities.clear();
    std::map<tile, oter_id> original;
    on_out_of_scope reset( [&]() {
        for( const auto &p : original ) {
            overmap_buffer.ter_set( p.first, p.second );
        }
        restore( old );
    } );
    history::clear();
    const auto set = [&]( const tile &p, const std::string &id ) {
        original.emplace( p, overmap_buffer.ter( p ) );
        overmap_buffer.ter_set( p, oter_str_id( id ).id() );
    };
    int y = 15;
    for( ; y < OMAPY - 10; ++y ) {
        bool valid = true;
        for( int i = -6; i <= 6; ++i ) {
            for( int j = -1; j <= 1; ++j ) {
                const tile p( project_to<coords::omt>( key + point::east ) + point( i - 1, y + j ), 0 );
                const auto loc = offscreen::region::inspect( p );
                valid &= loc.special.empty() && loc.extra.empty();
            }
        }
        if( valid ) {
            break;
        }
    }
    REQUIRE( y < OMAPY - 10 );
    const tile center( project_to<coords::omt>( key + point::east ) + point( -1, y ), 0 );
    west.cities.emplace_back( point_om_omt( OMAPX - 1, y ), 2 );
    for( int i = -6; i <= 6; ++i ) {
        set( center + point( i, 0 ), "road_ew" );
        set( center + point( i, -1 ), "field" );
        set( center + point( i, 1 ), "field" );
    }
    const tile house = center + point( 2, 1 );
    const tile shop = center + point( -3, 1 );
    set( house, "house_44_0_0_north" );
    set( house + point::east, "house_44_0_1_north" );
    set( shop, "s_gas_1_north" );
    const tile farm = center + point( -6, 1 );
    set( farm, "farm_2_north" );
    const tile grocery = center + point( 4, 1 );
    set( grocery, "s_grocery_north" );
    const tile convenience = center + point( -1, 1 );
    set( convenience, "trailer_commercial_10_north" );
    const int later = 7300 * 1440;
    const size_t loaded = overmap_buffer.loaded_overmaps().size();
    for( unsigned seed = 1; seed <= 32; ++seed ) {
        history::clear();
        REQUIRE( arrivals( house, seed, 1440 ).empty() );
        const auto first = arrivals( house, seed, 7 * 1440 );
        REQUIRE( first.size() == 1 );
        CHECK( first[0].status == "scheduled" );
        CHECK( first[0].minute % 1440 == 25 );
        const std::string saved = snapshot();
        for( int day : { 7, 30, 100, 180, 365, 730, 1095, 1825, 2190, 3650, 7300 } ) {
            restore( saved );
            auto second = arrivals( house + point::east, seed, day * 1440 );
            REQUIRE( second.size() == 1 );
            CHECK( second[0].minute == first[0].minute );
            CHECK( second[0].limit + first[0].limit == 8 );
            CHECK( arrivals( farm, seed, later ).empty() );
            CHECK( arrivals( shop, seed, later ).size() == 1 );
            CHECK( snapshot() == saved );
        }
        history::clear();
        REQUIRE( arrivals( shop, seed, later ).size() == 1 );
        CHECK( snapshot() == saved );
        REQUIRE( arrivals( house, seed, first[0].minute - 1 ).front().status == "early" );
    }
    // A gas station has no independent visits. Only the evacuation can
    // take these items. New and quest items must survive the same search.
    history::clear();
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option simulation( "OFFSCREEN_SIMULATION", "true" );
    override_option evacuations( "OFFSCREEN_EVACUATION", "true" );
    calendar::turn = calendar::start_of_cataclysm + 7300_days;
    const auto origin = project_to<coords::sm>( shop );
    auto backup = std::make_unique<submap[]>( 4 );
    history::footprint parts{};
    for( int q = 0; q < 4; ++q ) {
        parts[q] = &remote_ground( origin + point( q % 2, q / 2 ) );
        backup[q] = std::move( *parts[q] );
        *parts[q] = submap();
        parts[q]->set_all_ter( dirt.id() );
    }
    on_out_of_scope restore_tiles( [&]() {
        for( int q = 0; q < 4; ++q ) {
            *parts[q] = std::move( backup[q] );
        }
    } );
    const itype_id apple( "apple" );
    auto &shelf = parts[0]->get_items( point_sm_ms( 4, 1 ) );
    for( int i = 0; i < 96; ++i ) {
        shelf.insert( item( apple, calendar::turn ) );
        shelf.insert( item( apple, calendar::start_of_cataclysm ) );
    }
    item mission( apple, calendar::start_of_cataclysm );
    mission.mission_id = 5;
    shelf.insert( mission );
    history::remember( shop );
    {
        override_option disabled( "OFFSCREEN_EVACUATION", "false" );
        const std::string before = snapshot();
        history::arrive( shop );
        CHECK( shelf.size() == 193 );
        restore( before );
    }
    history::arrive( shop );
    CHECK( shelf.size() == 185 );
    CHECK( std::count_if( shelf.begin(), shelf.end(), []( const item &it ) {
        return it.birthday() == calendar::turn;
    } ) == 96 );
    CHECK( std::count_if( shelf.begin(), shelf.end(), []( const item &it ) {
        return it.mission_id == 5;
    } ) == 1 );
    const std::string once = snapshot();
    restore( once );
    history::arrive( shop );
    CHECK( snapshot() == once );
    CHECK( shelf.size() == 185 );

    // A field on the far bank can only see traffic that actually made
    // it across a connected deck. The road and the field cross an OM seam.
    const tile verge = center + point( 1, -1 );
    const tile bridge = center + point::east;
    const tile deck = bridge + tripoint( 0, 0, 1 );
    set( bridge, "bridge_east" );
    set( deck, "bridge_road_east" );
    history::clear();
    CHECK( passing( verge, 17, 7 * 1440 ).minute >= 0 );
    set( deck, "open_air" );
    CHECK( passing( verge, 17, 7 * 1440 ).minute < 0 );
    history::clear();
    CHECK( passing( verge, 17, 7 * 1440 ).minute < 0 );
    set( bridge, "road_ew" );
    history::clear();

    namespace wild = offscreen::wild;
    override_option nature( "OFFSCREEN_WILDERNESS", "true" );
    const auto loc = offscreen::region::inspect( verge );
    const ter_str_id grass( "t_grass" );
    const ter_str_id worn( "t_grass_grazed" );
    const ter_str_id paving( "t_pavement" );
    const ter_str_id river( "t_water_dp" );
    const ter_str_id dead( "t_grass_dead" );
    const auto corner = project_to<coords::sm>( verge );
    auto ground = std::make_unique<submap[]>( 4 );
    history::footprint surface{};
    for( int q = 0; q < 4; ++q ) {
        surface[q] = &ground[q];
        ground[q].set_all_ter( grass.id() );
    }
    const auto count = [&]( const ter_str_id &id ) {
        int n = 0;
        for( const submap *sm : surface ) {
            for( int x = 0; x < SEEX; ++x ) {
                for( int j = 0; j < SEEY; ++j ) {
                    n += sm->get_ter( point_sm_ms( x, j ) ) == id.id();
                }
            }
        }
        return n;
    };
    const auto revisit = [&]() {
        for( int q = 0; q < 4; ++q ) {
            wild::resume( corner + point( q % 2, q / 2 ), *surface[q] );
        }
    };
    namespace hazard = offscreen::anomaly;
    override_option risk( "OFFSCREEN_ANOMALIES", "true" );
    override_option fungal( "OFFSCREEN_FUNGAL", "true" );
    const trap_str_id gate( "tr_portal" );
    const ter_str_id bed( "t_fungus" );
    history::footprint core{};
    for( int q = 0; q < 4; ++q ) {
        core[q] = &remote_ground( corner + point( q % 2, q / 2 ) );
        core[q]->set_all_ter( grass.id() );
        core[q]->set_all_traps( tr_null );
    }
    const point_sm_ms seed( 6, 6 );
    const tile target = verge + point::east;
    const auto edge_sm = project_to<coords::sm>( target );
    const auto test_edge = [&]() {
        hazard::resume( edge_sm, ground[0] );
    };
    history::clear();
    calendar::turn = calendar::start_of_cataclysm + 1_days;
    hazard::observe( loc, core );
    CHECK_FALSE( hazard::protected_core( verge ) );
    core[0]->set_trap( seed, gate.id() );
    hazard::observe( loc, core );
    CHECK_FALSE( hazard::avoids( bridge, 1439 ) );
    CHECK( hazard::avoids( bridge, 1440 ) );
    CHECK_FALSE( hazard::avoids( bridge + point::east, 1440 ) );
    CHECK( passing( verge, 17, 7 * 1440 ).minute < 0 );
    const auto gate_state = snapshot();
    for( unsigned route_seed = 1; route_seed <= 32; ++route_seed ) {
        for( int day : { 1, 7, 30, 100, 180, 365, 730, 1095, 1825, 2190, 3650, 7300 } ) {
            CAPTURE( route_seed, day );
            history::clear();
            const auto normal = arrivals( house, route_seed, day * 1440 );
            CHECK( normal.size() == ( day == 1 ? 0 : 1 ) );
            restore( gate_state );
            CHECK( arrivals( house, route_seed, day * 1440 ).empty() );
            CHECK( core[0]->get_trap( seed ) == gate.id() );
        }
    }
    restore( gate_state );
    CHECK( core[0]->get_trap( seed ) == gate.id() );
    calendar::turn += 1_days;
    core[0]->set_trap( seed, tr_null );
    hazard::refresh( verge );
    CHECK_FALSE( hazard::avoids( bridge, 2880 ) );
    CHECK( hazard::avoids( bridge, 1440 ) );
    history::clear();
    core[0]->set_ter( seed, bed.id() );
    core[0]->set_trap( seed, gate.id() );
    hazard::observe( loc, core );
    CHECK( snapshot().find( "conflict" ) != std::string::npos );
    calendar::turn += 100_days;
    test_edge();
    CHECK( count( bed ) == 0 );
    core[0]->set_trap( seed, tr_null );
    history::clear();
    calendar::turn = calendar::start_of_cataclysm + 365_days;
    hazard::observe( loc, core );
    CHECK_FALSE( hazard::avoids( bridge, 7 * 1440 ) );
    const auto before_fungus = snapshot();
    calendar::turn += 29_days;
    test_edge();
    CHECK( count( bed ) == 0 );
    calendar::turn += 1_days;
    {
        override_option observe_only( "OFFSCREEN_FUNGAL", "false" );
        test_edge();
        CHECK( count( bed ) == 0 );
        CHECK( snapshot().find( "仅观察外围" ) != std::string::npos );
    }
    restore( before_fungus );
    history::protect_start( target );
    test_edge();
    CHECK( count( bed ) == 0 );
    restore( before_fungus );
    auto fake = offscreen::region::inspect( target );
    fake.special = "Laboratory";
    CHECK_FALSE( hazard::target( fake ) );
    fake.special.clear();
    fake.pos += tripoint( 0, 0, -1 );
    CHECK_FALSE( hazard::target( fake ) );
    fake.pos = target;
    fake.type.source = "unknown_mod";
    CHECK_FALSE( hazard::target( fake ) );
    for( int q : { 1, 3 } ) {
        for( int k = 0; k < SEEY; ++k ) {
            core[q]->set_ter( point_sm_ms( 4, k ), river.id() );
        }
    }
    test_edge();
    CHECK( count( bed ) == 0 );
    CHECK( snapshot().find( "地表阻断" ) != std::string::npos );
    core[1]->set_all_ter( grass.id() );
    core[3]->set_all_ter( grass.id() );
    restore( before_fungus );
    ground[0].set_trap( point_sm_ms( 0, 0 ), gate.id() );
    test_edge();
    CHECK( ground[0].get_trap( point_sm_ms( 0, 0 ) ) == gate.id() );
    CHECK( count( bed ) == 0 );
    ground[0].set_trap( point_sm_ms( 0, 0 ), tr_null );
    restore( before_fungus );
    ground[0].set_ter( point_sm_ms( 0, 0 ), paving.id() );
    test_edge();
    CHECK( count( bed ) == 0 );
    CHECK( count( paving ) == 1 );
    ground[0].set_all_ter( grass.id() );
    restore( before_fungus );
    core[0]->set_ter( seed, grass.id() );
    test_edge();
    CHECK( count( bed ) == 0 );
    CHECK_FALSE( hazard::avoids( bridge, 395 * 1440 ) );
    core[0]->set_ter( seed, bed.id() );
    restore( before_fungus );
    test_edge();
    REQUIRE( count( bed ) == 3 );
    const auto once_fungal = snapshot();
    restore( once_fungal );
    calendar::turn += 7300_days;
    test_edge();
    hazard::observe( offscreen::region::inspect( target ), surface );
    CHECK_FALSE( hazard::protected_core( target ) );
    CHECK( count( bed ) == 3 );
    CHECK( snapshot() == once_fungal );
    core[0]->set_ter( seed, grass.id() );
    hazard::refresh( verge );
    CHECK_FALSE( hazard::avoids( bridge, 7695 * 1440 ) );
    CHECK( count( bed ) == 3 );
    history::clear();
    ground[0].set_all_ter( grass.id() );

    calendar::turn = calendar::start_of_cataclysm + 7_days;
    REQUIRE( wild::candidate( loc ) );
    CHECK( !wild::candidate( offscreen::region::inspect( house ) ) );
    for( unsigned seed = 1; seed <= 32; ++seed ) {
        history::clear();
        REQUIRE( passing( verge, seed, 7 * 1440 ).minute >= 0 );
        CHECK( passing( verge, seed, 14 * 1440 ).minute == -1 );
        CHECK( passing( verge - point( 0, 9 ), seed, 7 * 1440 ).minute == -1 );
    }
    history::clear();
    wild::remember( loc, "original" );
    wild::arrive( loc, surface, "modified", 17 );
    CHECK( count( worn ) == 0 );
    wild::remember( loc, "original" );
    const auto entry = point_sm_ms( 0, SEEY - 1 );
    ground[3].spawns.emplace_back( mtype_id( "mon_rabbit" ), 1, entry );
    wild::arrive( loc, surface, "original", 17 );
    REQUIRE( count( worn ) == 3 );
    CHECK( ground[3].spawns.front().pos != entry );
    CHECK( ground[3].spawns.size() == 1 );
    const std::string stamped = snapshot();
    restore( stamped );
    revisit();
    CHECK( snapshot() == stamped );
    REQUIRE( ground[3].get_ter( entry ) == worn.id() );
    ground[3].set_ter( entry, paving.id() );
    calendar::turn += 7_days;
    revisit();
    CHECK( count( worn ) == 0 );
    CHECK( count( paving ) == 1 );
    CHECK( count( grass ) == 575 );
    const std::string faded = snapshot();
    revisit();
    CHECK( snapshot() == faded );
    history::clear();
    calendar::turn = calendar::start_of_cataclysm + 7_days;
    for( int i = 0; i < SEEX; ++i ) {
        ground[2].set_ter( point_sm_ms( i, SEEY - 1 ), river.id() );
        ground[3].set_ter( point_sm_ms( i, SEEY - 1 ), river.id() );
    }
    wild::remember( loc, "shore" );
    wild::arrive( loc, surface, "shore", 17 );
    CHECK( count( worn ) == 0 );
    ground[3].set_ter( entry + point::east, grass.id() );
    wild::remember( loc, "shore" );
    wild::arrive( loc, surface, "shore", 17 );
    CHECK( count( worn ) == 3 );
    CHECK( count( river ) == 23 );
    history::clear();
    calendar::turn = calendar::start_of_cataclysm + 100_days;
    CHECK_FALSE( wild::candidate( loc ) );
    auto burned = loc;
    burned.extra = "mx_burned_ground";
    burned.type.guard = "extra";
    ground[0].set_ter( point_sm_ms( 3, 3 ), dead.id() );
    REQUIRE( wild::candidate( burned ) );
    wild::remember( burned, "vanilla" );
    wild::arrive( burned, surface, "vanilla", 17 );
    CHECK( count( dead ) == 1 );
    CHECK( ground[0].field_count == 0 );
    CHECK_FALSE( wild::pending( verge ) );
    history::clear();
    const auto abs = project_to<coords::ms>( corner );
    const point_sm_ms ignition( 3, 4 );
    auto &fire_sm = remote_ground( corner );
    auto restore_sm = std::make_unique<submap>( std::move( fire_sm ) );
    on_out_of_scope restore_fire( [&]() {
        fire_sm = std::move( *restore_sm );
    } );
    restore_on_out_of_scope backup_schedule( std::move( east.offscreen_updates ) );
    east.offscreen_updates.clear();
    fire_sm = submap();
    fire_sm.set_all_ter( grass.id() );
    for( int j = 0; j < SEEY; ++j ) {
        fire_sm.set_ter( point_sm_ms( 4, j ), river.id() );
    }
    fire_sm.set_ter( point_sm_ms( 2, 4 ), paving.id() );
    fire_sm.get_items( point_sm_ms( 3, 5 ) ).insert( item( apple ) );
    REQUIRE( wild::fuel( abs + ignition.raw(), fire_sm, ignition ) );
    const auto set_fire = [&]() {
        REQUIRE( fire_sm.get_field( ignition ).add_field( fd_fire, 1 ) );
        ++fire_sm.field_count;
        overmap_buffer.track_offscreen_fire( corner, fire_sm );
    };
    set_fire();
    REQUIRE( fire_sm.get_field( ignition ).remove_field( fd_fire ) );
    --fire_sm.field_count;
    calendar::turn += 10_minutes;
    overmap_buffer.resume_submap( corner, fire_sm );
    CHECK( fire_sm.get_ter( ignition ) == grass.id() );
    CHECK( fire_sm.field_count == 0 );
    set_fire();
    calendar::turn += 10_minutes;
    overmap_buffer.resume_submap( corner, fire_sm );
    CHECK( fire_sm.field_count == 0 );
    CHECK( fire_sm.get_ter( ignition ) == dead.id() );
    CHECK( fire_sm.get_ter( ignition + point::north ) == dead.id() );
    CHECK( fire_sm.get_ter( point_sm_ms( 5, 4 ) ) == grass.id() );
    CHECK( fire_sm.get_ter( point_sm_ms( 4, 4 ) ) == river.id() );
    CHECK( fire_sm.get_ter( point_sm_ms( 2, 4 ) ) == paving.id() );
    CHECK( fire_sm.get_ter( point_sm_ms( 3, 5 ) ) == grass.id() );
    CHECK( fire_sm.get_ter( point_sm_ms( 3, 0 ) ) == grass.id() );
    restore( snapshot() );
    fire_sm.set_ter( ignition, paving.id() );
    calendar::turn += 7_days;
    overmap_buffer.resume_submap( corner, fire_sm );
    CHECK( fire_sm.get_ter( ignition + point::north ) == dead.id() );
    calendar::turn += 365_days;
    if( season_of_year( calendar::turn ) == WINTER ) {
        calendar::turn += calendar::season_length();
    }
    overmap_buffer.resume_submap( corner, fire_sm );
    CHECK( fire_sm.get_ter( ignition ) == paving.id() );
    CHECK( fire_sm.get_ter( ignition + point::north ) == grass.id() );
    history::clear();
    restore( once );

    set( center + point::east, "field" );
    const auto disrupted = arrivals( house, 32, later );
    REQUIRE( disrupted.size() == 1 );
    CHECK( disrupted.front().status == "interrupted" );
    CHECK( arrivals( farm, 32, later ).empty() );
    history::clear();
    CHECK( arrivals( farm, 32, later ).size() == 1 );
    CHECK( arrivals( house, 32, later ).empty() );
    set( center + point::west, "road_ns" );
    history::clear();
    CHECK( arrivals( farm, 32, later ).empty() );
    CHECK( overmap_buffer.loaded_overmaps().size() == loaded );
}

TEST_CASE( "offscreen_history_at_different_ages", "[offscreen][history]" )
{
    using namespace offscreen::history;
    const tripoint_abs_omt pos( 132, -82, 0 );
    const site first = identify( pos, "megastore_0_0_0", 1 );
    const site second = identify( pos + point( -2, 1 ), "megastore_1_2_0", 1 );
    REQUIRE( first.kind == profile::grocery );
    REQUIRE( first.anchor == second.anchor );
    CHECK( identify( pos, "house_44_0_0", 2 ).anchor ==
           identify( pos + point::west, "house_44_0_1", 2 ).anchor );
    CHECK( identify( pos, "house_fortified", 0 ).kind == profile::none );
    CHECK( identify( pos + tripoint( 0, 0, 1 ), "house_01", 0 ).kind == profile::none );
    const itype_id apple( "apple" );
    const ter_str_id window( "t_window" );
    const ter_str_id door( "t_door_c" );
    const ter_str_id locked( "t_door_locked" );
    for( unsigned seed = 1; seed <= 32; ++seed ) {
        CHECK( visit_days( second, seed, 1825 ) == visit_days( first, seed, 1825 ) );
    }
    std::vector<int> totals;
    for( const std::string terrain : { "s_grocery", "house_01", "abandonedwarehouse" } ) {
        const site place = identify( pos, terrain, 0 );
        REQUIRE( place.kind != profile::none );
        std::array<result, 32> previous{};
        int last = -1;
        for( int days : { 1, 7, 30, 100, 180, 365, 730, 1095, 1825, 2190, 3650, 7300 } ) {
            int total = 0;
            for( unsigned seed = 1; seed <= previous.size(); ++seed ) {
                auto blocks = std::make_unique<submap[]>( 4 );
                footprint parts{};
                for( int q = 0; q < 4; ++q ) {
                    parts[q] = &blocks[q];
                    blocks[q].set_all_ter( dirt.id() );
                    for( int x = 1; x <= 5; ++x ) {
                        blocks[q].get_items( point_sm_ms( x, 3 ) ).insert( item( apple ) );
                    }
                }
                submap &sm = blocks[0];
                sm.set_ter( point_sm_ms( 4, 1 ), window.id() );
                sm.set_ter( point_sm_ms( 5, 1 ), door.id() );
                sm.spawns.emplace_back( zombie, 1, point_sm_ms( 5, 5 ) );
                item quest( apple );
                quest.mission_id = 10;
                sm.get_items( point_sm_ms( 1, 3 ) ).insert( quest );
                item favorite( apple );
                favorite.is_favorite = true;
                sm.get_items( point_sm_ms( 1, 3 ) ).insert( favorite );
                const point_sm_ms cellar( 8, 8 );
                sm.set_ter( cellar + point::north, locked.id() );
                sm.set_ter( cellar + point::south, solid.id() );
                sm.set_ter( cellar + point::west, solid.id() );
                sm.set_ter( cellar + point::east, solid.id() );
                sm.get_items( cellar ).insert( item( apple ) );

                const result r = resolve( place, pos, parts, seed, days );
                CAPTURE( terrain, days, seed );
                REQUIRE( r.eligible == 20 );
                int remaining = 0;
                for( submap *block : parts ) {
                    for( int x = 1; x <= 5; ++x ) {
                        remaining += block->get_items( point_sm_ms( x, 3 ) ).size();
                    }
                }
                CHECK( remaining + r.removed == 22 );
                CHECK( sm.get_items( point_sm_ms( 1, 3 ) ).size() >= 2 );
                CHECK( sm.get_items( cellar ).size() == 1 );
                CHECK( sm.get_ter( cellar + point::north ) == locked.id() );
                CHECK( sm.spawns.size() == 1 );
                CHECK( ( sm.spawns.front().pos != point_sm_ms( 5, 5 ) ) == ( r.moved == 1 ) );
                CHECK( ( sm.get_ter( point_sm_ms( 4, 1 ) ) != window.id() ) == ( r.broken == 1 ) );
                CHECK( ( sm.get_ter( point_sm_ms( 5, 1 ) ) != door.id() ) == ( r.opened == 1 ) );
                if( r.removed ) {
                    CHECK( r.cargo.at( "apple" ) == r.removed );
                }
                const result &prev = previous[seed - 1];
                REQUIRE( prev.visits.size() <= r.visits.size() );
                CHECK( std::equal( prev.visits.begin(), prev.visits.end(), r.visits.begin() ) );
                previous[seed - 1] = r;
                total += r.removed;
                if( std::getenv( "CDDA_HISTORY_STATS" ) ) {
                    std::printf( "P3,%s,%u,%d,%zu,%d,%d,%d,%d,%d\n", terrain.c_str(), seed, days,
                                 r.visits.size(), r.eligible, r.removed, r.broken, r.opened, r.moved );
                }
            }
            if( days == 1 ) {
                CHECK( total == 0 );
            }
            CHECK( total >= last );
            if( days != 7 && days <= 1825 ) {
                CHECK( total > last );
            }
            last = total;
        }
        totals.push_back( last );
    }
    CHECK( totals[0] > totals[1] );
    CHECK( totals[1] > totals[2] );
}

TEST_CASE( "offscreen_facility_approaches", "[offscreen][history][perimeter]" )
{
    using namespace offscreen::history;
    restore_on_out_of_scope reset_time( calendar::turn );
    calendar::turn = calendar::start_of_cataclysm + 7300_days;
    const auto pos = get_avatar().pos_abs_omt() + point( 17, 0 );
    const auto road = pos + point::north;
    const auto original = overmap_buffer.ter( road );
    on_out_of_scope reset( [&]() {
        overmap_buffer.ter_set( road, original );
    } );
    overmap_buffer.ter_set( road, oter_str_id( "road_ew" ).id() );
    const ter_str_id grass( "t_grass" );
    const ter_str_id down( "t_stairs_down" );
    const ter_str_id locked( "t_door_locked" );
    const ter_str_id door( "t_door_c" );
    const itype_id apple( "apple" );
    const itype_id aspirin( "aspirin" );
    for( const std::string terrain : { "hospital_2", "mil_base_road_entrance", "lumbermill_0_0", "cave" } ) {
        offscreen::region::location loc;
        loc.pos = pos;
        loc.type = offscreen::region::classify( *oter_str_id( terrain == "cave" ? terrain : terrain +
                                               "_north" ).id() );
        const site place = offscreen::region::site_for( loc );
        CAPTURE( terrain, loc.type.guard );
        REQUIRE( place.kind == profile::perimeter );
        for( unsigned seed = 1; seed <= 32; ++seed ) {
            std::vector<std::array<int, 5>> previous;
            for( int days : { 1, 7, 30, 100, 180, 365, 730, 1095, 1825, 2190, 3650, 7300 } ) {
                auto blocks = std::make_unique<submap[]>( 4 );
                footprint parts{};
                for( int q = 0; q < 4; ++q ) {
                    parts[q] = &blocks[q];
                    blocks[q].set_all_ter( grass.id() );
                }
                const point_sm_ms entry( 4, 5 );
                const point_sm_ms supply( 1, 2 );
                const point_sm_ms inner( 4, 10 );
                auto &sm = blocks[0];
                sm.set_ter( entry, down.id() );
                sm.set_ter( point_sm_ms( 1, 4 ), locked.id() );
                sm.set_ter( point_sm_ms( 9, 4 ), door.id() );
                auto &pile = sm.get_items( supply );
                for( int n = 0; n < 6; ++n ) {
                    pile.insert( item( apple, calendar::start_of_cataclysm ) );
                }
                item mission( apple, calendar::start_of_cataclysm );
                mission.mission_id = 18;
                pile.insert( mission );
                pile.insert( item( aspirin, calendar::start_of_cataclysm ) );
                sm.get_items( inner ).insert( item( apple, calendar::start_of_cataclysm ) );
                const auto r = resolve( place, pos, parts, seed, days );
                CAPTURE( days, seed );
                CHECK( r.access == ( terrain == "cave" ? "exit" : "road" ) );
                CHECK( r.removed <= 3 );
                CHECK( pile.size() + r.removed == 8 );
                CHECK( std::count_if( pile.begin(), pile.end(), []( const item &it ) {
                    return it.mission_id == 18 || it.is_medication();
                } ) == 2 );
                CHECK( sm.get_items( inner ).size() == 1 );
                CHECK( sm.get_ter( entry ) == down.id() );
                CHECK( sm.get_ter( point_sm_ms( 1, 4 ) ) == locked.id() );
                CHECK( r.wear.size() <= 2 );
                CHECK( r.broken == 0 );
                CHECK( r.moved == 0 );
                if( !place.loot ) {
                    CHECK( r.removed + r.opened == 0 );
                } else if( !r.visits.empty() ) {
                    CHECK( r.removed > 0 );
                }
                REQUIRE( r.visits.size() >= previous.size() );
                CHECK( std::equal( previous.begin(), previous.end(), r.visits.begin() ) );
                previous = r.visits;
                if( std::getenv( "CDDA_HISTORY_STATS" ) ) {
                    std::printf( "P35,%s,%u,%d,%zu,%d,%d,%d,%d,%zu\n", terrain.c_str(), seed, days,
                                 r.visits.size(), r.eligible, r.removed, r.broken, r.opened, r.wear.size() );
                }
                if( days == 7300 && seed == 1 ) {
                    if( terrain == "cave" ) {
                        sm.set_ter( entry, grass.id() );
                        CHECK( resolve( place, pos, parts, seed, days ).access == "no_exit" );
                    } else {
                        overmap_buffer.ter_set( road, oter_str_id( "field" ).id() );
                        CHECK( resolve( place, pos, parts, seed, days ).access == "no_road" );
                        overmap_buffer.ter_set( road, oter_str_id( "road_ew" ).id() );
                    }
                }
            }
        }
    }
}

TEST_CASE( "offscreen_history_first_contact", "[offscreen][history]" )
{
    using namespace offscreen::history;
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    const auto snapshot = []() {
        std::stringstream data;
        JsonOut writer( data );
        offscreen::save( writer );
        return data.str();
    };
    const auto reload = []( const std::string &data ) {
        offscreen::clear();
        const JsonValue value = json_loader::from_string( data );
        offscreen::load( value.get_object() );
    };
    const std::string original = snapshot();
    offscreen::clear();
    const tripoint_abs_omt pos = project_to<coords::omt>( get_map().get_abs_sub() ) + point( 25, 0 );
    const auto origin = project_to<coords::sm>( pos );
    const oter_id terrain = overmap_buffer.ter( pos );
    overmap_buffer.ter_set( pos, oter_str_id( "house_01_north" ).id() );
    auto backup = std::make_unique<submap[]>( 4 );
    footprint parts{};
    for( int q = 0; q < 4; ++q ) {
        parts[q] = &remote_ground( origin + point( q % 2, q / 2 ) );
        backup[q] = std::move( *parts[q] );
        *parts[q] = submap();
        parts[q]->set_all_ter( dirt.id() );
        parts[q]->get_items( point_sm_ms( 5, 5 ) ).insert( item( itype_id( "apple" ) ) );
    }
    on_out_of_scope reset( [&]() {
        for( int q = 0; q < 4; ++q ) {
            *parts[q] = std::move( backup[q] );
        }
        overmap_buffer.ter_set( pos, terrain );
        reload( original );
    } );
    calendar::turn = calendar::start_of_cataclysm + 10_days;
    bool skip_arrival = false;
    SECTION( "unsaved preview does not create site history" ) {
        const std::string before = snapshot();
        // This standalone building does not require a city special's palette arguments.
        overmap_buffer.ter_set( pos, oter_str_id( "abandonedwarehouse_north" ).id() );
        smallmap preview;
        preview.generate( pos, calendar::turn, false );
        preview.delete_unmerged_submaps();
        CHECK( snapshot() == before );
        skip_arrival = true;
    }
    SECTION( "legacy map without a trusted generation stamp" ) {
        const std::string before = snapshot();
        arrive( pos );
        CHECK( snapshot() == before );
        skip_arrival = true;
    }
    std::string expected = "applied";
    int expected_days = 730;
    SECTION( "disabled interval is not counted as missing history" ) {
        remember( pos );
        {
            override_option disabled( "OFFSCREEN_SIMULATION", "false" );
            offscreen::sync_option();
            calendar::turn += 700_days;
        }
        offscreen::sync_option();
        expected_days = 30;
    }
    SECTION( "pre-generated, saved and restored" ) {
        remember( pos );
        reload( snapshot() );
    }
    SECTION( "generated on a late start" ) {
        calendar::turn += 720_days;
        remember( pos );
    }
    SECTION( "modified after generation" ) {
        remember( pos );
        parts[2]->get_items( point_sm_ms( 5, 5 ) ).insert( item( itype_id( "apple" ) ) );
        expected = "changed";
    }
    SECTION( "starting point" ) {
        remember( pos );
        protect_start( pos );
        expected = "start";
    }
    SECTION( "simulation disabled on first contact" ) {
        remember( pos );
        override_option disabled( "OFFSCREEN_SIMULATION", "false" );
        arrive( pos );
        expected = "disabled";
    }
    if( skip_arrival ) {
        return;
    }
    calendar::turn = calendar::start_of_cataclysm + 730_days;
    arrive( pos );
    const std::string once = snapshot();
    const JsonValue value = json_loader::from_string( once );
    JsonObject root = value.get_object();
    root.allow_omitted_members();
    JsonObject history = root.get_object( "history" );
    history.allow_omitted_members();
    JsonArray sites = history.get_array( "sites" );
    REQUIRE( sites.size() == 1 );
    JsonObject data = sites.get_object( 0 );
    data.allow_omitted_members();
    CHECK( data.get_string( "status" ) == expected );
    if( expected == "applied" ) {
        CHECK( data.get_int( "days" ) == expected_days );
        CHECK( data.get_int( "eligible" ) == 4 );
        const site place = identify( pos, "house_01", 0 );
        CHECK( data.get_array( "visits" ).size() == visit_days( place, g->get_seed(), expected_days ).size() );
    } else {
        CHECK( data.get_int( "removed" ) == 0 );
    }
    reload( once );
    calendar::turn += 1095_days;
    auto &stash = parts[3]->get_items( point_sm_ms( 1, 1 ) );
    stash.insert( item( itype_id( "apple" ) ) );
    remember( pos );
    arrive( pos );
    CHECK( snapshot() == once );
    CHECK( stash.size() == 1 );
}

TEST_CASE( "offscreen_regions_do_not_depend_on_player_or_load_order", "[offscreen][history]" )
{
    namespace region = offscreen::region;
    using region::partition;
    CHECK( partition( point_abs_omt( -1, -8 ), 8 ) == point_abs_omt( -1, -1 ) );
    CHECK( partition( point_abs_omt( -9, 8 ), 8 ) == point_abs_omt( -2, 1 ) );
    CHECK( partition( point_abs_omt( -33, 32 ), 32 ) == point_abs_omt( -2, 1 ) );
    CHECK( partition( point_abs_omt( 179, 180 ), 32 ) == point_abs_omt( 5, 5 ) );
    const size_t maps = overmap_buffer.loaded_overmaps().size();
    const auto missing = region::inspect( tripoint_abs_omt( -1700000, 770000, 0 ) );
    CHECK( missing.type.guard == "unloaded" );
    CHECK( overmap_buffer.loaded_overmaps().size() == maps );
    const auto grocery = region::classify( *oter_str_id( "s_grocery_north" ) );
    CHECK( grocery.source == "dda" );
    CHECK( grocery.method == "explicit" );
    CHECK( grocery.attributes.base == "grocery" );
    CHECK( grocery.attributes.activity == 80 );
    CHECK( grocery.guard.empty() );
    CHECK( region::classify( *oter_str_id( "forest" ) ).attributes.base == "forest" );
    CHECK_FALSE( region::classify( *oter_str_id( "forest" ) ).guard.empty() );
    const auto tower = region::classify( *oter_str_id( "fungal_tower" ) );
    CHECK( tower.attributes.anomaly == "fungal" );
    CHECK_FALSE( tower.guard.empty() );
    region::location example;
    example.pos = tripoint_abs_omt( 1, 1, 0 );
    example.type = grocery;
    example.type.attributes.activity = 0;
    example.type.attributes.loot = false;
    const auto site = region::site_for( example );
    CHECK_FALSE( site.loot );
    CHECK( offscreen::history::visit_days( site, 99, 1825 ).empty() );
    example.type.guard = "conflict";
    CHECK( region::site_for( example ).kind == offscreen::history::profile::none );
    const JsonValue invalid = json_loader::from_string(
                                  R"({"id":"bad_test","base_profile":"forest","terrain":["forest"],"properties":{"human_activity":101}})" );
    CHECK_THROWS( region::load( invalid.get_object(), "test_mod" ) );
}

TEST_CASE( "offscreen_mod_profile_precedence", "[.][history-mod]" )
{
    // Run with the test-only history_regression mod and desertpack.
    namespace region = offscreen::region;
    const oter_str_id shop( "history_test_shop_north" );
    const oter_str_id ruin( "history_test_ruin_north" );
    const oter_str_id conflict( "history_test_conflict_north" );
    REQUIRE( shop.is_valid() );
    REQUIRE( ruin.is_valid() );
    REQUIRE( conflict.is_valid() );
    const auto inherited = region::classify( *shop );
    CHECK( inherited.method == "inherited" );
    CHECK( inherited.source == "history_regression" );
    CHECK( inherited.attributes.base == "grocery" );
    const auto custom = region::classify( *ruin );
    CHECK( custom.method == "explicit" );
    CHECK( custom.attributes.base == "warehouse" );
    CHECK( custom.attributes.defense == 79 );
    CHECK( custom.attributes.activity == 9 );
    CHECK_FALSE( custom.attributes.loot );
    CHECK( custom.attributes.doors );
    CHECK( region::classify( *conflict ).guard == "conflict" );
    const auto forest = region::classify( *oter_str_id( "forest" ) );
    CHECK( forest.source == "desertpack" );
    CHECK_FALSE( forest.guard.empty() );
}
