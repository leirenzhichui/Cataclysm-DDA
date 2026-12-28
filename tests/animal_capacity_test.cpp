#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "animal_habitat.h"
#include "animal_needs.h"
#include "animal_region.h"
#include "calendar.h"
#include "cata_catch.h"
#include "cata_scope_helpers.h"
#include "coordinates.h"
#include "field.h"
#include "field_type.h"
#include "game.h"
#include "json.h"
#include "json_loader.h"
#include "line.h"
#include "map.h"
#include "map_scale_constants.h"
#include "map_helpers.h"
#include "mapbuffer.h"
#include "math_parser_diag_value.h"
#include "monster.h"
#include "mtype.h"
#include "npc.h"
#include "offscreen_events.h"
#include "offscreen_region.h"
#include "omdata.h"
#include "options_helpers.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "point.h"
#include "submap.h"
#include "type_id.h"

namespace
{
using cell = tripoint_abs_sm;
using tile = tripoint_abs_ms;
const ter_str_id grass( "t_grass" );
const ter_str_id rock( "t_rock" );
const std::array<mtype_id, 4> species = { mtype_id( "mon_deer" ), mtype_id( "mon_wolf" ),
        mtype_id( "mon_wild_rabbit" ), mtype_id( "mon_squirrel" )
};

// Keep the layout of the 46-animal field trial. Each occupied patch has
// three animals of one species, except the two patches with wolf pairs.
const std::array<std::vector<point>, 4> groups = {{
        { point( 0, 8 ), point( 1, 0 ), point( 2, 7 ), point( 8, 0 ) },
        { point( 2, 2 ), point( 8, 5 ) },
        { point( 1, 1 ), point( 1, 5 ), point( 5, 8 ), point( 6, 5 ), point( 7, 3 ), point( 8, 4 ) },
        { point( 4, 1 ), point( 4, 2 ), point( 6, 1 ), point( 7, 7 ) }
    }};

// Avoid special locations or existing NPCs that would independently
// prevent conversion of the trial animals to regional abundance.
cell find_plot( const overmap &om )
{
    const auto base = project_to<coords::sm>( om.pos() );
    for( int n = 0; n < 100; ++n ) {
        const cell origin( base + point( 30 + n % 10 * 12, 30 + n / 10 * 12 ), 0 );
        const auto suitable = [&]( const point &offset ) {
            const cell key = origin + offset;
            if( get_map().inbounds( project_to<coords::ms>( key ) ) ) {
                return false;
            }
            const auto loc = offscreen::region::inspect( project_to<coords::omt>( key ) );
            if( !loc.special.empty() || !loc.extra.empty() ) {
                return false;
            }
            return std::none_of( om.get_npcs().begin(), om.get_npcs().end(), [&]( const auto &who ) {
                return who && rl_dist( who->pos_abs_sm(), key ) <= 1;
            } );
        };
        if( suitable( point::zero ) && suitable( point::east ) &&
            std::all_of( groups.begin(), groups.end(), [&]( const auto &group ) {
            return std::all_of( group.begin(), group.end(), suitable );
        } ) ) {
            return origin;
        }
    }
    FAIL( "No suitable plot found" );
    return cell::zero;
}
} // namespace

TEST_CASE( "animal_capacity_by_habitat", "[offscreen][overmap][animal]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    override_option needs( "OFFSCREEN_ANIMAL_NEEDS", "true" );
    std::ostringstream state;
    JsonOut writer( state );
    offscreen::save( writer );
    on_out_of_scope restore_ecology( [&]() {
        offscreen::load( json_loader::from_string( state.str() ).get_object() );
    } );
    offscreen::clear();
    overmap &om = overmap_buffer.get( project_to<coords::om>( get_map().get_abs_sub().xy() ) );
    restore_on_out_of_scope restore_animals( std::move( om.monster_map ) );
    restore_on_out_of_scope restore_schedule( std::move( om.offscreen_updates ) );
    const cell origin = find_plot( om );
    std::map<tripoint_abs_omt, oter_id> terrain;
    std::map<cell, submap> ground;
    on_out_of_scope restore_ground( [&]() {
        for( const auto &[pos, id] : terrain ) {
            overmap_buffer.ter_set( pos, id );
        }
        for( auto &[key, old] : ground ) {
            *MAPBUFFER.lookup_submap( key ) = std::move( old );
        }
    } );
    const auto prepare_ground = [&]( const cell &key, const char *name ) -> submap & {
        const auto pos = project_to<coords::omt>( key );
        terrain.emplace( pos, overmap_buffer.ter( pos ) );
        overmap_buffer.ter_set( pos, oter_str_id( name ).id() );
        submap *sm = MAPBUFFER.lookup_submap( key );
        if( !sm ) {
            auto temp = std::make_unique<submap>();
            sm = temp.get();
            REQUIRE( MAPBUFFER.add_submap( key, temp ) );
        }
        ground.try_emplace( key, std::move( *sm ) );
        *sm = submap();
        sm->set_all_ter( grass.id() );
        return *sm;
    };
    const time_point start = calendar::turn_zero + 5_days;
    calendar::turn = start;

    SECTION( "stock round trips retain dormant roots and fractional meals" ) {
        const submap &sm = prepare_ground( origin, "field" );
        calendar::turn = calendar::turn_zero + calendar::season_length() * 3 + 1_days;
        animal_habitat::settle_region( origin, sm, 0.875, 0.625 );
        const int edible = animal_habitat::food_score( origin, calendar::turn, false );
        CHECK( edible < animal_habitat::inspect( origin ).portions );
        for( int i = 0; i < 4; ++i ) {
            double plants = 0;
            double prey = 0;
            double quality = 0;
            animal_habitat::regional_resources( origin, sm, calendar::turn, plants, prey, quality );
            CHECK( plants == 0.875 );
            CHECK( prey == 0.625 );
            animal_habitat::settle_region( origin, sm, plants, prey );
        }
        CHECK( animal_habitat::food_score( origin, calendar::turn, false ) == edible );
    }

    SECTION( "a temporary herd is not truncated by a same month handoff" ) {
        prepare_ground( origin, "field" );
        for( int i = 0; i < 6; ++i ) {
            monster deer( species[0] );
            deer.spawn( project_to<coords::ms>( origin ) + point( i + 2, 4 ) );
            deer.on_unload();
            overmap_buffer.despawn_monster( deer );
        }
        calendar::turn += 7_days;
        animal_region::prepare( origin, 1 );
        REQUIRE( animal_region::active( origin ) );
        REQUIRE( om.monster_map.empty() );
        animal_region::return_to_map( { origin } );
        CHECK( om.monster_map.size() == 6 );
    }

    SECTION( "the same vegetation supports different communities" ) {
        const auto survey = [&]( const char *name, bool polluted = false ) {
            CAPTURE( name );
            auto &sm = prepare_ground( origin, name );
            if( polluted ) {
                for( int x = 0; x < SEEX; ++x ) {
                    for( int y = 0; y < SEEY; ++y ) {
                        sm.set_radiation( point_sm_ms( x, y ), 20 );
                    }
                }
            }
            const auto c = animal_habitat::carrying_capacity( origin, sm );
            CHECK( c.forage > 0 );
            for( const double level : { c.water, c.cover, c.danger } ) {
                CHECK( level >= 0 );
                CHECK( level <= 1 );
            }
            std::printf( "CAPACITY,%s,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f\n",
                         polluted ? "polluted_field" : name, c.slots[0], c.slots[1], c.slots[2], c.slots[3],
                         c.forage, c.water, c.cover, c.danger );
            return c;
        };
        const auto field = survey( "field" );
        const auto forest = survey( "forest" );
        const auto marsh = survey( "forest_water" );
        const auto farm = survey( "farm_1_north" );
        const auto urban = survey( "s_grocery_north" );
        const auto polluted = survey( "field", true );
        CHECK( forest.cover > field.cover );
        CHECK( marsh.water > field.water );
        CHECK( farm.forage > urban.forage );
        CHECK( polluted.forage < field.forage );
        CHECK( polluted.danger > field.danger );
        CHECK( forest.slots[1] > field.slots[1] );
        CHECK( forest.slots[3] > field.slots[3] );
        CHECK( field.slots[2] > forest.slots[2] );
        CHECK( forest.slots[0] > marsh.slots[0] );
        CHECK( animal_habitat::grazing_load( { 8, 3, 20, 0 } ) == 100.0 );
        CHECK( animal_habitat::grazing_load( { 0, 0, 0, 8 } ) == 4.0 );
    }

    SECTION( "today's smoke cannot erase past habitat, but fire remains a barrier" ) {
        submap &sm = prepare_ground( origin, "field" );
        // A third deer needs more forage than one field can supply.
        prepare_ground( origin + point::east, "field" );
        monster doe( species[0] );
        monster mate( species[0] );
        doe.spawn( project_to<coords::ms>( origin ) + point( 2, 5 ) );
        mate.spawn( doe.pos_abs() + point::east );
        const auto fill = [&]( const field_type_str_id &id ) {
            for( int y = 0; y < SEEY; ++y ) {
                for( int x = 0; x < SEEX; ++x ) {
                    sm.field_count += sm.get_field( point_sm_ms( x, y ) ).add_field( id.id(), 2 );
                }
            }
        };
        const auto nest = [&]( time_point when ) {
            doe.set_value( "__eco_due", to_turn<int>( when ) );
            return animal_needs::nest( doe, when, sm, { &doe, &mate },
                                       { doe.pos_abs(), mate.pos_abs() } );
        };
        calendar::turn = start + 1_days;
        fill( fd_smoke );
        {
            animal_habitat::scoped_survey cache( true );
            CHECK_FALSE( animal_habitat::natural_step( doe.pos_abs(), sm ) );
            CHECK_FALSE( nest( calendar::turn ).has_value() );
            CHECK( animal_habitat::carrying_capacity( origin, sm ).forage == 0 );
            CHECK( animal_habitat::carrying_capacity( origin, sm, start ).forage > 0 );
            REQUIRE( animal_habitat::supports_family( doe, sm, start, false, 3 ) );
            monster other( species[0] );
            monster fawn( mtype_id( "mon_deer_fawn" ) );
            other.spawn( doe.pos_abs() + point( SEEX, 0 ) );
            fawn.spawn( other.pos_abs() + point::east );
            doe.set_value( "__eco_due", to_turn<int>( start ) );
            CHECK_FALSE( animal_needs::nest( doe, start, sm, { &doe, &mate, &other, &fawn },
                                             { doe.pos_abs(), mate.pos_abs() } ).has_value() );
            CHECK( nest( start ).has_value() );
        }
        fill( fd_fire );
        CHECK_FALSE( animal_habitat::natural_step( doe.pos_abs(), sm, start ) );
        CHECK_FALSE( nest( start + 6_hours ).has_value() );
        CHECK( animal_habitat::carrying_capacity( origin, sm, start ).forage == 0 );
    }

    SECTION( "a pack cannot multiply its hunting budget by crossing submap boundaries" ) {
        for( int x = -2; x <= 2; ++x ) {
            for( int y = -2; y <= 2; ++y ) {
                prepare_ground( origin + point( x, y ), "forest" );
            }
        }
        const submap &home = *MAPBUFFER.lookup_submap( origin );
        monster parent( species[1] );
        monster mate( species[1] );
        monster adult( species[1] );
        monster pup( mtype_id( "mon_wolf_pup" ) );
        parent.spawn( project_to<coords::ms>( origin ) + point( 5, 5 ) );
        mate.spawn( parent.pos_abs() + point::east );
        adult.spawn( parent.pos_abs() + point( SEEX, 0 ) );
        pup.spawn( parent.pos_abs() + point( 0, SEEY ) );
        const auto nest = [&]( const std::vector<monster *> &pack ) {
            parent.set_value( "__eco_due", to_turn<int>( start ) );
            return animal_needs::nest( parent, start, home, pack, { parent.pos_abs(), mate.pos_abs() } );
        };
        REQUIRE( animal_habitat::family_limit( parent, home, start ) == 4 );
        CHECK_FALSE( nest( { &parent, &mate, &adult, &pup } ).has_value() );
        CHECK( nest( { &parent, &mate } ).has_value() );
    }

    SECTION( "a fence blocks access to food and mates across a submap edge" ) {
        submap &home = prepare_ground( origin, "field" );
        submap &east = prepare_ground( origin + point::east, "field" );
        monster doe( species[0] );
        monster mate( species[0] );
        doe.spawn( project_to<coords::ms>( origin ) + point( SEEX - 2, 5 ) );
        mate.spawn( doe.pos_abs() + point( 3, 0 ) );
        const auto nest = [&]() {
            doe.set_value( "__eco_due", to_turn<int>( start ) );
            return animal_needs::nest( doe, start, home, { &doe, &mate },
                                       { doe.pos_abs(), mate.pos_abs() } );
        };
        CHECK( animal_habitat::family_limit( doe, home, start ) >= 2 );
        east.set_all_ter( rock.id() );
        east.set_ter( point_sm_ms( 1, 5 ), grass.id() );
        CHECK_FALSE( nest().has_value() );
        CHECK_FALSE( animal_habitat::open_range( mate, east ) );
        CHECK_FALSE( animal_habitat::feed( mate, east, start, false ) );
        CHECK_FALSE( animal_habitat::range_meal( mate, east, start ) );
        east.set_all_ter( grass.id() );
        CHECK( nest().has_value() );
        CHECK_FALSE( nest().has_value() );
        east.set_all_ter( rock.id() );
        east.set_ter( point_sm_ms( 1, 5 ), grass.id() );
        mate.on_unload();
        overmap_buffer.despawn_monster( mate );
        calendar::turn += 364_days;
        animal_region::prepare( origin, 2 );
        CHECK_FALSE( animal_region::active( origin + point::east ) );
        REQUIRE( om.monster_map.size() == 1 );
        CHECK( om.monster_map.begin()->second.pos_abs() == mate.pos_abs() );
    }

    SECTION( "regional wildlife after 33 years on matched plots" ) {
        using timer = std::chrono::steady_clock;
        for( const char *name : { "field", "forest" } ) {
            int deer_survived = 0;
            int wolves_survived = 0;
            for( const int seed : { 17, 53, 101, 211, 337 } ) {
                CAPTURE( name, seed );
                offscreen::clear();
                om.monster_map.clear();
                om.offscreen_updates.clear();
                calendar::turn = start;
                // Regional draws use the serialized ecology seed, not the
                // random engine used to construct individual monsters.
                const std::string data = R"({"regional_departures":[],"regional_ecology":[],"regional_seed":)" +
                                         std::to_string( seed ) + "}";
                animal_region::load( json_loader::from_string( data ).get_object() );
                std::set<cell> keys;
                for( size_t k = 0; k < groups.size(); ++k ) {
                    for( const point &offset : groups[k] ) {
                        const cell key = origin + offset;
                        keys.insert( key );
                        prepare_ground( key, name );
                        for( int i = 0; i < ( k == 1 ? 2 : 3 ); ++i ) {
                            monster animal( species[k] );
                            animal.spawn( project_to<coords::ms>( key ) + point( i + 4, 5 ) );
                            animal.on_unload();
                            overmap_buffer.despawn_monster( animal );
                        }
                    }
                }
                REQUIRE( om.monster_map.size() == 46 );
                calendar::turn += calendar::season_length() * ( 4 * 33 );
                const auto before = timer::now();
                animal_region::prepare( origin, 9 );
                const auto evolved = timer::now();
                REQUIRE( om.monster_map.empty() );
                for( const auto &key : keys ) {
                    REQUIRE( animal_region::active( key ) );
                }
                const auto returning = timer::now();
                animal_region::return_to_map( keys );
                const auto end = timer::now();
                std::array<int, 4> counts{};
                std::set<tile> seen;
                for( const auto &entry : om.monster_map ) {
                    const monster &mon = entry.second;
                    const auto type = std::find( species.begin(), species.end(), mon.type->id );
                    REQUIRE( type != species.end() );
                    ++counts[type - species.begin()];
                    CHECK( seen.insert( mon.pos_abs() ).second );
                    CHECK( keys.count( mon.pos_abs_sm() ) == 1 );
                }
                animal_region::return_to_map( keys );
                CHECK( om.monster_map.size() == seen.size() );
                deer_survived += counts[0] > 0;
                wolves_survived += counts[1] > 0;
                std::printf( "REGIONAL_33Y,%s,%d,%d,%d,%d,%d,%.3f,%.3f\n",
                             name, seed, counts[0], counts[1], counts[2], counts[3],
                             std::chrono::duration<double, std::milli>( evolved - before ).count(),
                             std::chrono::duration<double, std::milli>( end - returning ).count() );
            }
            CAPTURE( name );
            CHECK( deer_survived >= 4 );
            CHECK( wolves_survived >= 4 );
        }
    }
}

// A matched pair in each habitat. Vary the stable identities that drive
// lifetimes without reseeding the engine or consuming a player's save.
TEST_CASE( "animal_capacity_local_long", "[.][animal_capacity_long]" )
{
    restore_on_out_of_scope restore_time( calendar::turn );
    override_option enabled( "OFFSCREEN_SIMULATION", "true" );
    override_option needs( "OFFSCREEN_ANIMAL_NEEDS", "true" );
    std::ostringstream state;
    JsonOut writer( state );
    offscreen::save( writer );
    std::map<tripoint_abs_omt, oter_id> terrain;
    on_out_of_scope cleanup( [&]() {
        clear_creatures();
        for( const auto &[pos, id] : terrain ) {
            overmap_buffer.ter_set( pos, id );
        }
        offscreen::load( json_loader::from_string( state.str() ).get_object() );
    } );
    clear_map();
    map &here = get_map();
    for( const char *name : { "field", "forest" } ) {
        for( int x = 0; x < MAPSIZE; ++x ) {
            for( int y = 0; y < MAPSIZE; ++y ) {
                const auto pos = project_to<coords::omt>( here.get_abs_sub() + point( x, y ) );
                terrain.emplace( pos, overmap_buffer.ter( pos ) );
                overmap_buffer.ter_set( pos, oter_str_id( name ).id() );
            }
        }
        for( const int seed : { 17, 53, 101, 211, 337 } ) {
            CAPTURE( name, seed );
            offscreen::clear();
            clear_creatures();
            calendar::turn = calendar::turn_zero + 5_days;
            for( int i = 0; i < 4; ++i ) {
                const tripoint_bub_ms spot( ( i < 2 ? 3 : 7 ) * SEEX + 4 + i % 2, 4 * SEEY + 4, 0 );
                monster &mon = spawn_test_monster( species[i / 2].str(), spot );
                mon.set_value( "__offscreen_identity", std::to_string( seed ) + "-" + std::to_string( i ) );
                animal_needs::arrive( mon );
            }
            const auto before = std::chrono::steady_clock::now();
            calendar::turn += calendar::season_length() * ( 4 * 33 );
            animal_needs::local_population();
            std::array<int, 2> adult{};
            std::array<int, 2> young{};
            for( const monster &mon : g->all_monsters() ) {
                if( mon.is_dead() ) {
                    continue;
                }
                for( size_t k = 0; k < 2; ++k ) {
                    adult[k] += mon.type->id == species[k];
                    young[k] += mon.type->upgrade_into == species[k];
                }
            }
            std::printf( "LOCAL_33Y,%s,%d,%d,%d,%d,%d,%.3f\n", name, seed, adult[0], young[0],
                         adult[1], young[1], std::chrono::duration<double>(
                             std::chrono::steady_clock::now() - before ).count() );
            std::fflush( stdout );
            CHECK( adult[0] + young[0] <= 4 );
            CHECK( adult[1] + young[1] <= 4 );
            wipe_map_terrain();
        }
    }
}
