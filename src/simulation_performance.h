#pragma once
#ifndef CATA_SRC_SIMULATION_PERFORMANCE_H
#define CATA_SRC_SIMULATION_PERFORMANCE_H

#include <array>
#include <chrono>
#include <cstdint>
#include <string>

namespace simulation_performance
{
// Each interval is charged only to its innermost phase. Map I/O is kept
// separate from simulation even when a map shift causes a catch-up.
enum class phase : int {
    outside, map_load, map_shift, map_update, region, animal, npc, monster, fire, history,
    restore, other,
    io, generation, cache, vision, spawn, vehicle, ai, render,
    fov, fov_cast, fov_ledges, visibility, sunlight, lighting,
    memory_prepare, memory_scan, memory_deferred, tiles, present, count
};

struct result {
    double total_ms = 0;
    double sim_ms = 0;
    double map_ms = 0;
    double io_ms = 0;
    double gen_ms = 0;
    double cache_ms = 0;
    double vision_ms = 0;
    double spawn_ms = 0;
    double vehicle_ms = 0;
    double ai_ms = 0;
    double render_ms = 0;
    double rest_ms = 0;
    // Exclusive details of cache_ms and render_ms. vision_ms is overmap sight.
    double fov_ms = 0;
    double visibility_ms = 0;
    double sunlight_ms = 0;
    double lighting_ms = 0;
    double cache_other_ms = 0;
    double memory_prepare_ms = 0;
    double memory_scan_ms = 0;
    double memory_deferred_ms = 0;
    double tiles_ms = 0;
    double present_ms = 0;
    double render_other_ms = 0;
    int fov_calls = 0;
    int visibility_layers = 0;
    int light_calls = 0;
    int memory_scans = 0;
    int memory_deferred_scans = 0;
    int tile_draws = 0;
    int present_calls = 0;
    int io_reads = 0;
    int io_hits = 0;
    int generations = 0;
    int shifts = 0;
    int loads = 0;
};

class sample
{
    public:
        explicit sample( const std::string &action );
        sample( const sample & ) = delete;
        sample &operator=( const sample & ) = delete;
        ~sample();
        result finish();
    private:
        friend class scope;
        friend void submap_hit();
        using clock = std::chrono::steady_clock;
        std::string action;
        phase current = phase::outside;
        clock::time_point started;
        clock::time_point last;
        std::array<clock::duration, static_cast<int>( phase::count )> elapsed{};
        std::int64_t scanned = 0;
        std::int64_t processed = 0;
        std::int64_t steps = 0;
        result stats;
        void change( phase next );
};

class scope
{
    public:
        explicit scope( phase next );
        ~scope();
        scope( const scope & ) = delete;
        scope &operator=( const scope & ) = delete;
    private:
        sample *owner;
        phase previous = phase::outside;
};

void submap_hit();
void start_action( const char *name );
void finish_action();
bool measuring();
} // namespace simulation_performance

#endif // CATA_SRC_SIMULATION_PERFORMANCE_H
