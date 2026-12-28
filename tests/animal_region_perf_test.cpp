#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <sstream>
#include <string>

#include "animal_habitat.h"
#include "animal_region.h"
#include "calendar.h"
#include "cata_catch.h"
#include "cata_scope_helpers.h"
#include "coordinates.h"
#include "json.h"
#include "json_loader.h"
#include "map.h"
#include "offscreen_events.h"
#include "offscreen_region.h"
#include "omdata.h"
#include "options_helpers.h"
#include "overmapbuffer.h"
#include "point.h"
#include "simulation_performance.h"
#include "type_id.h"

namespace
{
using cell = tripoint_abs_sm;
using timer = std::chrono::steady_clock;

// Save the full clock, including disabled intervals, but only synthesize
// regional ecology. No map generation, monsters or disk I/O in the timings.
struct region_fixture {
    restore_on_out_of_scope<time_point> clock{ calendar::turn };
    override_option simulation{ "OFFSCREEN_SIMULATION", "true" };
    override_option needs{ "OFFSCREEN_ANIMAL_NEEDS", "true" };
    const int season = to_days<int>( calendar::season_length() );
    std::ostringstream original;

    region_fixture() {
        JsonOut out( original );
        offscreen::save( out );
        offscreen::clear();
        calendar::turn = calendar::turn_zero;
        calendar::set_season_length( 91 );
    }

    ~region_fixture() {
        calendar::set_season_length( season );
        offscreen::load( json_loader::from_string( original.str() ).get_object() );
    }
};

std::string snapshot()
{
    std::ostringstream buffer;
    JsonOut out( buffer );
    out.start_object();
    animal_region::save( out );
    out.end_object();
    return buffer.str();
}

// JsonOut persists six decimal places. After a mid-run save and another
// twelve months, allow one last-place unit only for evolving real values.
void check_reloaded_snapshot( const std::string &direct, const std::string &reloaded )
{
    const JsonObject a = json_loader::from_string( direct ).get_object();
    const JsonObject b = json_loader::from_string( reloaded ).get_object();
    CHECK( a.get_int( "regional_seed" ) == b.get_int( "regional_seed" ) );
    CHECK( a.get_array( "regional_departures" ).size() == 0 );
    CHECK( b.get_array( "regional_departures" ).size() == 0 );
    const JsonArray expected = a.get_array( "regional_ecology" );
    const JsonArray actual = b.get_array( "regional_ecology" );
    REQUIRE( expected.size() == actual.size() );
    for( size_t i = 0; i < expected.size(); ++i ) {
        CAPTURE( i );
        const JsonObject x = expected.get_object( i );
        const JsonObject y = actual.get_object( i );
        CHECK( x.get_bool( "remote" ) == y.get_bool( "remote" ) );
        CHECK( x.get_int( "through" ) == y.get_int( "through" ) );
        CHECK( x.get_int( "months" ) == y.get_int( "months" ) );
        for( const std::string field : { "key", "slots", "residual", "abundance" } ) {
            CAPTURE( field );
            const JsonArray u = x.get_array( field );
            const JsonArray v = y.get_array( field );
            REQUIRE( u.size() == v.size() );
            for( size_t k = 0; k < u.size(); ++k ) {
                const double tolerance = field == "abundance" ? 1.000001e-6 : 0.0;
                CHECK( std::abs( u.get_float( k ) - v.get_float( k ) ) <= tolerance );
            }
        }
        for( const std::string field : { "forage", "danger", "vegetation", "prey", "pressure", "threat", "quality" } ) {
            CAPTURE( field );
            CHECK( std::abs( x.get_float( field ) - y.get_float( field ) ) <= 1.000001e-6 );
        }
    }
}

// Include both ends of a negative-coordinate boundary. All cells outside
// the specified blocks form a distant, disconnected region.
const cell origin( -2, -2, 0 );

cell block_origin( int i )
{
    return origin + point( 100 * i, 0 );
}

void populate( int count, int width, int blocks, time_duration stagger = 0_turns )
{
    std::ostringstream text;
    text << R"({"regional_seed":17,"regional_departures":[],"regional_ecology":[)";
    const int area = width * width;
    for( int i = 0; i < count; ++i ) {
        const int offset = i % area;
        const cell at = i < area * blocks ?
                        block_origin( i / area ) + point( offset % width, offset / width ) :
                        cell( 10000 + i % 500, -10000 + i / 500, 0 );
        if( i != 0 ) {
            text << ',';
        }
        text << R"({"key":[)" << at.x() << ',' << at.y() << R"(,0],"remote":true,"through":)"
             << ( i == 3 ? to_turns<int>( stagger ) : 0 )
             << R"(,"months":0,"abundance":[)" << ( i % 2 ? "0.0,0.6" : "0.7,0.0" )
             << R"(,0.3,0.4],"residual":[0,0,0,0],"vegetation":1,"prey":1,)"
             << R"("pressure":0,"threat":0,"quality":1})";
    }
    text << "]}";
    animal_region::load( json_loader::from_string( text.str() ).get_object() );
}

double ms( timer::time_point end, timer::time_point start )
{
    return std::chrono::duration<double, std::milli>( end - start ).count();
}

void measure( int count, int width, int years, int block )
{
    using namespace animal_region;
    CAPTURE( count, width, years );
    calendar::turn = calendar::turn_zero + calendar::season_length() * ( 4 * years );
    const auto before = performance();
    const cell position = block_origin( block );
    simulation_performance::sample sample( "regional_revisit" );
    const auto start = timer::now();
    background();
    const auto idle = timer::now();
    prepare( position, 1 );
    const auto returned = timer::now();
    const auto settled = performance();
    prepare( position, 1 );
    const auto hot = timer::now();
    const simulation_performance::result timing = sample.finish();
    const auto repeated = performance();
    const int area = width * width;
    CHECK( before.records == count );
    CHECK( before.remote == count );
    CHECK( settled.pending == count - area );
    CHECK( settled.processed - before.processed == area );
    CHECK( settled.scanned - before.scanned <= 4 * area + 2 );
    CHECK( settled.steps - before.steps == 12LL * years * area );
    CHECK( repeated.steps == settled.steps );
    CHECK( repeated.scanned - settled.scanned <= 2 );
    // Pure settlement must not read, materialize or even probe real submaps.
    CHECK( timing.io_reads == 0 );
    CHECK( timing.io_hits == 0 );
    CHECK( timing.generations == 0 );
    CHECK( timing.loads == 0 );
    CHECK( timing.shifts == 0 );
    CHECK( timing.total_ms >= ms( hot, start ) );
    std::printf( "REGION_PERF,%d,%d,%d,%d,%d,%d,%d,%.4f,%.4f,%.4f\n",
                 count, area, years, to_days<int>( calendar::season_length() ),
                 static_cast<int>( settled.scanned - before.scanned ),
                 static_cast<int>( settled.steps - before.steps ),
                 static_cast<int>( settled.pending ), ms( idle, start ),
                 ms( returned, idle ), ms( hot, returned ) );
    std::fflush( stdout );
}
} // namespace

TEST_CASE( "regional_demand_driven_settlement", "[offscreen][animal]" )
{
    using namespace animal_region;
    region_fixture world;
    const auto year = calendar::season_length() * 4;
    SECTION( "cross-boundary migration is independent of entry side, polling and reload" ) {
        populate( 50, 4, 2, calendar::season_length() );
        const auto start = snapshot();
        calendar::turn += year;
        background();
        CHECK( performance().pending == 50 );
        CHECK( performance().scanned == 0 );
        prepare( origin, 1 );
        CHECK( performance().pending == 34 );
        CHECK( performance().steps == 16 * 12 - 3 );
        const auto middle = snapshot();
        calendar::turn += year;
        CHECK( performance().pending == 50 );
        prepare( block_origin( 1 ), 1 );
        prepare( origin, 1 );
        const auto direct = snapshot();
        load( json_loader::from_string( middle ).get_object() );
        CHECK( performance().pending == 50 );
        CHECK( performance().steps == 0 );
        prepare( origin + point( 3, 3 ), 1 );
        prepare( block_origin( 1 ) + point( 1, 0 ), 1 );
        check_reloaded_snapshot( direct, snapshot() );
        load( json_loader::from_string( start ).get_object() );
        prepare( origin + point( 3, 3 ), 1 );
        prepare( block_origin( 1 ), 1 );
        CHECK( snapshot() == direct );
        CHECK( performance().pending == 18 );
        CHECK( performance().steps == 32 * 24 - 3 );
        CHECK( performance().processed == 32 );
        animal_region::clear();
        CHECK( performance().remote == 0 );
        CHECK( performance().pending == 0 );
        CHECK( performance().scanned == 0 );
    }
    SECTION( "a shift examines only the newly arrived strip" ) {
        populate( 2, 1, 2 );
        calendar::turn += year;
        prepare( origin, 4, point_rel_sm( 1, 0 ) );
        CHECK( performance().steps == 0 );
        CHECK( performance().scanned == 4 );
        prepare( origin, 4, point_rel_sm( -1, 0 ) );
        CHECK( performance().steps == 12 );
        CHECK( performance().pending == 1 );
    }
    SECTION( "memory deadlines are rebuilt, ignore disabled time and do not pull in distant maps" ) {
        const auto loc = get_map().get_abs_sub();
        const cell here( loc.xy() + point( 1, 1 ), 0 );
        overmap_buffer.get( project_to<coords::om>( here.xy() ) );
        const auto remote = here + point( 10000, -10000 );
        std::ostringstream buffer;
        JsonOut out( buffer );
        out.start_object();
        out.member( "regional_seed", 17 );
        out.member( "regional_departures" );
        out.start_array();
        for( const cell &pos : { here, remote } ) {
            out.start_array();
            out.write( pos );
            out.write( 0 );
            out.end_array();
        }
        out.end_array();
        out.member( "regional_ecology" );
        out.start_array();
        out.end_array();
        out.end_object();
        load( json_loader::from_string( buffer.str() ).get_object() );
        const auto loaded = overmap_buffer.loaded_overmaps().size();
        calendar::turn += 3_days;
        {
            override_option pause( "OFFSCREEN_SIMULATION", "false" );
            offscreen::sync_option();
            calendar::turn += 10_days;
        }
        offscreen::sync_option();
        background();
        CHECK( performance().scanned == 1 );
        CHECK( performance().departures == 2 );
        calendar::turn += 4_days;
        background();
        // The near cell is live, so the arrival path must own its handoff.
        CHECK( performance().scanned == 2 );
        CHECK( performance().departures == 2 );
        return_to_map( { here } );
        CHECK( performance().departures == 1 );
        CHECK( overmap_buffer.loaded_overmaps().size() == loaded );
    }
}

TEST_CASE( "regional_summary_partial_month_pause", "[offscreen][animal]" )
{
    region_fixture world;
    populate( 4, 2, 1, 20_days );
    calendar::turn += 10_days;
    {
        override_option pause( "OFFSCREEN_SIMULATION", "false" );
        offscreen::sync_option();
        calendar::turn += 60_days;
    }
    offscreen::sync_option();
    calendar::turn += 21_days;
    animal_region::prepare( origin, 1 );
    CHECK( animal_region::performance().steps == 12 );
    const JsonObject saved = json_loader::from_string( snapshot() ).get_object();
    saved.allow_omitted_members();
    int total = 0;
    for( JsonObject row : saved.get_array( "regional_ecology" ) ) {
        row.allow_omitted_members();
        cell key;
        row.read( "key", key );
        // The late arrival misses the first month entirely. All four
        // miss the second and resume together during the third.
        const int expected = key == origin + point( 1, 1 ) ? 1 : 2;
        CHECK( row.get_int( "months" ) == expected );
        CHECK( row.get_int( "through" ) == to_turns<int>( 91_days ) );
        ++total;
    }
    CHECK( total == 4 );
}

TEST_CASE( "habitat_summary_refreshes_without_submap_io", "[offscreen][animal][overmap]" )
{
    region_fixture world;
    const auto base = project_to<coords::omt>( get_map().get_abs_sub().xy() );
    overmap_buffer.get( project_to<coords::om>( base ) );
    for( int i = 0; i < 1024; ++i ) {
        const tripoint_abs_omt pos( base + point( i % 32 - 16, i / 32 - 16 ), 0 );
        const auto loc = offscreen::region::inspect( pos );
        if( !loc.extra.empty() || !loc.special.empty() || loc.type.guard == "unloaded" ) {
            continue;
        }
        const oter_id original = overmap_buffer.ter( pos );
        on_out_of_scope restore_terrain( [&]() {
            overmap_buffer.ter_set( pos, original );
        } );
        const cell key = project_to<coords::sm>( pos );
        const auto prey = [&]( const char *name ) {
            overmap_buffer.ter_set( pos, oter_str_id( name ).id() );
            const animal_habitat::scoped_survey survey( true );
            simulation_performance::sample sample( "biome_survey" );
            const int first = animal_habitat::food_score( key, calendar::turn, true );
            const int second = animal_habitat::food_score( key + point::east, calendar::turn, true );
            const auto timing = sample.finish();
            CHECK( first == second );
            CHECK( timing.io_hits == 0 );
            CHECK( timing.io_reads == 0 );
            CHECK( timing.generations == 0 );
            return first;
        };
        const int field = prey( "field" );
        CHECK( field > 0 );
        CHECK( prey( "forest" ) == 2 * field );
        CHECK( prey( "field" ) == field );
        return;
    }
    FAIL( "No ordinary overmap tile available for a survey" );
}

TEST_CASE( "animal_region_distant_and_dense_scale", "[.][animal_region_perf]" )
{
    region_fixture world;
    for( const int count : { 1000, 10000, 50000, 100000 } ) {
        populate( count, 4, 4 );
        int block = 0;
        for( const int years : { 1, 10, 33, 50 } ) {
            measure( count, 4, years, block++ );
        }
    }
    // A 100-year jump with 91-day seasons would overflow signed game
    // seconds. Keep all 1,200 monthly exchanges by using 60-day seasons.
    calendar::set_season_length( 60 );
    for( const int count : { 1000, 10000, 50000, 100000 } ) {
        populate( count, 4, 1 );
        measure( count, 4, 100, 0 );
    }
    // An unusually dense connected habitat really does owe the whole
    // component. Measure that separately from isolated dormant records.
    populate( 100000, 32, 1 );
    measure( 100000, 32, 100, 0 );
}
