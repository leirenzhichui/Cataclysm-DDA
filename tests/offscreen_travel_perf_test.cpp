#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <memory>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "avatar.h"
#include "avatar_action.h"
#include "calendar.h"
#include "cata_catch.h"
#include "cata_scope_helpers.h"
#include "coordinates.h"
#include "level_cache.h"
#include "map.h"
#include "map_helpers.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "offscreen_events.h"
#include "options_helpers.h"
#include "overmapbuffer.h"
#include "player_helpers.h"
#include "point.h"
#include "simulation_performance.h"
#include "submap.h"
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

TEST_CASE( "directional_prefetch_stays_speculative", "[offscreen][performance]" )
{
    on_out_of_scope cleanup( []() {
        MAPBUFFER.cancel_prefetch();
    } );
    MAPBUFFER.cancel_prefetch();
    const auto before = MAPBUFFER.prefetch_stats();
    const auto count = std::distance( MAPBUFFER.begin(), MAPBUFFER.end() );
    const auto overmaps = overmap_buffer.loaded_overmaps().size();
    const time_point now = calendar::turn;
    // An isolated even origin and four-submap side give two quads per
    // two rows, including west of the origin. No corresponding world exists.
    const tripoint_abs_sm origin( -400000, -400000, 0 );
    const std::array<int, 5> speeds = { 0, 20, 60, 120, 180 };
    const std::array<int, 5> depths = { 2, 4, 6, 10, 14 };
    for( size_t n = 0; n < speeds.size(); ++n ) {
        CAPTURE( speeds[n] );
        MAPBUFFER.plan_prefetch( origin, 4, point_rel_sm( -1, 0 ), speeds[n] );
        CHECK( MAPBUFFER.prefetch_stats().pending == depths[n] );
    }
    // Turning replaces the old queue. An idle slice may inspect one quad
    // but must not deserialize, materialize a submap or touch the clock.
    MAPBUFFER.plan_prefetch( origin, 4, point_rel_sm( 1, 0 ), 0 );
    CHECK( MAPBUFFER.prefetch_stats().pending == 2 );
    REQUIRE( MAPBUFFER.prefetch_idle() );
    CHECK( MAPBUFFER.prefetch_stats().pending == 1 );
    CHECK( MAPBUFFER.prefetch_stats().probes == before.probes + 1 );
    CHECK( MAPBUFFER.prefetch_stats().prepared == before.prepared );
    MAPBUFFER.cancel_prefetch();
    CHECK_FALSE( MAPBUFFER.prefetch_idle() );
    CHECK( calendar::turn == now );
    CHECK( std::distance( MAPBUFFER.begin(), MAPBUFFER.end() ) == count );
    CHECK( overmap_buffer.loaded_overmaps().size() == overmaps );
}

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
            {
                const scope fov( phase::fov );
                const scope cast( phase::fov_cast );
            }
            {
                const scope lighting( phase::lighting );
                const scope sunlight( phase::sunlight );
            }
            const scope visible( phase::visibility );
            const scope lower( phase::visibility );
        }
        const scope sight( phase::vision );
    }
    {
        const scope load( phase::map_load );
        const scope spawn( phase::spawn );
        const scope creature( phase::ai );
        const scope redraw( phase::render );
        {
            const scope draw( phase::tiles );
            const scope prepare( phase::memory_prepare );
            const scope scan( phase::memory_scan );
        }
        {
            const scope deferred( phase::memory_deferred );
        }
        const scope present( phase::present );
    }
    const auto r = action.finish();
    CHECK_FALSE( measuring() );
    CHECK( r.shifts == 3 );
    CHECK( r.loads == 1 );
    CHECK( r.io_hits == 6 );
    CHECK( r.io_reads == 3 );
    CHECK( r.generations == 3 );
    CHECK( r.fov_calls == 3 );
    CHECK( r.visibility_layers == 6 );
    CHECK( r.light_calls == 3 );
    CHECK( r.memory_scans == 1 );
    CHECK( r.memory_deferred_scans == 1 );
    CHECK( r.tile_draws == 1 );
    CHECK( r.present_calls == 1 );
    CHECK( std::abs( r.cache_ms - ( r.fov_ms + r.visibility_ms + r.sunlight_ms +
                                    r.lighting_ms + r.cache_other_ms ) ) < 1e-6 );
    CHECK( std::abs( r.render_ms - ( r.memory_prepare_ms + r.memory_scan_ms + r.memory_deferred_ms +
                                     r.tiles_ms + r.present_ms + r.render_other_ms ) ) < 1e-6 );
    // No minimum duration: a short phase can take less than one clock tick.
    const double accounted = r.sim_ms + r.map_ms + r.io_ms + r.gen_ms + r.cache_ms +
                             r.vision_ms + r.spawn_ms + r.vehicle_ms + r.ai_ms + r.render_ms + r.rest_ms;
    CHECK( std::abs( accounted - r.total_ms ) < 1e-6 );
    sample next( "walk" );
    const auto fresh = next.finish();
    CHECK( fresh.io_reads + fresh.io_hits + fresh.generations + fresh.loads + fresh.shifts == 0 );
    CHECK( fresh.fov_calls + fresh.visibility_layers + fresh.light_calls + fresh.memory_scans +
           fresh.memory_deferred_scans + fresh.tile_draws + fresh.present_calls == 0 );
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

TEST_CASE( "directional_prefetch_consumes_saved_terrain_on_demand", "[offscreen][performance]" )
{
    mapbuffer writer;
    const tripoint_abs_sm target( -64, -64, 0 );
    const ter_id pavement( "t_pavement" );
    for( int x = 0; x < 2; ++x ) {
        for( int y = 0; y < 2; ++y ) {
            auto sm = std::make_unique<submap>();
            sm->set_all_ter( pavement );
            REQUIRE( writer.add_submap( target + point( x, y ), sm ) );
        }
    }
    writer.save( true );
    on_out_of_scope cleanup( []() {
        MAPBUFFER.cancel_prefetch();
        MAPBUFFER.clear_outside_reality_bubble();
    } );
    MAPBUFFER.cancel_prefetch();
    const auto before = MAPBUFFER.prefetch_stats();
    const auto size = std::distance( MAPBUFFER.begin(), MAPBUFFER.end() );
    MAPBUFFER.plan_prefetch( target - point( 2, 0 ), 2, point_rel_sm::east, 0 );
    REQUIRE( MAPBUFFER.prefetch_idle() );
    REQUIRE( MAPBUFFER.prefetch_stats().prepared == before.prepared + 1 );
    CHECK( std::distance( MAPBUFFER.begin(), MAPBUFFER.end() ) == size );
    CHECK( MAPBUFFER.prefetch_stats().hits == before.hits );
    const submap *loaded = MAPBUFFER.lookup_submap( target );
    REQUIRE( loaded != nullptr );
    CHECK( loaded->get_ter( point_sm_ms::zero ) == pavement );
    CHECK( MAPBUFFER.prefetch_stats().hits == before.hits + 1 );
}

TEST_CASE( "travel_visibility_matches_per_tile_light", "[offscreen][performance]" )
{
    clear_map();
    clear_avatar();
    map &here = get_map();
    avatar &u = get_avatar();
    u.setpos( here, tripoint_bub_ms( HALF_MAPSIZE_X, HALF_MAPSIZE_Y, 0 ) );
    build_test_map( ter_id( "t_pavement" ) );
    for( int y = 1; y < MAPSIZE_Y - 1; ++y ) {
        here.ter_set( tripoint_bub_ms( HALF_MAPSIZE_X + 3, y, 0 ), ter_id( "t_wall" ) );
    }
    for( int z : { -1, 0, 1 } ) {
        CAPTURE( z );
        here.invalidate_map_cache( z );
        here.build_map_cache( z );
        here.invalidate_visibility_cache();
        here.update_visibility_cache( z );
        const level_cache &level = here.get_cache_ref( z );
        const auto &variables = here.get_visibility_variables_cache();
        int differences = 0;
        for( int x = 0; x < MAPSIZE_X; ++x ) {
            for( int y = 0; y < MAPSIZE_Y; ++y ) {
                const tripoint_bub_ms pos( x, y, z );
                differences += level.visibility_cache[x][y] != here.apparent_light_at( pos, variables );
            }
        }
        CHECK( differences == 0 );
    }
    clear_map();
}

TEST_CASE( "uniform_travel_caches_match_materialized_tiles", "[offscreen][performance]" )
{
    clear_map();
    map &here = get_map();
    const tripoint_abs_sm pos = here.get_abs_sub() + point( 2, 2 );
    submap *ground = MAPBUFFER.lookup_submap( pos );
    submap *above = MAPBUFFER.lookup_submap( pos + tripoint( 0, 0, 1 ) );
    REQUIRE( ground );
    REQUIRE( above );
    submap floor;
    submap sky;
    floor.set_all_ter( ter_id( "t_floor" ), true );
    sky.set_all_ter( ter_id( "t_open_air" ), true );
    std::swap( *ground, floor );
    std::swap( *above, sky );
    on_out_of_scope restore( [&]() {
        std::swap( *ground, floor );
        std::swap( *above, sky );
        here.invalidate_map_cache( 0 );
        here.invalidate_map_cache( 1 );
    } );
    REQUIRE( ground->is_uniform() );
    REQUIRE( above->is_uniform() );
    const auto snapshot = [&]() {
        here.invalidate_map_cache( 0 );
        here.invalidate_map_cache( 1 );
        here.build_map_cache( 0 );
        std::vector<float> values;
        for( int z : { -1, 0, 1 } ) {
            const level_cache &level = here.get_cache_ref( z );
            values.push_back( level.no_floor_gaps );
            // Include the indoor halo in the neighboring submaps.
            for( int x = 2 * SEEX - 1; x <= 3 * SEEX; ++x ) {
                for( int y = 2 * SEEY - 1; y <= 3 * SEEY; ++y ) {
                    values.push_back( level.outside_cache[x][y] );
                    values.push_back( level.floor_cache[x][y] );
                    values.push_back( level.vision_transparency_cache[x][y] );
                    values.push_back( level.lm[x][y].max() );
                }
            }
        }
        return values;
    };
    const auto uniform = snapshot();
    ground->ensure_nonuniform();
    above->ensure_nonuniform();
    const auto expanded = snapshot();
    CHECK( std::equal( uniform.begin(), uniform.end(), expanded.begin(), expanded.end() ) );
}
