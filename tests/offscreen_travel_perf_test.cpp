#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <string>
#include <vector>

#include "avatar.h"
#include "avatar_action.h"
#include "calendar.h"
#include "cata_catch.h"
#include "cata_scope_helpers.h"
#include "coordinates.h"
#include "map.h"
#include "map_helpers.h"
#include "map_scale_constants.h"
#include "offscreen_events.h"
#include "options_helpers.h"
#include "overmapbuffer.h"
#include "player_helpers.h"
#include "point.h"
#include "simulation_performance.h"
#include "type_id.h"
#include "units.h"
#include "vehicle.h"

namespace
{
void print_series( std::vector<double> values )
{
    std::sort( values.begin(), values.end() );
    std::printf( ",%.4f,%.4f,%.4f",
                 std::accumulate( values.begin(), values.end(), 0.0 ) / values.size(),
                 values[( values.size() * 95 + 99 ) / 100 - 1], values.back() );
}

// Engine travel only: no rendering, input wait or unrelated monster AI.
// Print measurements rather than asserting wall times on shared machines.
struct measurements {
    std::vector<double> total;
    std::vector<double> sim;
    std::vector<double> maps;
    std::array<std::vector<double>, 9> details;
    int shifts = 0;
    int reads = 0;
    int hits = 0;
    int generations = 0;
    int tiles = 0;
    double speed = 0;

    void add( const simulation_performance::result &r, int distance, double kmh = 0 ) {
        const std::array<double, 9> parts = {
            r.io_ms, r.gen_ms, r.cache_ms, r.vision_ms, r.spawn_ms,
            r.vehicle_ms, r.ai_ms, r.render_ms, r.rest_ms
        };
        const double sum = std::accumulate( parts.begin(), parts.end(), r.sim_ms + r.map_ms );
        REQUIRE( std::abs( sum - r.total_ms ) < 0.001 );
        REQUIRE( r.sim_ms >= 0 );
        REQUIRE( r.map_ms >= 0 );
        REQUIRE( *std::min_element( parts.begin(), parts.end() ) >= 0 );
        for( size_t i = 0; i < parts.size(); ++i ) {
            details[i].push_back( parts[i] );
        }
        reads += r.io_reads;
        hits += r.io_hits;
        generations += r.generations;
        total.push_back( r.total_ms );
        sim.push_back( r.sim_ms );
        maps.push_back( r.map_ms );
        shifts += r.shifts;
        tiles += distance;
        speed += kmh;
    }

    void print( bool enabled, const char *name ) const {
        REQUIRE_FALSE( total.empty() );
        std::printf( "TRAVEL,%s,%s,%zu,%d,%d,%.2f", enabled ? "on" : "off",
                     name, total.size(), shifts, tiles, speed / total.size() );
        print_series( total );
        print_series( sim );
        print_series( maps );
        // Keep the original series consumable by pre-existing benchmark tools.
        std::printf( "\nTRAVEL_DETAIL,%s,%s,%zu,%d,%d,%d", enabled ? "on" : "off", name,
                     total.size(), reads, hits, generations );
        for( const auto &series : details ) {
            print_series( series );
        }
        std::printf( "\n" );
        std::fflush( stdout );
    }
};

void advance_clock( const avatar &driver )
{
    calendar::turn += 1_seconds;
    offscreen::sync_option();
    if( calendar::once_every( 30_seconds ) ) {
        overmap_buffer.process_offscreen( driver.pos_abs() );
    }
}

void walk_track( avatar &driver, map &here, bool enabled, bool reverse )
{
    const int leg = reverse ? 1 : 2 * SEEX;
    const int legs = reverse ? 100 : 50;
    measurements all;
    measurements crossings;
    for( int i = 0; i < legs; ++i ) {
        const tripoint_rel_ms dir = i % 2 ? tripoint_rel_ms::west : tripoint_rel_ms::east;
        for( int j = 0; j < leg; ++j ) {
            const tripoint_abs_ms before = driver.pos_abs();
            const auto origin = here.get_abs_sub();
            driver.set_moves( 100 );
            simulation_performance::sample sample( "walk" );
            advance_clock( driver );
            const bool moved = avatar_action::move( driver, here, dir );
            const auto r = sample.finish();
            REQUIRE( moved );
            REQUIRE( driver.pos_abs() == before + dir );
            REQUIRE( r.shifts == std::abs( here.get_abs_sub().x() - origin.x() ) );
            all.add( r, 1 );
            if( r.shifts ) {
                crossings.add( r, 1 );
            }
        }
    }
    REQUIRE( all.shifts == 100 );
    all.print( enabled, reverse ? "reverse" : "walk" );
    if( !reverse ) {
        crossings.print( enabled, "walk_shift" );
    }
}

void drive_track( avatar &driver, map &here, bool enabled, int kmh )
{
    measurements all;
    // Independent one-second passes, alternating direction. Start each
    // pass at the previous endpoint with a fresh, fully fueled car.
    // Exclude car placement, boarding and teardown from measurements.
    for( int i = 0; i < 20; ++i ) {
        const auto before = driver.pos_abs();
        const auto origin = here.get_abs_sub();
        const bool east = i % 2 == 0;
        vehicle *car = here.add_vehicle( vproto_id( "car" ), driver.pos_bub( here ),
                                         east ? 0_degrees : 180_degrees, 100, 0 );
        REQUIRE( car != nullptr );
        here.board_vehicle( driver.pos_bub( here ), &driver );
        REQUIRE( driver.in_vehicle );
        driver.controlling_vehicle = true;
        REQUIRE( car->player_in_control( here, driver ) );
        car->engine_on = true;
        car->velocity = mps_to_vmiph( kmh / 3.6 );
        car->cruise_velocity = car->velocity;
        simulation_performance::sample sample( "drive" );
        advance_clock( driver );
        here.vehmove();
        const auto r = sample.finish();
        const int distance = ( driver.pos_abs().x() - before.x() ) * ( east ? 1 : -1 );
        const double actual = vmiph_to_mps( car->velocity ) * 3.6;
        CAPTURE( kmh, actual, distance );
        REQUIRE( driver.in_vehicle );
        REQUIRE_FALSE( car->skidding );
        REQUIRE( driver.pos_abs().y() == before.y() );
        REQUIRE( distance > 0 );
        REQUIRE( std::abs( actual - kmh ) < 0.05 * kmh );
        REQUIRE( r.shifts == std::abs( here.get_abs_sub().x() - origin.x() ) );
        all.add( r, distance, actual );
        here.unboard_vehicle( driver.pos_bub( here ) );
        here.destroy_vehicle( car );
    }
    REQUIRE( all.shifts > 0 );
    all.print( enabled, ( "drive_" + std::to_string( kmh ) ).c_str() );
}
} // namespace

TEST_CASE( "nested_action_timings_account_for_each_interval_once", "[offscreen][performance][nogame]" )
{
    using namespace simulation_performance;
    REQUIRE_FALSE( measuring() );
    submap_hit(); // Outside an action there must be no counter to charge.
    sample action( "drive" );
    {
        const scope move( phase::vehicle );
        const scope update( phase::map_update );
        for( int i = 0; i < 3; ++i ) {
            const scope shift( phase::map_shift );
            const scope animal( phase::animal );
            submap_hit();
            {
                const scope file( phase::io );
                const scope generator( phase::generation );
                submap_hit();
            }
            const scope cache( phase::cache );
        }
        const scope sight( phase::vision );
    }
    {
        const scope load( phase::map_load );
        const scope spawn( phase::spawn );
        const scope creature( phase::ai );
        const scope redraw( phase::render );
    }
    const auto r = action.finish();
    CHECK_FALSE( measuring() );
    CHECK( r.shifts == 3 );
    CHECK( r.loads == 1 );
    CHECK( r.io_hits == 6 );
    CHECK( r.io_reads == 3 );
    CHECK( r.generations == 3 );
    // No minimum duration: a short phase can take less than one clock tick.
    const double accounted = r.sim_ms + r.map_ms + r.io_ms + r.gen_ms + r.cache_ms +
                             r.vision_ms + r.spawn_ms + r.vehicle_ms + r.ai_ms + r.render_ms + r.rest_ms;
    CHECK( std::abs( accounted - r.total_ms ) < 1e-6 );
    sample next( "walk" );
    const auto fresh = next.finish();
    CHECK( fresh.io_reads + fresh.io_hits + fresh.generations + fresh.loads + fresh.shifts == 0 );
    CHECK( fresh.rest_ms == fresh.total_ms );
}

TEST_CASE( "offscreen_travel_performance", "[.][travel_perf]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    map &here = get_map();
    avatar &driver = get_avatar();
    clear_map();
    clear_avatar();
    build_test_map( ter_id( "t_pavement" ) );
    const tripoint_bub_ms edge( HALF_MAPSIZE_X + SEEX - 1, HALF_MAPSIZE_Y + SEEY / 2, 0 );
    driver.setpos( here, edge );
    const tripoint_abs_ms start = driver.pos_abs();
    const auto origin = here.get_abs_sub();
    // Pre-fill the eastern edge including the sibling submaps checked
    // by loadn(). Keep first-visit map generation out of warm travel data.
    const ter_str_id pavement( "t_pavement" );
    const ter_str_id rock( "t_rock" );
    const ter_str_id air( "t_open_air" );
    for( int x = MAPSIZE; x <= MAPSIZE + 3; ++x ) {
        for( int y = -1; y <= MAPSIZE; ++y ) {
            for( int z = -OVERMAP_DEPTH; z <= OVERMAP_HEIGHT; ++z ) {
                generate_uniform( origin + tripoint( x, y, z ), z < 0 ? rock : z > 0 ? air : pavement );
            }
        }
    }
    std::printf( "TRAVEL,mode,path,samples,shifts,tiles,kmh,total_mean,total_p95,total_max,"
                 "sim_mean,sim_p95,sim_max,map_mean,map_p95,map_max\n" );
    std::printf( "TRAVEL_DETAIL,mode,path,samples,io_reads,io_hits,generations" );
    for( const char *field : {
             "io", "gen", "cache", "vision", "spawn", "vehicle", "ai", "render", "rest"
         } ) {
        std::printf( ",%s_mean,%s_p95,%s_max", field, field, field );
    }
    std::printf( "\n" );
    for( bool enabled : { false, true } ) {
        override_option simulation( "OFFSCREEN_SIMULATION", enabled ? "true" : "false" );
        override_option needs( "OFFSCREEN_ANIMAL_NEEDS", "true" );
        walk_track( driver, here, enabled, false );
        walk_track( driver, here, enabled, true );
        for( int kmh : { 60, 120, 180 } ) {
            drive_track( driver, here, enabled, kmh );
            REQUIRE( driver.pos_abs() == start );
            REQUIRE( here.get_abs_sub() == origin );
        }
    }
    clear_map();
    clear_avatar();
}
