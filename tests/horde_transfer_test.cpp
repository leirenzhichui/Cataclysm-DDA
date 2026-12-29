#include <sstream>
#include <string>
#include <utility>

#include "calendar.h"
#include "cata_catch.h"
#include "cata_scope_helpers.h"
#include "coordinates.h"
#include "creature_tracker.h"
#include "game.h"
#include "horde_simulation.h"
#include "json.h"
#include "json_loader.h"
#include "map.h"
#include "map_helpers.h"
#include "map_scale_constants.h"
#include "mongroup.h"
#include "monster.h"
#include "offscreen_events.h"
#include "omdata.h"
#include "options_helpers.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "point.h"
#include "type_id.h"

namespace
{
const mongroup_id GROUP_ZOMBIE( "GROUP_ZOMBIE" );
const mtype_id mon_zombie( "mon_zombie" );
const oter_str_id oter_field( "field" );
const ter_str_id ter_t_dirt( "t_dirt" );
const ter_str_id ter_t_rock( "t_rock" );
} // namespace

TEST_CASE( "ordinary_zombie_horde_cannot_wrap_into_opposite_edge", "[offscreen][horde_transfer]" )
{
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    override_option wandering( "WANDER_SPAWNS", "true" );
    clear_map();
    const point_abs_om owner = project_to<coords::om>( get_map().get_abs_sub().xy() );
    overmap &om = overmap_buffer.get( owner );
    const tripoint_om_sm edge( 0, 10, 0 );
    const tripoint_om_omt tile = project_to<coords::omt>( edge );
    const oter_id original = om.ter( tile );
    om.clear_mon_groups();
    restore_on_out_of_scope restore_monsters( std::move( om.monster_map ) );
    on_out_of_scope cleanup( [&]() {
        om.clear_mon_groups();
        om.ter_set( tile, original );
    } );
    om.ter_set( tile, oter_field.id() );
    const tripoint_abs_sm from = project_combine( owner, edge );
    mongroup group( GROUP_ZOMBIE, from, 0 );
    group.horde = true;
    group.monsters.emplace_back( mon_zombie );
    group.set_target( from.xy() + point::west );
    group.set_interest( 100 );
    om.debug_force_add_group( group );
    // Give the normal probabilistic movement code multiple chances, but keep
    // interest above the threshold at which it would choose another target.
    for( int i = 0; i < 64; ++i ) {
        overmap_buffer.move_hordes();
    }
    const auto groups = overmap_buffer.groups_at( from );
    REQUIRE( groups.size() == 1 );
    CHECK( groups.front()->interest == 36 );
    CHECK( groups.front()->abs_pos == from );
    CHECK( groups.front()->monsters.size() == 1 );
    CHECK( overmap_buffer.groups_at( from + point( OMAPX * 2 - 1, 0 ) ).empty() );
}

TEST_CASE( "zombie_horde_transfers_only_successful_placements", "[offscreen][horde_transfer]" )
{
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    clear_map();
    map &here = get_map();
    const tripoint_bub_ms first( SEEX * 3, SEEY * 3, 0 );
    const tripoint_abs_sm pos = project_to<coords::sm>( here.get_abs( first ) );
    overmap &om = overmap_buffer.get( project_to<coords::om>( pos.xy() ) );
    om.clear_mon_groups();
    restore_on_out_of_scope restore_monsters( std::move( om.monster_map ) );
    on_out_of_scope cleanup( [&]() {
        om.clear_mon_groups();
        clear_map();
    } );
    for( int x = 0; x < SEEX; ++x ) {
        for( int y = 0; y < SEEY; ++y ) {
            here.ter_set( first + point( x, y ), ter_t_rock.id() );
        }
    }
    const auto open_square = [&]( const tripoint_bub_ms &p ) {
        here.ter_set( p, ter_t_dirt.id() );
        here.build_map_cache( 0, true );
        here.spawn_monsters( true );
    };
    mongroup seed( GROUP_ZOMBIE, pos, 0 );
    seed.horde = true;
    SECTION( "partial handoff, save, reload, retry, and a stale legacy budget" ) {
        seed.population = 10;
        seed.monsters.emplace_back( mon_zombie );
        seed.monsters.emplace_back( mon_zombie );
        const std::string one = offscreen::identity( seed.monsters.front() );
        const std::string two = offscreen::identity( seed.monsters.back() );
        REQUIRE( one != two );
        om.debug_force_add_group( seed );
        open_square( first );
        monster *a = get_creature_tracker().creature_at<monster>( first );
        REQUIRE( a );
        CHECK( offscreen::identity( *a ) == one );
        const auto groups = overmap_buffer.groups_at( pos );
        REQUIRE( groups.size() == 1 );
        mongroup &waiting = *groups.front();
        CHECK( waiting.population == 0 );
        REQUIRE( waiting.monsters.size() == 1 );
        CHECK( offscreen::identity( waiting.monsters.front() ) == two );
        std::ostringstream saved;
        JsonOut out( saved );
        waiting.serialize( out );
        mongroup restored;
        const JsonValue value = json_loader::from_string( saved.str() );
        restored.deserialize( value.get_object() );
        waiting = std::move( restored );
        here.spawn_monsters( true );
        REQUIRE( waiting.monsters.size() == 1 );
        CHECK( offscreen::identity( waiting.monsters.front() ) == two );
        const tripoint_bub_ms second = first + point::east;
        open_square( second );
        CHECK( waiting.empty() );
        here.spawn_monsters( true );
        monster *b = get_creature_tracker().creature_at<monster>( second );
        REQUIRE( b );
        CHECK( offscreen::identity( *b ) == two );
        CHECK( get_creature_tracker().creature_at<monster>( first ) == a );
        CHECK( overmap_buffer.groups_at( pos ).empty() );
    }
    SECTION( "blocked spawn preserves budget and a partial conversion cannot roll it twice" ) {
        seed.population = 40;
        om.debug_force_add_group( seed );
        here.spawn_monsters( true );
        const auto groups = overmap_buffer.groups_at( pos );
        REQUIRE( groups.size() == 1 );
        mongroup &waiting = *groups.front();
        CHECK( waiting.population == seed.population );
        CHECK( waiting.monsters.empty() );
        open_square( first );
        REQUIRE( waiting.population == 0 );
        const size_t remaining = waiting.monsters.size();
        REQUIRE( remaining > 0 );
        const size_t arrived = get_creature_tracker().creature_at<monster>( first ) ? 1 : 0;
        open_square( first + point::east );
        const size_t now = ( get_creature_tracker().creature_at<monster>( first ) ? 1 : 0 ) +
                           ( get_creature_tracker().creature_at<monster>( first + point::east ) ? 1 : 0 );
        CHECK( waiting.population == 0 );
        CHECK( waiting.monsters.size() + now == remaining + arrived );
    }
}

TEST_CASE( "independent_zombie_waits_for_occupied_tile_before_return", "[offscreen][horde_transfer]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    clear_map();
    const tripoint_bub_ms p( 45, 45, 0 );
    const tripoint_abs_ms abs = get_map().get_abs( p );
    overmap &om = overmap_buffer.get( project_to<coords::om>( abs.xy() ) );
    restore_on_out_of_scope restore_monsters( std::move( om.monster_map ) );
    restore_on_out_of_scope restore_schedule( std::move( om.offscreen_updates ) );
    on_out_of_scope cleanup( []() {
        clear_creatures();
    } );
    monster walker( mon_zombie );
    walker.spawn( abs );
    walker.set_dest( abs + point::east );
    const std::string id = offscreen::identity( walker );
    overmap_buffer.despawn_monster( walker );
    REQUIRE( g->place_critter_at( mon_zombie, p ) );
    for( int i = 0; i < 2; ++i ) {
        overmap_buffer.spawn_monster( walker.pos_abs_sm(), false );
        REQUIRE( om.monster_map.size() == 1 );
        CHECK( offscreen::identity( om.monster_map.begin()->second ) == id );
    }
    clear_creatures();
    bool pursuing = true;
    SECTION( "immediate return retains the known target" ) {
        calendar::turn += 15_seconds;
    }
    SECTION( "a stale target is forgotten on return" ) {
        calendar::turn += 10_minutes;
        pursuing = false;
    }
    overmap_buffer.spawn_monster( walker.pos_abs_sm(), false );
    CHECK( om.monster_map.empty() );
    monster *returned = get_creature_tracker().creature_at<monster>( p );
    REQUIRE( returned );
    CHECK( offscreen::identity( *returned ) == id );
    CHECK( horde_simulation::age_seconds( *returned ) == -1 );
    CHECK( returned->has_dest() == pursuing );
    if( pursuing ) {
        CHECK( returned->get_dest() == walker.get_dest() );
    }
    overmap_buffer.spawn_monster( walker.pos_abs_sm(), false );
    CHECK( get_creature_tracker().creature_at<monster>( p ) == returned );
}
