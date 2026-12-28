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
    io, generation, cache, vision, spawn, vehicle, ai, render, count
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
