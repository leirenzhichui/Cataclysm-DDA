#include "mapbuffer.h"

#include <chrono>
#include <cstddef>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cata_path.h"
#include "cata_utility.h"
#include "debug.h"
#include "filesystem.h"
#include "flexbuffer_json.h"
#include "input.h"
#include "json.h"
#include "json_loader.h"
#include "map.h"
#include "mmap_file.h"
#include "output.h"
#include "offscreen_save.h"
#include "overmapbuffer.h"
#include "path_info.h"
#include "point.h"
#include "popup.h"
#include "simulation_performance.h"
#include "std_hash_fs_path.h"
#include "string_formatter.h"
#include "submap.h"
#include "translations.h"
#include "type_id.h"
#include "ui_manager.h"
#include "worldfactory.h"
#include "zzip.h"

#define dbg(x) DebugLog((x),D_MAP) << __FILE__ << ":" << __LINE__ << ": "

class game;

// NOLINTNEXTLINE(cata-static-declarations)
extern std::unique_ptr<game> g;
// NOLINTNEXTLINE(cata-static-declarations)
extern const int savegame_version;

static std::string quad_file_name( const tripoint_abs_omt &om_addr )
{
    return string_format( "%d.%d.%d.map", om_addr.x(), om_addr.y(), om_addr.z() );
}

static cata_path find_dirname( const tripoint_abs_omt &om_addr )
{
    const tripoint_abs_seg segment_addr = project_to<coords::seg>( om_addr );
    return PATH_INFO::world_base_save_path() / "maps" / string_format( "%d.%d.%d",
            segment_addr.x(),
            segment_addr.y(), segment_addr.z() );
}

namespace
{
// Plans are disposable and belong to the active world only. Keeping the
// parsed data outside submaps is important: an early deserialize would
// register vehicles, advance actors and change the order of RNG calls.
struct prepared_quad {
    std::filesystem::path source;
    std::filesystem::file_time_type modified;
    JsonValue data;
};

struct prefetch_state {
    map_prefetch_stats stats;
    std::deque<tripoint_abs_omt> queue;
    std::map<tripoint_abs_omt, prepared_quad> ready;
};

prefetch_state &read_ahead()
{
    static prefetch_state state;
    return state;
}

std::filesystem::path quad_source( const tripoint_abs_omt &key, bool compressed )
{
    const cata_path dir = find_dirname( key );
    return ( compressed ? dir + zzip_suffix : dir / quad_file_name( key ) ).get_unrelative_path();
}

std::optional<prepared_quad> prepare_existing_quad( const tripoint_abs_omt &key )
{
    // Limit each idle opportunity by bytes as well as by number of quads.
    // Expensive outliers retain the usual synchronous fallback.
    constexpr size_t max_segment = 2 * 1024 * 1024;
    constexpr size_t max_quad = 128 * 1024;
    const bool compressed = world_generator->active_world->has_compression_enabled();
    const std::filesystem::path path = quad_source( key, compressed );
    std::error_code ec;
    const auto modified = std::filesystem::last_write_time( path, ec );
    if( ec ) {
        return std::nullopt;
    }
    const auto len = std::filesystem::file_size( path, ec );
    if( ec || len == 0 || len > ( compressed ? max_segment : max_quad ) ) {
        return std::nullopt;
    }
    const auto raw = mmap_file::map_file( path );
    if( !raw || !raw->base() || raw->len() != len ) {
        return std::nullopt;
    }
    std::string contents;
    if( compressed ) {
        const auto dict = ( PATH_INFO::world_base_save_path() / "maps.dict" ).get_unrelative_path();
        if( !file_exist( dict ) ) {
            return std::nullopt;
        }
        // The normal zzip path may create a missing archive, wait for a
        // writer or repair a damaged footer. Only open a private copy here.
        auto memory = mmap_file::map_writeable_memory( raw->len() );
        if( !memory || !memory->base() ) {
            return std::nullopt;
        }
        std::memcpy( memory->base(), raw->base(), raw->len() );
        auto archive = zzip::load( std::move( memory ), dict );
        const auto name = std::filesystem::u8path( quad_file_name( key ) );
        if( !archive ) {
            return std::nullopt;
        }
        const size_t size = archive->get_file_size( name );
        if( size == 0 || size > max_quad ) {
            return std::nullopt;
        }
        const auto data = archive->get_file( name );
        if( data.empty() ) {
            return std::nullopt;
        }
        contents.assign( reinterpret_cast<const char *>( data.data() ), data.size() );
    } else {
        contents.assign( static_cast<const char *>( raw->base() ), raw->len() );
    }
    JsonValue data = json_loader::from_string( std::move( contents ) );
    if( !data.test_array() ) {
        return std::nullopt;
    }
    return prepared_quad{ path, modified, std::move( data ) };
}

std::optional<JsonValue> take_prepared_quad( const tripoint_abs_omt &key )
{
    prefetch_state &state = read_ahead();
    auto it = state.ready.find( key );
    if( it == state.ready.end() ) {
        return std::nullopt;
    }
    prepared_quad item = std::move( it->second );
    state.ready.erase( it );
    std::error_code ec;
    const bool compressed = world_generator->active_world->has_compression_enabled();
    if( quad_source( key, compressed ) == item.source &&
        std::filesystem::last_write_time( item.source, ec ) == item.modified && !ec ) {
        ++state.stats.hits;
        return std::move( item.data );
    }
    ++state.stats.discarded;
    return std::nullopt;
}
} // namespace

void mapbuffer::cancel_prefetch()
{
    if( this == &MAPBUFFER ) {
        prefetch_state &state = read_ahead();
        state.stats.discarded += state.ready.size();
        state.ready.clear();
        state.queue.clear();
    }
}

map_prefetch_stats mapbuffer::prefetch_stats() const
{
    if( this != &MAPBUFFER ) {
        return {};
    }
    map_prefetch_stats result = read_ahead().stats;
    result.pending = static_cast<int>( read_ahead().queue.size() );
    return result;
}

void mapbuffer::plan_prefetch( const tripoint_abs_sm &origin, int width, point_rel_sm shift,
                               int speed_kmh )
{
    if( this != &MAPBUFFER ) {
        return;
    }
    if( width < 1 || shift == point_rel_sm::zero ) {
        cancel_prefetch();
        return;
    }
    const int dx = ( shift.x() > 0 ) - ( shift.x() < 0 );
    const int dy = ( shift.y() > 0 ) - ( shift.y() < 0 );
    const int depth = speed_kmh >= 180 ? 14 : speed_kmh >= 120 ? 10 :
                      speed_kmh >= 60 ? 6 : speed_kmh > 0 ? 4 : 2;
    prefetch_state &state = read_ahead();
    state.queue.clear();
    std::set<tripoint_abs_omt> wanted;
    const auto add = [&]( int x, int y ) {
        const tripoint_abs_sm pos = origin + point( x, y );
        if( submaps.count( pos ) ) {
            return;
        }
        const tripoint_abs_omt key = project_to<coords::omt>( pos );
        if( wanted.insert( key ).second && !state.ready.count( key ) ) {
            state.queue.push_back( key );
            ++state.stats.queued;
        }
    };
    // Visit near strips first and each strip from the middle out. Use the
    // coordinate library for correct quad boundaries west/south of zero.
    for( int step = 1; step <= depth; ++step ) {
        for( int i = 0; i < width; ++i ) {
            const int side = width / 2 + ( i % 2 ? -( i + 1 ) / 2 : i / 2 );
            if( dx ) {
                add( dx * step + ( dx > 0 ? width - 1 : 0 ), dy * step + side );
            }
            if( dy ) {
                add( dx * step + side, dy * step + ( dy > 0 ? width - 1 : 0 ) );
            }
        }
    }
    for( auto it = state.ready.begin(); it != state.ready.end(); ) {
        if( !wanted.count( it->first ) ) {
            it = state.ready.erase( it );
            ++state.stats.discarded;
        } else {
            ++it;
        }
    }
}

bool mapbuffer::prefetch_idle()
{
    if( this != &MAPBUFFER || !world_generator || !world_generator->active_world ) {
        return false;
    }
    prefetch_state &state = read_ahead();
    constexpr size_t max_ready = 16;
    if( state.queue.empty() || state.ready.size() >= max_ready ) {
        return false;
    }
    const auto start = std::chrono::steady_clock::now();
    const tripoint_abs_omt key = state.queue.front();
    state.queue.pop_front();
    ++state.stats.probes;
    try {
        if( auto item = prepare_existing_quad( key ) ) {
            state.ready.emplace( key, std::move( *item ) );
            ++state.stats.prepared;
        }
    } catch( const std::exception & ) {
        // The demand path owns error reporting and recovery.
    }
    state.stats.elapsed_ms += std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - start ).count();
    return true;
}

mapbuffer MAPBUFFER;

mapbuffer::mapbuffer() = default;
mapbuffer::~mapbuffer() = default;

void mapbuffer::clear()
{
    if( this == &MAPBUFFER ) {
        read_ahead() = prefetch_state{};
    }
    submaps.clear();
}

void mapbuffer::clear_outside_reality_bubble()
{
    cancel_prefetch();
    map &here = get_map();
    auto it = submaps.begin();
    while( it != submaps.end() ) {
        if( here.inbounds( it->first ) ) {
            ++it;
        } else {
            it = submaps.erase( it );
        }
    }
}

bool mapbuffer::add_submap( const tripoint_abs_sm &p, std::unique_ptr<submap> &sm )
{
    if( submaps.count( p ) ) {
        return false;
    }

    submaps[p] = std::move( sm );

    return true;
}

bool mapbuffer::add_submap( const tripoint_abs_sm &p, submap *sm )
{
    // FIXME: get rid of this overload and make submap ownership semantics sane.
    std::unique_ptr<submap> temp( sm );
    bool result = add_submap( p, temp );
    if( !result ) {
        // NOLINTNEXTLINE( bugprone-unused-return-value )
        temp.release();
    }
    return result;
}

void mapbuffer::remove_submap( const tripoint_abs_sm &addr )
{
    auto m_target = submaps.find( addr );
    if( m_target == submaps.end() ) {
        debugmsg( "Tried to remove non-existing submap %s", addr.to_string() );
        return;
    }
    submaps.erase( m_target );
}

submap *mapbuffer::lookup_submap( const tripoint_abs_sm &p )
{
    dbg( D_INFO ) << "mapbuffer::lookup_submap( x[" << p.x() << "], y[" << p.y() << "], z["
                  << p.z() << "])";

    const auto iter = submaps.find( p );
    if( iter == submaps.end() ) {
        try {
            return unserialize_submaps( p );
        } catch( const std::exception &err ) {
            debugmsg( "Failed to load submap %s: %s", p.to_string(), err.what() );
        }
        return nullptr;
    }

    simulation_performance::submap_hit();
    return iter->second.get();
}

bool mapbuffer::submap_exists( const tripoint_abs_sm &p )
{
    // Could so with a second check against a std::unordered_set<tripoint_abs_sm> of already checked existing but not loaded submaps before resorting to unserializing?
    const auto iter = submaps.find( p );
    if( iter == submaps.end() ) {
        try {
            return unserialize_submaps( p );
        } catch( const std::exception &err ) {
            debugmsg( "Failed to load submap %s: %s", p.to_string(), err.what() );
        }
        return false;
    }

    simulation_performance::submap_hit();
    return true;
}

bool mapbuffer::submap_exists_approx( const tripoint_abs_sm &p )
{
    const auto iter = submaps.find( p );
    if( iter == submaps.end() ) {
        try {
            const tripoint_abs_omt om_addr = project_to<coords::omt>( p );
            const cata_path dirname = find_dirname( om_addr );
            std::string file_name = quad_file_name( om_addr );

            if( world_generator->active_world->has_compression_enabled() ) {
                cata_path zzip_name = dirname;
                zzip_name += zzip_suffix;
                if( !file_exist( zzip_name ) ) {
                    return false;
                }
                std::optional<zzip> z = zzip::load( zzip_name.get_unrelative_path(),
                                                    ( PATH_INFO::world_base_save_path() / "maps.dict" ).get_unrelative_path() );
                return z && z->has_file( std::filesystem::u8path( file_name ) );
            } else {
                return file_exist( dirname / file_name );
            }
        } catch( const std::exception &err ) {
            debugmsg( "Failed to load submap %s: %s", p.to_string(), err.what() );
        }
        return false;
    }

    return true;
}

void mapbuffer::save( bool delete_after_save )
{
    cancel_prefetch();
    assure_dir_exist( PATH_INFO::world_base_save_path() / "maps" );

    int num_saved_submaps = 0;
    int num_total_submaps = submaps.size();

    map &here = get_map();

    static_popup popup;

    // A set of already-saved submaps, in global overmap coordinates.
    std::set<tripoint_abs_omt> saved_submaps;
    std::list<tripoint_abs_sm> submaps_to_delete;
    static constexpr std::chrono::milliseconds update_interval( 500 );
    std::chrono::steady_clock::time_point last_update = std::chrono::steady_clock::now();

    for( auto &elem : submaps ) {
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        if( last_update + update_interval < now ) {
            popup.message( _( "Please wait as the map saves [%d/%d]" ),
                           num_saved_submaps, num_total_submaps );
            ui_manager::redraw();
            refresh_display();
            inp_mngr.pump_events();
            last_update = now;
        }
        // Whatever the coordinates of the current submap are,
        // we're saving a 2x2 quad of submaps at a time.
        // Submaps are generated in quads, so we know if we have one member of a quad,
        // we have the rest of it, if that assumption is broken we have REAL problems.
        const tripoint_abs_omt om_addr = project_to<coords::omt>( elem.first );
        if( saved_submaps.count( om_addr ) != 0 ) {
            // Already handled this one.
            continue;
        }
        saved_submaps.insert( om_addr );

        // A segment is a chunk of 32x32 submap quads.
        // We're breaking them into subdirectories so there aren't too many files per directory.
        // Might want to make a set for this one too so it's only checked once per save().
        const cata_path dirname = find_dirname( om_addr );
        const cata_path quad_path = dirname / quad_file_name( om_addr );

        bool inside_reality_bubble = here.inbounds( om_addr );
        // delete_on_save deletes everything, otherwise delete submaps
        // outside the current map.
        save_quad( dirname, quad_path, om_addr, submaps_to_delete,
                   delete_after_save || !inside_reality_bubble );
        num_saved_submaps += 4;
    }
    for( auto &elem : submaps_to_delete ) {
        remove_submap( elem );
    }
}

void mapbuffer::save_quad(
    const cata_path &dirname, const cata_path &filename, const tripoint_abs_omt &om_addr,
    std::list<tripoint_abs_sm> &submaps_to_delete, bool delete_after_save )
{
    std::vector<point_rel_sm> offsets;
    std::vector<tripoint_abs_sm> submap_addrs;
    offsets.reserve( 4 );
    submap_addrs.reserve( 4 );
    offsets.push_back( point_rel_sm::zero );
    offsets.push_back( point_rel_sm::south );
    offsets.push_back( point_rel_sm::east );
    offsets.push_back( point_rel_sm::south_east );

    bool all_uniform = true;
    bool reverted_to_uniform = false;
    bool file_exists = false;

    std::optional<zzip> z;
    cata_path zzip_name = dirname;
    zzip_name += zzip_suffix;
    // The number of uniform submaps is so enormous that the filesystem overhead
    // for this step of just checking if the quad exists approaches 70% of the
    // total cost of saving the mapbuffer, in one test save I had.
    if( world_generator->active_world->has_compression_enabled() ) {
        offscreen::save_guard::protect( zzip_name.get_unrelative_path() );
        z = zzip::load( zzip_name.get_unrelative_path(),
                        ( PATH_INFO::world_base_save_path() / "maps.dict" ).get_unrelative_path() );
        if( !z ) {
            throw std::runtime_error( "Failed opening compressed save file " +
                                      zzip_name.get_unrelative_path().generic_u8string() );
        }
        file_exists = z->has_file( filename.get_relative_path().filename() );
    } else {
        file_exists = std::filesystem::exists( filename.get_unrelative_path() );
    }

    for( point_rel_sm &offsets_offset : offsets ) {
        tripoint_abs_sm submap_addr = project_to<coords::sm>( om_addr );
        submap_addr += offsets_offset.raw(); // TODO: Make += etc. available to relative parameters as well.
        submap_addrs.push_back( submap_addr );
        submap *sm = submaps[submap_addr].get();
        if( sm != nullptr ) {
            if( !sm->is_uniform() ) {
                all_uniform = false;
            } else if( sm->reverted ) {
                reverted_to_uniform = file_exists;
            }
        }
    }

    if( all_uniform ) {
        // Nothing to save - this quad will be regenerated faster than it would be re-read
        if( delete_after_save ) {
            for( auto &submap_addr : submap_addrs ) {
                if( submaps.count( submap_addr ) > 0 && submaps[submap_addr] != nullptr ) {
                    submaps_to_delete.push_back( submap_addr );
                }
            }
        }

        // deleting the file might fail on some platforms in some edge cases so force serialize this
        // uniform quad
        if( !reverted_to_uniform ) {
            return;
        }
    }

    std::stringstream stringout;
    JsonOut jsout( stringout );
    jsout.start_array();
    for( auto &submap_addr : submap_addrs ) {
        if( submaps.count( submap_addr ) == 0 ) {
            continue;
        }

        submap *sm = submaps[submap_addr].get();

        if( sm == nullptr ) {
            continue;
        }

        jsout.start_object();

        jsout.member( "version", savegame_version );
        jsout.member( "coordinates" );

        jsout.start_array();
        jsout.write( submap_addr.x() );
        jsout.write( submap_addr.y() );
        jsout.write( submap_addr.z() );
        jsout.end_array();

        sm->store( jsout );

        jsout.end_object();

        if( delete_after_save ) {
            submaps_to_delete.push_back( submap_addr );
        }
    }

    jsout.end_array();

    std::string s = std::move( stringout ).str();

    if( z ) {
        if( !z->add_file( filename.get_relative_path().filename(), s ) ) {
            throw std::runtime_error( "Failed to write map archive" );
        }
    } else {
        // Don't create the directory if it would be empty
        assure_dir_exist( dirname );
        offscreen::save_guard::protect( filename.get_unrelative_path() );
        write_to_file( filename, [&]( std::ostream & fout ) {
            fout << s;
        } );
    }

    if( all_uniform && reverted_to_uniform ) {
        if( z ) {
            if( !z->delete_files( { filename.get_relative_path().filename() } ) ) {
                throw std::runtime_error( "Failed to remove reverted map" );
            }
        } else {
            std::filesystem::remove( filename.get_unrelative_path() );
        }
    }
    if( z ) {
        cata_path tmp_path = zzip_name + ".tmp";
        if( z->compact_to( tmp_path.get_unrelative_path(), 2.0 ) ) {
            z.reset();
            if( !rename_file( tmp_path, zzip_name ) ) {
                throw std::runtime_error( "Failed to replace map archive" );
            }
        }
    }
}

// We're reading in way too many entities here to mess around with creating sub-objects and
// seeking around in them, so we're using the json streaming API.
submap *mapbuffer::unserialize_submaps( const tripoint_abs_sm &p )
{
    const simulation_performance::scope perf_io( simulation_performance::phase::io );
    // Map the tripoint to the submap quad that stores it.
    const tripoint_abs_omt om_addr = project_to<coords::omt>( p );
    const cata_path dirname = find_dirname( om_addr );
    std::string file_name = quad_file_name( om_addr );
    std::filesystem::path file_name_path = std::filesystem::u8path( file_name );
    cata_path quad_path = dirname / file_name;

    bool read = [&] {
        if( this == &MAPBUFFER ) {
            if( auto data = take_prepared_quad( om_addr ) ) {
                deserialize( *data );
                return true;
            }
        }
        if( world_generator->active_world->has_compression_enabled() )
        {
            cata_path zzip_name = dirname;
            zzip_name += zzip_suffix;
            if( !file_exist( zzip_name ) ) {
                return false;
            }

            std::optional<zzip> z = zzip::load( zzip_name.get_unrelative_path(),
                                                ( PATH_INFO::world_base_save_path() / "maps.dict" ).get_unrelative_path() );
            if( !z ) {
                debugmsg( "Failed to load submaps from %s, could not open zzip.",
                          zzip_name.generic_u8string().c_str() );
                return false;
            }
            if( !z->has_file( file_name_path ) ) {
                return false;
            }
            std::vector<std::byte> contents = z->get_file( file_name_path );
            std::string_view string_contents{ reinterpret_cast<char *>( contents.data() ), contents.size() };
            JsonValue jsin = json_loader::from_string( std::string( string_contents ) );
            try {
                deserialize( jsin );
            } catch( std::exception &err ) {
                debugmsg( _( "Failed to read from \"%1$s\": %2$s" ), zzip_name.generic_u8string() + ":" + file_name,
                          err.what() );
                return false;
            }
            return true;
        } else
        {
            return read_from_file_optional_json( quad_path, [this]( const JsonValue & jsin ) {
                deserialize( jsin );
            } );

        }
    }();

    if( !read ) {
        return nullptr;
    }

    // fill in uniform submaps that were not serialized. Note that failure as a result of it
    // not being uniform is OK and results in any missing uniform submaps being generated.
    oter_id const oid = overmap_buffer.ter( om_addr );
    generate_uniform_omt( project_to<coords::sm>( om_addr ), oid );
    if( submaps.count( p ) == 0 ) {
        debugmsg( "file %s did not contain the expected submap %s for non-uniform terrain %s",
                  quad_path.generic_u8string(), p.to_string(), oid.id().str() );
    }

    return submaps[ p ].get();
}

void mapbuffer::deserialize( const JsonArray &ja )
{
    for( JsonObject submap_json : ja ) {
        std::unique_ptr<submap> sm = std::make_unique<submap>();
        tripoint_abs_sm submap_coordinates;
        int version = 0;
        // We have to read version first because the iteration order of json members is undefined.
        if( submap_json.has_int( "version" ) ) {
            version = submap_json.get_int( "version" );
        }
        for( JsonMember submap_member : submap_json ) {
            std::string submap_member_name = submap_member.name();
            if( submap_member_name == "coordinates" ) {
                JsonArray coords_array = submap_member;
                tripoint_abs_sm loc{ coords_array.next_int(), coords_array.next_int(), coords_array.next_int() };
                submap_coordinates = loc;
            } else {
                sm->load( submap_member, submap_member_name, version );
            }
        }

        if( !add_submap( submap_coordinates, sm ) ) {
            debugmsg( "submap %s was already loaded", submap_coordinates.to_string() );
        }
    }
}
