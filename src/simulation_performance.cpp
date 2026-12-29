#include "simulation_performance.h"

#include <algorithm>
#include <optional>

#include "animal_region.h"
#include "automation_telemetry.h"
#include "json.h"
#include "mapbuffer.h"
#include "vehicle_performance.h"

namespace simulation_performance
{
namespace
{
// All measured work runs on the game thread. A test may also create a
// sample directly without enabling automation or writing telemetry.
thread_local sample *active = nullptr;
std::optional<sample> action_sample;

struct vehicle_counters {
    int vehicle_steps = 0;
    int vehicle_redraws = 0;
    int vehicle_skipped = 0;
    int cache_local = 0;
    int cache_full = 0;
    int cache_tiles = 0;
    int cache_rebuild_tiles = 0;
};
thread_local vehicle_counters travel;

// Only advertise an exact MSVC switch when the build explicitly supplied it.
constexpr const char *build_mode()
{
#if defined(_MSC_VER) && defined(CDDA_PERF_O2)
    return "MSVC /O2";
#elif defined(_MSC_VER) && defined(CDDA_PERF_OD)
    return "MSVC /Od";
#elif defined(_MSC_VER)
    return "MSVC";
#elif defined(__OPTIMIZE__)
    return "optimized";
#else
    return "unoptimized";
#endif
}
} // namespace

sample::sample( const std::string &name ) : action( name )
{
    if( !active ) {
        const auto work = animal_region::performance();
        scanned = work.scanned;
        processed = work.processed;
        steps = work.steps;
        travel = {};
        active = this;
        started = last = clock::now();
    }
}

sample::~sample()
{
    if( active == this ) {
        active = nullptr;
    }
}

void sample::change( phase next )
{
    const auto now = clock::now();
    elapsed[static_cast<int>( current )] += now - last;
    last = now;
    current = next;
}

scope::scope( phase next ) : owner( active )
{
    if( owner ) {
        previous = owner->current;
        owner->change( next );
        owner->stats.shifts += next == phase::map_shift;
        owner->stats.loads += next == phase::map_load;
        owner->stats.io_reads += next == phase::io;
        owner->stats.generations += next == phase::generation;
        owner->stats.fov_calls += next == phase::fov;
        owner->stats.visibility_layers += next == phase::visibility;
        owner->stats.light_calls += next == phase::lighting;
        owner->stats.memory_scans += next == phase::memory_scan;
        owner->stats.memory_deferred_scans += next == phase::memory_deferred;
        owner->stats.tile_draws += next == phase::tiles;
        owner->stats.present_calls += next == phase::present;
    }
}

scope::~scope()
{
    if( owner && owner == active ) {
        owner->change( previous );
    }
}

result sample::finish()
{
    if( active != this ) {
        return stats;
    }
    change( phase::outside );
    active = nullptr;
    const auto ms = [&]( phase p ) {
        return std::chrono::duration<double, std::milli>( elapsed[static_cast<int>( p )] ).count();
    };
    stats.total_ms = std::chrono::duration<double, std::milli>( last - started ).count();
    stats.map_ms = ms( phase::map_load ) + ms( phase::map_shift ) + ms( phase::map_update );
    stats.sim_ms = ms( phase::region ) + ms( phase::animal ) + ms( phase::npc ) +
                   ms( phase::monster ) + ms( phase::fire ) + ms( phase::history ) +
                   ms( phase::restore ) + ms( phase::other );
    stats.io_ms = ms( phase::io );
    stats.gen_ms = ms( phase::generation );
    stats.fov_ms = ms( phase::fov ) + ms( phase::fov_cast ) + ms( phase::fov_ledges );
    stats.visibility_ms = ms( phase::visibility );
    stats.sunlight_ms = ms( phase::sunlight );
    stats.lighting_ms = ms( phase::lighting );
    stats.cache_other_ms = ms( phase::cache );
    stats.cache_ms = stats.fov_ms + stats.visibility_ms + stats.sunlight_ms +
                     stats.lighting_ms + stats.cache_other_ms;
    stats.vision_ms = ms( phase::vision );
    stats.spawn_ms = ms( phase::spawn );
    stats.vehicle_ms = ms( phase::vehicle );
    stats.ai_ms = ms( phase::ai );
    stats.memory_prepare_ms = ms( phase::memory_prepare );
    stats.memory_scan_ms = ms( phase::memory_scan );
    stats.memory_deferred_ms = ms( phase::memory_deferred );
    stats.tiles_ms = ms( phase::tiles );
    stats.present_ms = ms( phase::present );
    stats.render_other_ms = ms( phase::render );
    stats.render_ms = stats.memory_prepare_ms + stats.memory_scan_ms + stats.memory_deferred_ms +
                      stats.tiles_ms + stats.present_ms + stats.render_other_ms;
    stats.rest_ms = ms( phase::outside );
    if( automation::telemetry::recording() ) {
        const auto work = animal_region::performance();
        automation::telemetry::emit( "timing", "主线程性能采样", [&]( JsonOut &out ) {
            out.member( "action", action );
            out.member( "build", build_mode() );
            out.member( "vehicle_steps", travel.vehicle_steps );
            out.member( "vehicle_redraws", travel.vehicle_redraws );
            out.member( "vehicle_skipped", travel.vehicle_skipped );
            out.member( "cache_local", travel.cache_local );
            out.member( "cache_full", travel.cache_full );
            out.member( "cache_tiles", travel.cache_tiles );
            out.member( "cache_rebuild_tiles", travel.cache_rebuild_tiles );
            // Idle work occurs between samples. Report cumulative counters
            // separately, never charge its time to the following action.
            const map_prefetch_stats ahead = MAPBUFFER.prefetch_stats();
            out.member( "prefetch_queued", ahead.queued );
            out.member( "prefetch_probes", ahead.probes );
            out.member( "prefetch_prepared", ahead.prepared );
            out.member( "prefetch_hits", ahead.hits );
            out.member( "prefetch_discarded", ahead.discarded );
            out.member( "prefetch_pending", ahead.pending );
            out.member( "prefetch_ms", ahead.elapsed_ms );
            out.member( "io_ms", stats.io_ms );
            out.member( "gen_ms", stats.gen_ms );
            out.member( "cache_ms", stats.cache_ms );
            out.member( "vision_ms", stats.vision_ms );
            out.member( "spawn_ms", stats.spawn_ms );
            out.member( "vehicle_ms", stats.vehicle_ms );
            out.member( "ai_ms", stats.ai_ms );
            out.member( "render_ms", stats.render_ms );
            out.member( "fov_ms", stats.fov_ms );
            out.member( "visibility_ms", stats.visibility_ms );
            out.member( "sunlight_ms", stats.sunlight_ms );
            out.member( "lighting_ms", stats.lighting_ms );
            out.member( "cache_other_ms", stats.cache_other_ms );
            out.member( "memory_prepare_ms", stats.memory_prepare_ms );
            out.member( "memory_scan_ms", stats.memory_scan_ms );
            out.member( "memory_deferred_ms", stats.memory_deferred_ms );
            out.member( "tiles_ms", stats.tiles_ms );
            out.member( "present_ms", stats.present_ms );
            out.member( "render_other_ms", stats.render_other_ms );
            out.member( "fov_calls", stats.fov_calls );
            out.member( "visibility_layers", stats.visibility_layers );
            out.member( "light_calls", stats.light_calls );
            out.member( "memory_scans", stats.memory_scans );
            out.member( "memory_deferred_scans", stats.memory_deferred_scans );
            out.member( "tile_draws", stats.tile_draws );
            out.member( "present_calls", stats.present_calls );
            out.member( "fov_cast_ms", ms( phase::fov_cast ) );
            out.member( "fov_ledges_ms", ms( phase::fov_ledges ) );
            out.member( "rest_ms", stats.rest_ms );
            out.member( "io_reads", stats.io_reads );
            out.member( "io_hits", stats.io_hits );
            out.member( "generations", stats.generations );
            out.member( "total_ms", stats.total_ms );
            out.member( "sim_ms", stats.sim_ms );
            out.member( "map_ms", stats.map_ms );
            out.member( "region_ms", ms( phase::region ) );
            out.member( "animal_ms", ms( phase::animal ) );
            out.member( "npc_ms", ms( phase::npc ) );
            out.member( "monster_ms", ms( phase::monster ) );
            out.member( "fire_ms", ms( phase::fire ) );
            out.member( "history_ms", ms( phase::history ) );
            out.member( "restore_ms", ms( phase::restore ) );
            out.member( "other_sim_ms", ms( phase::other ) );
            out.member( "shifts", stats.shifts );
            out.member( "loads", stats.loads );
            out.member( "records", work.records );
            out.member( "remote", work.remote );
            out.member( "pending", work.pending );
            out.member( "departures", work.departures );
            out.member( "scanned", std::max<std::int64_t>( 0, work.scanned - scanned ) );
            out.member( "processed", std::max<std::int64_t>( 0, work.processed - processed ) );
            out.member( "steps", std::max<std::int64_t>( 0, work.steps - steps ) );
        } );
    }
    return stats;
}

void vehicle_step()
{
    if( active ) {
        ++travel.vehicle_steps;
    }
}

void vehicle_redraw()
{
    if( active ) {
        ++travel.vehicle_redraws;
    }
}

void vehicle_skipped()
{
    if( active ) {
        ++travel.vehicle_skipped;
    }
}

void vehicle_cache_update( bool local, int tiles, int full_tiles )
{
    if( active ) {
        if( local ) {
            ++travel.cache_local;
        } else {
            ++travel.cache_full;
        }
        travel.cache_tiles += tiles;
        travel.cache_rebuild_tiles += full_tiles;
    }
}

void submap_hit()
{
    if( active ) {
        ++active->stats.io_hits;
    }
}

bool measuring()
{
    return active != nullptr;
}

void start_action( const char *name )
{
    if( !active && automation::telemetry::recording() ) {
        action_sample.emplace( name );
    }
}

void finish_action()
{
    if( action_sample ) {
        action_sample->finish();
        action_sample.reset();
    }
}
} // namespace simulation_performance
