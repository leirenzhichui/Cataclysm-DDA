#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "animal_population.h"
#include "avatar.h"
#include "calendar.h"
#include "cata_catch.h"
#include "cata_scope_helpers.h"
#include "game.h"
#include "json.h"
#include "json_loader.h"
#include "map.h"
#include "map_helpers.h"
#include "mapbuffer.h"
#include "offscreen_anomaly.h"
#include "offscreen_events.h"
#include "offscreen_history.h"
#include "offscreen_region.h"
#include "omdata.h"
#include "options_helpers.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "point.h"
#include "submap.h"
#include "type_id.h"

// CDDA_HISTORY_REPLAY points to an array of history objects extracted from master.gsav.
TEST_CASE( "offscreen_saved_history_replay", "[.][offscreen_replay]" )
{
    namespace hist = offscreen::history;
    const char *path = std::getenv( "CDDA_HISTORY_REPLAY" );
    REQUIRE( path != nullptr );
    std::ifstream in( path );
    REQUIRE( in.good() );
    std::ostringstream file;
    file << in.rdbuf();
    const JsonValue histories = json_loader::from_string( file.str() );
    REQUIRE( histories.get_array().size() > 0 );
    const auto snapshot = []() {
        std::ostringstream text;
        JsonOut out( text );
        hist::save( out );
        return text.str();
    };
    const auto original = snapshot();
    on_out_of_scope reset( [&]() {
        hist::load( json_loader::from_string( original ).get_object() );
    } );
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    offscreen::sync_option();
    for( JsonObject data : histories.get_array() ) {
        const auto sites = data.get_array( "sites" );
        CAPTURE( data.get_int( "version" ), sites.size() );
        hist::load( data );
        const auto saved = snapshot();
        const JsonValue check = json_loader::from_string( saved );
        const JsonObject restored = check.get_object();
        REQUIRE( restored.get_array( "sites" ).size() == sites.size() );
        hist::load( restored );
        REQUIRE( snapshot() == saved );
        for( JsonObject row : sites ) {
            row.allow_omitted_members();
            if( row.get_string( "status" ) == "applied" ) {
                tripoint_abs_omt pos;
                REQUIRE( row.read( "pos", pos ) );
                hist::arrive( pos );
            }
        }
        CHECK( snapshot() == saved );
        CHECK_THROWS( json_loader::from_string( saved.substr( 0, saved.size() / 2 ) ) );
        CHECK( snapshot() == saved );
        std::printf( "REPLAY,%d,%d\n", data.get_int( "version" ), static_cast<int>( sites.size() ) );
    }
}

// Opt-in, same fixture on both revisions. Excludes renderer and world generation.
TEST_CASE( "offscreen_archive_scale", "[.][offscreen_scale]" )
{
    namespace hist = offscreen::history;
    using timer = std::chrono::steady_clock;
    restore_on_out_of_scope reset_clock( calendar::turn );
    const auto dump = []() {
        std::ostringstream text;
        JsonOut out( text );
        hist::save( out );
        return text.str();
    };
    const auto load = []( const std::string &text ) {
        const JsonValue v = json_loader::from_string( text );
        hist::load( v.get_object() );
    };
    const std::string original = dump();
    // This benchmark owns exactly eight scheduled regions. Don't import
    // vacant wildlife sites from an earlier world into its 20-year jump.
    std::ostringstream wildlife;
    JsonOut writer( wildlife );
    writer.start_object();
    animal_population::save( writer );
    writer.end_object();
    on_out_of_scope reset( [&]() {
        load( original );
        animal_population::clear();
        const JsonValue saved = json_loader::from_string( wildlife.str() );
        animal_population::load( saved.get_object() );
    } );
    clear_map();
    animal_population::clear();
    avatar &u = get_avatar();
    u.setpos( get_map(), tripoint_bub_ms( MAPSIZE * SEEX / 2, MAPSIZE * SEEY / 2, 0 ), false );
    const auto a = u.pos_bub();
    const auto b = a + tripoint::east;
    get_map().ter_set( a, ter_str_id( "t_floor" ).id() );
    get_map().ter_set( b, ter_str_id( "t_floor" ).id() );
    const auto om_key = project_to<coords::om>( u.pos_abs().xy() );
    overmap &om = overmap_buffer.get( om_key );
    restore_on_out_of_scope old_queue( std::move( om.offscreen_updates ) );
    calendar::turn = calendar::start_of_cataclysm + 7300_days;
    const auto local = project_remain<coords::om>( project_to<coords::sm>( u.pos_abs() ) ).remainder;
    const int offset = local.x() < OMAPX ? 16 : -24;
    for( int n = 0; n < 8; ++n ) {
        om.offscreen_updates[tripoint_om_sm( local.x() + offset + n, local.y(), 0 )] = calendar::turn;
    }
    const auto tile = project_to<coords::omt>( om_key );
    for( int count : { 100, 1000, 10000 } ) {
        std::ostringstream raw;
        raw << R"({"version":1,"sites":[)";
        for( int i = 0; i < count; ++i ) {
            if( i ) {
                raw << ',';
            }
            const std::string p = "[" + std::to_string( -32000 - i * 32 ) + ",0,0]";
            raw << R"({"pos":)" << p << R"(,"anchor":)" << p
                << R"(,"terrain":"s_grocery","kind":1,"rotation":0,"generated":0,"through":1,)"
                << R"("status":"applied","baseline":"","days":1825,"eligible":0,"removed":0,)"
                << R"("opened":0,"broken":0,"moved":0,"visits":[],"cargo":{}})";
        }
        raw << "]}";
        load( raw.str() );
        const auto before = timer::now();
        const auto saved = dump();
        const auto elapsed = std::chrono::duration<double, std::milli>( timer::now() - before ).count();
        REQUIRE( saved.size() > static_cast<size_t>( count ) * 100 );
        load( saved );
        REQUIRE( dump() == saved );
        std::printf( "ARCHIVE,%d,%zu,%.3f\n", count, saved.size(), elapsed );
        std::fflush( stdout );
        const auto measure = [count]( const char *label, int samples, const auto &action ) {
            std::vector<double> times;
            for( int i = 0; i < samples + 20; ++i ) {
                const auto start = timer::now();
                action( i );
                if( i >= 20 ) {
                    times.push_back( std::chrono::duration<double, std::micro>( timer::now() - start ).count() );
                }
            }
            std::sort( times.begin(), times.end() );
            std::printf( "SCALE,%d,%s,%d,%.3f,%.3f\n", count, label, samples, times[samples / 2],
                         times[samples * 95 / 100 - 1] );
        };
        for( bool enabled : { false, true } ) {
            override_option option( "OFFSCREEN_SIMULATION", enabled ? "true" : "false" );
            int moved = 0;
            measure( enabled ? "walk" : "disabled", 2000, [&]( int i ) {
                u.set_moves( 100 );
                u.set_stamina( u.get_stamina_max() );
                moved += g->walk_move( i % 2 ? a : b, false, false );
                overmap_buffer.process_offscreen( u.pos_abs() );
            } );
            REQUIRE( moved == 2020 );
            REQUIRE( om.offscreen_updates.size() == 8 );
        }
        override_option on( "OFFSCREEN_SIMULATION", "true" );
        offscreen::sync_option();
        measure( "revisit", 1000, [&]( int i ) {
            hist::arrive( tripoint_abs_omt( -32000 - ( i % count ) * 32, 0, 0 ) );
        } );
        for( const std::string kind : { "s_grocery_north", "forest", "fungal_bloom" } ) {
            REQUIRE( oter_str_id( kind ).is_valid() );
            std::vector<tripoint_abs_omt> positions;
            std::vector<oter_id> old;
            on_out_of_scope restore( [&]() {
                for( size_t n = 0; n < positions.size(); ++n ) {
                    overmap_buffer.ter_set( positions[n], old[n] );
                }
            } );
            for( int i = 0; i < 120; ++i ) {
                const tripoint_abs_omt pos( tile + point( 10 + i % 20, 15 + i / 20 ), 0 );
                positions.push_back( pos );
                old.push_back( overmap_buffer.ter( pos ) );
                overmap_buffer.ter_set( pos, oter_str_id( kind ).id() );
                for( int q = 0; q < 4; ++q ) {
                    const auto sm = project_to<coords::sm>( pos ) + point( q % 2, q / 2 );
                    submap *part = MAPBUFFER.lookup_submap( sm );
                    if( !part ) {
                        auto p = std::make_unique<submap>();
                        part = p.get();
                        REQUIRE( MAPBUFFER.add_submap( sm, p ) );
                    }
                    part->set_all_ter( ter_str_id( kind == "fungal_bloom" ? "t_fungus" : "t_grass" ).id() );
                    part->set_ter( point_sm_ms( 2, 2 ), ter_str_id( "t_dirt" ).id() );
                }
            }
            load( saved );
            measure( kind.c_str(), 100, [&]( int n ) {
                hist::remember( positions[n] );
                hist::arrive( positions[n] );
            } );
        }
    }
}
