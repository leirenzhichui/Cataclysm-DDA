#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include "cata_catch.h"
#include "cata_scope_helpers.h"
#include "offscreen_save.h"

TEST_CASE( "offscreen_save_recovers_all_owners_together", "[offscreen][save]" )
{
    namespace fs = std::filesystem;
    using offscreen::save_guard;
    const fs::path root = fs::temp_directory_path() / ( "cdda-save-" +
                          std::to_string( std::chrono::steady_clock::now().time_since_epoch().count() ) );
    REQUIRE( fs::create_directory( root ) );
    on_out_of_scope cleanup( [&]() {
        fs::remove_all( root );
    } );
    const fs::path map = root / "maps/0.-1.0.zzip";
    const fs::path om = root / "overmaps/o.0.-1.zzip";
    const fs::path other = root / "o.1.0";
    const fs::path avatar = root / "#QQ==.sav.zzip";
    const fs::path master = root / "master.gsav";
    const fs::path pending = root / ".offscreen-pending-v1";
    const auto write = []( const fs::path & path, const char *value ) {
        fs::create_directories( path.parent_path() );
        std::ofstream( path ) << value;
    };
    const auto read = []( const fs::path & path ) {
        std::string value;
        std::ifstream( path ) >> value;
        return value;
    };
    write( map, "apple" );
    write( om, "npc" );
    write( avatar, "day1" );
    write( master, "before" );
    SECTION( "failure after one or both owners changed" ) {
        {
            save_guard guard( root );
            save_guard::protect( map );
            write( map, "empty" );
            save_guard::protect( map );
            write( map, "repacked" );
            save_guard::protect( om );
            write( om, "empty" );
            save_guard::protect( other );
            write( other, "npc+apple" );
            save_guard::protect( master );
            write( master, "after" );
            save_guard::protect( avatar );
            write( avatar, "day2" );
        }
        CHECK( read( map ) == "apple" );
        CHECK( read( om ) == "npc" );
        CHECK_FALSE( fs::exists( other ) );
        CHECK( read( master ) == "before" );
        CHECK( read( avatar ) == "day1" );
        CHECK_FALSE( save_guard::recover( root ) );
    }
    SECTION( "recover a journal left by a killed process and retry exactly once" ) {
        write( pending / "maps/0.-1.0.zzip.old", "apple" );
        write( pending / "overmaps/o.0.-1.zzip.old", "npc" );
        write( pending / "master.gsav.part", "truncated" );
        write( pending / "o.1.0.absent", "" );
        write( other, "npc+apple" );
        write( map, "empty" );
        CHECK( save_guard::recover( root ) );
        CHECK_FALSE( fs::exists( other ) );
        CHECK( read( map ) == "apple" );
        CHECK( read( master ) == "before" );
        save_guard guard( root );
        save_guard::protect( map );
        save_guard::protect( om );
        write( map, "empty" );
        write( om, "npc+apple" );
        guard.commit();
        CHECK_FALSE( save_guard::recover( root ) );
        CHECK( read( map ) == "empty" );
        CHECK( read( om ) == "npc+apple" );
    }
    SECTION( "unrecognized targets block recovery before any changes" ) {
        write( pending / "mods.json.absent", "" );
        write( pending / "master.gsav.old", "bad" );
        CHECK_THROWS( save_guard::recover( root ) );
        CHECK( read( master ) == "before" );
        CHECK( fs::exists( pending ) );
    }
    SECTION( "uncompressed and disabled" ) {
        const fs::path quad = root / "maps/2.2.-1/64.65.-1.map";
        write( quad, "before" );
        {
            save_guard guard( root );
            save_guard::protect( quad );
            fs::remove( quad );
        }
        CHECK( read( quad ) == "before" );
        save_guard guard( root, false );
        save_guard::protect( map );
        CHECK_FALSE( fs::exists( pending ) );
    }
}
