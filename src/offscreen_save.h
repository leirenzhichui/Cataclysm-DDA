#pragma once
#ifndef CATA_SRC_OFFSCREEN_SAVE_H
#define CATA_SRC_OFFSCREEN_SAVE_H

#include <filesystem>
#include <set>

namespace offscreen
{
// A single writer owns the world. Each modified core file gets one preimage
// regardless of how many submaps share the same compressed archive.
class save_guard
{
    public:
        explicit save_guard( const std::filesystem::path &world, bool enabled = true );
        save_guard( const save_guard & ) = delete;
        save_guard &operator=( const save_guard & ) = delete;
        ~save_guard();

        static void protect( const std::filesystem::path &file );
        static bool recover( const std::filesystem::path &world );
        void commit();

    private:
        std::filesystem::path root;
        std::set<std::filesystem::path> saved;
};
} // namespace offscreen

#endif
