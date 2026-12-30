#include <algorithm>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>

#include "calendar.h"
#include "cata_catch.h"
#include "cata_scope_helpers.h"
#include "city.h"
#include "coordinates.h"
#include "horde_region.h"
#include "horde_simulation.h"
#include "json.h"
#include "json_loader.h"
#include "map.h"
#include "map_helpers.h"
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
std::string saved_regions()
{
    std::ostringstream buffer;
    JsonOut out( buffer );
    out.start_object();
    horde_region::save( out );
    out.end_object();
    return buffer.str();
}

JsonObject sample( const tripoint_abs_ms &where )
{
    std::ostringstream buffer;
    JsonOut out( buffer );
    out.start_object();
    horde_region::write( out, where, true );
    out.end_object();
    JsonObject data = json_loader::from_string( buffer.str() ).get_object().get_object( "horde" );
    data.allow_omitted_members();
    return data;
}
} // namespace

TEST_CASE( "horde_regions_are_aligned_on_both_sides_of_zero", "[offscreen][horde_region]" )
{
    using pos = tripoint_abs_ms;
    CHECK( horde_region::origin( pos( -1, 95, 0 ) ) == pos( -96, 0, 0 ) );
    CHECK( horde_region::origin( pos( -96, 96, 0 ) ) == pos( -96, 96, 0 ) );
    CHECK( horde_region::origin( pos( -97, -97, 0 ) ) == pos( -192, -192, 0 ) );
    const size_t before = overmap_buffer.loaded_overmaps().size();
    const pos remote( 23000000, -23000000, 0 );
    CHECK_FALSE( sample( remote ).get_bool( "available" ) );
    CHECK_FALSE( horde_region::start( remote ) );
    CHECK( overmap_buffer.loaded_overmaps().size() == before );
}

TEST_CASE( "zombie_recovery_clock_and_caps", "[offscreen][horde_region]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    override_option density( "SPAWN_DENSITY", "1.0" );
    override_option normal( "ZOMBIE_RECOVERY_RATE", "1.0" );
    clear_map();
    const auto key = horde_region::origin( get_map().get_abs( tripoint_bub_ms( 25, 25, 0 ) ) );
    const auto base = project_to<coords::omt>( key );
    overmap &om = overmap_buffer.get( project_to<coords::om>( base.xy() ) );
    const std::string original = saved_regions();
    restore_on_out_of_scope keep( std::move( om.monster_map ) );
    om.clear_mon_groups();
    horde_region::clear();
    std::map<tripoint_om_omt, oter_id> terrain;
    on_out_of_scope cleanup( [&]() {
        for( const auto &[at, id] : terrain ) {
            om.ter_set( at, id );
        }
        om.clear_mon_groups();
        horde_region::load( json_loader::from_string( original ).get_object() );
    } );
    const auto set_area = [&]( const std::string &type ) {
        for( int i = 0; i < 16; ++i ) {
            const auto at = project_remain<coords::om>( base + point( i % 4, i / 4 ) ).remainder_tripoint;
            terrain.emplace( at, om.ter( at ) );
            om.ter_set( at, oter_str_id( type ).id() );
        }
        horde_region::clear();
        horde_region::visit( key );
    };
    set_area( "field" );
    REQUIRE( sample( key ).get_int( "recovery_limit" ) == 3 );
    CHECK( sample( key ).get_int( "recovery_grace" ) == 86400 );
    calendar::turn += 1_days;
    CHECK( sample( key ).get_int( "recovery_next" ) == 15 * 86400 );
    SECTION( "polling cannot spend arrivals, saves retain credit, deaths reset it" ) {
        calendar::turn += 15_days;
        CHECK( sample( key ).get_int( "recovery_pending" ) == 1 );
        const std::string before = saved_regions();
        CHECK( sample( key ).get_int( "total" ) == 0 );
        CHECK( before == saved_regions() );
        horde_region::load( json_loader::from_string( before ).get_object() );
        CHECK( sample( key ).get_int( "recovery_pending" ) == 1 );
        monster zombie( mtype_id( "mon_zombie" ) );
        zombie.spawn( key );
        horde_region::death( zombie );
        CHECK( sample( key ).get_int( "recovery_pending" ) == 0 );
        CHECK( sample( key ).get_int( "recovery_grace" ) == 86400 );
        // 50 default years fit in the signed turn counter.
        calendar::turn += 18200_days;
        CHECK( sample( key ).get_int( "recovery_pending" ) == 3 );
    }
    SECTION( "disabled years are skipped and a new rate applies prospectively" ) {
        {
            override_option off( "ZOMBIE_RECOVERY_RATE", "0" );
            horde_region::sync_rate();
            calendar::turn += 3640_days;
            CHECK( sample( key ).get_string( "recovery_status" ) == "disabled" );
        }
        override_option doubled( "ZOMBIE_RECOVERY_RATE", "2" );
        horde_region::sync_rate();
        CHECK( sample( key ).get_int( "recovery_pending" ) == 0 );
        calendar::turn += 180_hours;
        CHECK( sample( key ).get_int( "recovery_pending" ) == 1 );
    }
    SECTION( "an unspent budget has priority" ) {
        mongroup group( mongroup_id( "GROUP_ZOMBIE" ), project_to<coords::sm>( key ), 2 );
        group.horde = true;
        om.debug_force_add_group( group );
        calendar::turn += 3640_days;
        CHECK( sample( key ).get_string( "recovery_status" ) == "budget" );
        CHECK( sample( key ).get_int( "recovery_pending" ) == 0 );
    }
    SECTION( "commercial, industrial and rural regions have independent caps" ) {
        restore_on_out_of_scope cities( std::move( om.cities ) );
        for( const auto &[name, cap] : std::map<std::string, int>{
            { "s_grocery_north", 50 }, { "warehouse_north", 20 }, { "farm_2_north", 8 }
        } ) {
            CAPTURE( name );
            REQUIRE( oter_str_id( name ).is_valid() );
            set_area( name );
            calendar::turn += 364_days;
            CHECK( sample( key ).get_int( "recovery_limit" ) == cap );
            CHECK( sample( key ).get_int( "recovery_pending" ) == cap );
        }
    }
    SECTION( "forest and protected terrain have different long term limits" ) {
        set_area( "forest" );
        calendar::turn += 3640_days;
        CHECK( sample( key ).get_int( "recovery_pending" ) == 2 );
        set_area( "river_center" );
        calendar::turn += 3640_days;
        CHECK( sample( key ).get_int( "recovery_limit" ) == 0 );
        CHECK( sample( key ).get_int( "recovery_pending" ) == 0 );
    }
}

TEST_CASE( "returning_zombies_redistribute_only_on_connected_exterior", "[offscreen][horde_region]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    clear_map_and_put_player_underground();
    map &here = get_map();
    const auto key = horde_region::origin( here.get_abs( tripoint_bub_ms( 66, 66, 0 ) ) );
    const auto base = project_to<coords::omt>( key );
    overmap &om = overmap_buffer.get( project_to<coords::om>( key.xy() ) );
    const std::string original = saved_regions();
    restore_on_out_of_scope keep( std::move( om.monster_map ) );
    om.clear_mon_groups();
    horde_region::clear();
    std::map<tripoint_om_omt, oter_id> terrain;
    on_out_of_scope cleanup( [&]() {
        for( const auto &[at, id] : terrain ) {
            om.ter_set( at, id );
        }
        horde_region::load( json_loader::from_string( original ).get_object() );
        clear_map();
    } );
    for( int i = 0; i < 16; ++i ) {
        const auto at = project_remain<coords::om>( base + point( i % 4, i / 4 ) ).remainder_tripoint;
        terrain.emplace( at, om.ter( at ) );
        om.ter_set( at, oter_str_id( "field" ).id() );
    }
    const auto start = here.get_bub( key );
    const tripoint_bub_ms corner( std::max( 0, start.x() ), std::max( 0, start.y() ), 0 );
    // Leave outdoor grass inside a sealed wall too. An outdoors flag alone
    // must not permit moving into or out of the enclosure.
    const auto room = corner + point( 28, 28 );
    for( int x = -6; x <= 6; ++x ) {
        for( int y = -6; y <= 6; ++y ) {
            if( std::max( std::abs( x ), std::abs( y ) ) == 6 ) {
                here.ter_set( room + point( x, y ), ter_str_id( "t_rock" ).id() );
            }
        }
    }
    here.build_map_cache( 0, true );
    std::map<std::string, tripoint_abs_ms> before;
    for( int i = 0; i < 34; ++i ) {
        monster mon( mtype_id( "mon_zombie" ) );
        mon.spawn( here.get_abs( i == 0 ? room : corner + point( 4 + i % 8, 4 + i / 8 ) ) );
        mon.set_hp( 29 );
        horde_simulation::depart( mon );
        horde_simulation::mark_open( mon, true );
        if( i == 1 ) {
            mon.friendly = 1;
        }
        before.emplace( offscreen::identity( mon ), mon.pos_abs() );
        om.monster_map.emplace( project_remain<coords::om>( mon.pos_abs_sm() ).remainder_tripoint, mon );
    }
    REQUIRE( horde_region::start( key ) );
    calendar::turn += 29_minutes;
    horde_region::redistribute();
    for( auto &entry : om.monster_map ) {
        CHECK( before.at( offscreen::identity( entry.second ) ) == entry.second.pos_abs() );
    }
    const auto initial = om.monster_map;
    calendar::turn += 12012_days;
    std::map<std::string, tripoint_abs_ms> first;
    for( int pass = 0; pass < 2; ++pass ) {
        om.monster_map = initial;
        horde_region::redistribute();
        std::set<tripoint_abs_ms> occupied;
        int relocated = 0;
        for( auto &[bucket, mon] : om.monster_map ) {
            const auto id = offscreen::identity( mon );
            const auto pos = mon.pos_abs();
            CHECK( bucket == project_remain<coords::om>( mon.pos_abs_sm() ).remainder_tripoint );
            CHECK( mon.get_hp() == 29 );
            CHECK( occupied.insert( pos ).second );
            CHECK( horde_region::origin( pos ) == key );
            if( before.at( id ) == here.get_abs( room ) || mon.friendly ) {
                CHECK( pos == before.at( id ) );
            } else {
                CHECK( square_dist( here.get_bub( pos ), room ) > 6 );
                relocated += pos != before.at( id );
            }
            if( pass ) {
                CHECK( first.at( id ) == pos );
            } else {
                first.emplace( id, pos );
            }
        }
        CHECK( occupied.size() == before.size() );
        CHECK( relocated > 15 );
        const std::string once = saved_regions();
        horde_region::redistribute();
        CHECK( saved_regions() == once );
        const auto after = sample( key );
        CHECK( after.get_int( "changed_cells" ) > 0 );
        CHECK( after.get_int( "balance" ) == 0 );
        CHECK( after.get_int( "duplicates" ) == 0 );
        CHECK( after.get_int( "budget_balance" ) == 0 );
    }
    const std::string saved = saved_regions();
    horde_region::load( json_loader::from_string( saved ).get_object() );
    CHECK( saved_regions() == saved );
}

TEST_CASE( "horde_regions_separate_members_from_spawn_budget", "[offscreen][horde_region]" )
{
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    clear_map();
    const tripoint_abs_ms key = horde_region::origin( get_map().get_abs( tripoint_bub_ms( 25, 25, 0 ) ) );
    const tripoint_abs_sm base = project_to<coords::sm>( key );
    overmap &om = overmap_buffer.get( project_to<coords::om>( base.xy() ) );
    const std::string original = saved_regions();
    horde_region::clear();
    om.clear_mon_groups();
    restore_on_out_of_scope keep( std::move( om.monster_map ) );
    on_out_of_scope cleanup( [&]() {
        om.clear_mon_groups();
        horde_region::load( json_loader::from_string( original ).get_object() );
    } );
    const mtype_id zombie( "mon_zombie" );
    mongroup group( mongroup_id( "GROUP_ZOMBIE" ), base, 10 );
    group.horde = true;
    om.debug_force_add_group( group );
    group.abs_pos += point::east;
    group.monsters.emplace_back( zombie );
    // A legacy count and explicit members must never both count.
    om.debug_force_add_group( group );
    monster mon( zombie );
    mon.spawn( key );
    mon.set_value( "__offscreen_identity", std::string( "test-z" ) );
    const tripoint_om_sm local = project_remain<coords::om>( base ).remainder_tripoint;
    om.monster_map.emplace( local, mon );
    horde_region::visit( key );
    REQUIRE( horde_region::start( key ) );
    const JsonObject before = sample( key );
    CHECK( before.get_int( "budget" ) == 10 );
    CHECK( before.get_int( "members" ) == 1 );
    CHECK( before.get_int( "stored" ) == 1 );
    CHECK( before.get_int( "total" ) == 2 );
    CHECK( before.get_int( "groups" ) == 2 );
    CHECK( before.get_int( "initial_total" ) == 2 );
    CHECK( before.get_int( "initial_budget" ) == 10 );
    CHECK( before.get_int( "identified" ) == 1 );
    CHECK( before.get_int( "duplicates" ) == 0 );
    CHECK( before.get_int( "balance" ) == 0 );
    CHECK( before.get_int( "budget_balance" ) == 0 );

    SECTION( "duplicate identity and unaccounted additions are visible" ) {
        om.monster_map.emplace( local, mon );
        const JsonObject after = sample( key );
        CHECK( after.get_int( "duplicates" ) == 1 );
        CHECK( after.get_int( "balance" ) == 1 );
    }

    SECTION( "generated pack size differs from budget, deaths survive save and reload" ) {
        auto groups = overmap_buffer.groups_at( base );
        REQUIRE( groups.size() == 1 );
        mongroup &pending = *groups.front();
        pending.population = 0;
        pending.monsters.emplace_back( zombie );
        pending.monsters.emplace_back( zombie );
        horde_region::converted( pending, 10, 2 );
        horde_region::death( mon );
        om.monster_map.erase( local );
        horde_region::visit( key );
        const JsonObject after = sample( key );
        CHECK( after.get_int( "initial_total" ) == 2 );
        CHECK( after.get_float( "clearance" ) == 25.0 );
        CHECK( after.get_int( "spent" ) == 10 );
        CHECK( after.get_int( "realized" ) == 2 );
        CHECK( after.get_int( "deaths" ) == 1 );
        CHECK( after.get_int( "total" ) == 3 );
        CHECK( after.get_int( "balance" ) == 0 );
        CHECK( after.get_int( "budget_balance" ) == 0 );
        const std::string archive = saved_regions();
        horde_region::load( json_loader::from_string( archive ).get_object() );
        CHECK( saved_regions() == archive );
        CHECK_FALSE( sample( key ).get_bool( "locked" ) );
        horde_region::load( json_loader::from_string( "{}" ).get_object() );
        CHECK( sample( key ).get_int( "spent" ) == 0 );
    }

    SECTION( "crossing a region boundary is a transfer, not a death" ) {
        const auto dest = key + point( 96, 0 );
        mon.spawn( dest );
        om.monster_map.erase( local );
        horde_region::moved( mon, key );
        CHECK( sample( dest ).get_int( "incoming" ) == 1 );
        const JsonObject source = sample( key );
        CHECK( source.get_int( "outgoing" ) == 1 );
        CHECK( source.get_int( "moves" ) == 1 );
        CHECK( source.get_int( "deaths" ) == 0 );
        CHECK( source.get_float( "clearance" ) == 0.0 );
        CHECK( source.get_int( "balance" ) == 0 );
    }
}
