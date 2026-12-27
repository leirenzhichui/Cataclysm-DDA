#include "offscreen_save.h"

#include <fstream>
#include <regex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace offscreen
{
namespace
{
save_guard *writer = nullptr;
constexpr char pending[] = ".offscreen-pending-v1";
constexpr char done[] = ".offscreen-done-v1";

// Never interpret arbitrary paths from a downloaded save as restore targets.
void validate( const fs::path &root, const fs::path &relative )
{
    static const std::regex allowed(
        R"(master\.gsav|#[A-Za-z0-9_+=-]+\.sav(\.zzip)?|o\.-?\d+\.-?\d+|overmaps/o\.-?\d+\.-?\d+\.zzip|maps/-?\d+\.-?\d+\.-?\d+(\.zzip|/-?\d+\.-?\d+\.-?\d+\.map))" );
    if( !std::regex_match( relative.generic_u8string(), allowed ) ) {
        throw std::runtime_error( "Unexpected offscreen save target: " + relative.generic_u8string() );
    }
    fs::path path = root;
    for( const auto &part : relative ) {
        path /= part;
        if( fs::is_symlink( path ) ) {
            throw std::runtime_error( "Linked offscreen save target" );
        }
    }
}

void finish( const fs::path &world )
{
    fs::rename( world / pending, world / done );
    // After the rename a partial cleanup can never replay a committed save.
    std::error_code ignored;
    fs::remove_all( world / done, ignored );
}
} // namespace

bool save_guard::recover( const fs::path &world )
{
    const fs::path journal = world / pending;
    if( writer || fs::is_symlink( journal ) || fs::is_symlink( world / done ) ) {
        throw std::runtime_error( "Unsafe or busy offscreen save journal" );
    }
    fs::remove_all( world / done );
    if( !fs::exists( journal ) ) {
        return false;
    }
    std::vector<std::pair<fs::path, fs::path>> entries;
    for( const auto &entry : fs::recursive_directory_iterator( journal ) ) {
        if( entry.is_symlink() || ( !entry.is_regular_file() && !entry.is_directory() ) ) {
            throw std::runtime_error( "Invalid offscreen save journal" );
        }
        const fs::path &src = entry.path();
        if( entry.is_directory() || src.extension() == ".part" ) {
            continue;
        }
        fs::path relative = src.lexically_relative( journal );
        if( src.extension() != ".old" && src.extension() != ".absent" ) {
            throw std::runtime_error( "Unknown offscreen save record" );
        }
        relative.replace_extension();
        validate( world, relative );
        entries.emplace_back( src, world / relative );
    }
    // Keep every preimage until the entire restore completes. A second
    // interruption during restoration must be safe to retry.
    for( const auto &[src, dst] : entries ) {
        if( src.extension() == ".absent" ) {
            if( fs::is_regular_file( dst ) ) {
                fs::remove( dst );
            }
        } else {
            fs::create_directories( dst.parent_path() );
            const fs::path tmp = fs::path( src ) += ".part";
            fs::remove( tmp );
            fs::copy_file( src, tmp );
            fs::rename( tmp, dst );
        }
    }
    finish( world );
    return true;
}

save_guard::save_guard( const fs::path &world, bool enabled ) : root( world )
{
    recover( root );
    if( enabled ) {
        fs::create_directories( root / pending );
        writer = this;
    }
}

void save_guard::protect( const fs::path &file )
{
    if( !writer || writer->saved.count( file ) ) {
        return;
    }
    const fs::path relative = file.lexically_relative( writer->root );
    validate( writer->root, relative );
    const fs::path base = writer->root / pending / relative;
    fs::create_directories( base.parent_path() );
    if( fs::exists( file ) ) {
        const fs::path tmp = fs::path( base ) += ".part";
        fs::copy_file( file, tmp );
        fs::rename( tmp, fs::path( base ) += ".old" );
    } else {
        std::ofstream marker;
        marker.exceptions( std::ios::failbit | std::ios::badbit );
        marker.open( fs::path( base ) += ".absent" );
        marker.close();
    }
    writer->saved.insert( file );
}

void save_guard::commit()
{
    if( writer == this ) {
        finish( root );
        writer = nullptr;
    }
}

save_guard::~save_guard()
{
    if( writer == this ) {
        writer = nullptr;
        try {
            recover( root );
        } catch( const std::exception & ) {
            // Preserve the journal. The next load/save will retry or fail closed.
        }
    }
}
} // namespace offscreen
