#include <algorithm>
#include <vector>

#include "avatar.h"
#include "cata_catch.h"
#include "coordinates.h"
#include "level_cache.h"
#include "map.h"
#include "map_helpers.h"
#include "map_scale_constants.h"
#include "pathfinding.h"
#include "player_helpers.h"
#include "point.h"
#include "type_id.h"
#include "units.h"
#include "vehicle.h"

namespace
{
// Compare the full layer, including tiles well outside the dirty submaps.
struct tile_snapshot {
    bool outside;
    bool floor;
    bool roof;
    bool clear;
    float transmission;
    float vision;
    float seen;
    float camera;
    float light;
    PathfindingFlags path;

    bool operator==( const tile_snapshot &other ) const {
        return outside == other.outside && floor == other.floor && roof == other.roof &&
               clear == other.clear && transmission == other.transmission &&
               vision == other.vision && seen == other.seen && camera == other.camera &&
               light == other.light && path.is_set( other.path ) && other.path.is_set( path );
    }
};

std::vector<tile_snapshot> capture_vehicle_layer( map &here )
{
    here.build_map_cache( 0 );
    const level_cache &ground = here.get_cache_ref( 0 );
    const level_cache &above = here.get_cache_ref( 1 );
    const pathfinding_cache &paths = here.get_pathfinding_cache_ref( 0 );
    std::vector<tile_snapshot> result;
    result.reserve( MAPSIZE_X * MAPSIZE_Y );
    for( int x = 0; x < MAPSIZE_X; ++x ) {
        for( int y = 0; y < MAPSIZE_Y; ++y ) {
            result.push_back( { ground.outside_cache[x][y], ground.floor_cache[x][y],
                                above.floor_cache[x][y], ground.transparent_cache_wo_fields[x][y],
                                ground.transparency_cache[x][y], ground.vision_transparency_cache[x][y],
                                ground.seen_cache[x][y], ground.camera_cache[x][y],
                                ground.lm[x][y].max(), paths.special[x][y] } );
        }
    }
    return result;
}
} // namespace

TEST_CASE( "vehicle_local_cache_matches_full_rebuild", "[offscreen][vehicle][performance]" )
{
    clear_map();
    clear_avatar();
    map &here = get_map();
    build_test_map( ter_id( "t_pavement" ) );
    const tripoint_bub_ms center( HALF_MAPSIZE_X, HALF_MAPSIZE_Y, 0 );
    get_avatar().setpos( here, center + point( -12, 0 ) );
    here.ter_set( center + point( -25, 0 ), ter_id( "t_door_glass_frosted_c" ) );
    vehicle *car = here.add_vehicle( vproto_id( "car" ), center, 0_degrees, 100, 0 );
    REQUIRE( car != nullptr );
    here.ter_set( center, ter_id( "t_floor" ) );
    here.invalidate_map_cache( 0 );
    here.invalidate_map_cache( 1 );
    here.set_pathfinding_cache_dirty( 0 );
    capture_vehicle_layer( here );

    const auto compare = [&]() {
        const auto local = capture_vehicle_layer( here );
        here.invalidate_map_cache( 0 );
        here.invalidate_map_cache( 1 );
        here.set_pathfinding_cache_dirty( 0 );
        const auto full = capture_vehicle_layer( here );
        const auto mismatch = std::mismatch( local.begin(), local.end(), full.begin() );
        const int index = static_cast<int>( mismatch.first - local.begin() );
        CAPTURE( index / MAPSIZE_Y, index % MAPSIZE_Y );
        CHECK( mismatch.first == local.end() );
    };

    for( const tripoint_rel_ms &step : { tripoint_rel_ms::east, tripoint_rel_ms::south_east,
                                         tripoint_rel_ms::north_west, tripoint_rel_ms::west } ) {
        REQUIRE( here.displace_vehicle( *car, step ) );
        const auto &dirty = here.get_cache_ref( 0 ).transparency_cache_dirty;
        REQUIRE( dirty.any() );
        REQUIRE_FALSE( dirty.all() );
        compare();
    }

    // Multiple moves between renders must not leave old vehicle overlays.
    REQUIRE( here.displace_vehicle( *car, tripoint_rel_ms::west ) );
    REQUIRE( here.displace_vehicle( *car, tripoint_rel_ms::west ) );
    compare();
    // An unrelated terrain edit must not be hidden by a local vehicle move.
    here.invalidate_map_cache( 0 );
    REQUIRE( here.displace_vehicle( *car, tripoint_rel_ms::east ) );
    CHECK( here.get_cache_ref( 0 ).transparency_cache_dirty.all() );
    compare();
    REQUIRE( here.displace_vehicle( *car, tripoint_rel_ms( 3, 0, 0 ) ) );
    CHECK( here.get_cache_ref( 0 ).transparency_cache_dirty.all() );
    compare();
    here.destroy_vehicle( car );
    clear_map();
}
