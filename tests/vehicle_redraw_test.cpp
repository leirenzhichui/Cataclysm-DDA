#include <chrono>

#include "cata_catch.h"
#include "vehicle_redraw.h"

TEST_CASE( "vehicle_redraw_caps_intermediate_frames", "[offscreen][performance][nogame]" )
{
    const vehicle_redraw_batch::clock::time_point start{};
    vehicle_redraw_batch batch( start );
    CHECK_FALSE( batch.pending() );
    CHECK_FALSE( batch.may_defer( 0, start ) );
    CHECK_FALSE( batch.may_defer( 2.99f, start ) );

    SECTION( "normal_driving" ) {
        REQUIRE( batch.may_defer( 4, start ) );
        batch.defer();
        CHECK( batch.pending() );
        CHECK_FALSE( batch.may_defer( 4, start ) );
        CHECK( batch.may_defer( 6, start ) );
        batch.defer();
        CHECK_FALSE( batch.may_defer( 6, start ) );
    }

    SECTION( "fast_driving" ) {
        for( int i = 0; i < 4; ++i ) {
            REQUIRE( batch.may_defer( 27, start ) );
            batch.defer();
        }
        CHECK_FALSE( batch.may_defer( 27, start ) );
    }

    SECTION( "time_limit_and_early_stop" ) {
        const auto deadline = start + std::chrono::milliseconds( 42 );
        CHECK( batch.may_defer( 27, deadline - std::chrono::milliseconds( 1 ) ) );
        CHECK_FALSE( batch.may_defer( 27, deadline ) );
        batch.defer();
        CHECK( batch.pending() );
        batch.presented( deadline );
        CHECK_FALSE( batch.pending() );
        CHECK( batch.may_defer( 27, deadline ) );
    }
}
