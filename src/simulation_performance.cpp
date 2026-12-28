#include "simulation_performance.h"

#include <algorithm>
#include <optional>

#include "animal_region.h"
#include "automation_telemetry.h"
#include "json.h"

namespace simulation_performance
{
namespace
{
// All measured work runs on the game thread. A test may also create a
// sample directly without enabling automation or writing telemetry.
thread_local sample *active = nullptr;
std::optional<sample> action_sample;
} // namespace

sample::sample( const std::string &name ) : action( name )
{
    if( !active ) {
        const auto work = animal_region::performance();
        scanned = work.scanned;
        processed = work.processed;
        steps = work.steps;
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
    stats.map_ms = ms( phase::map_load ) + ms( phase::map_shift );
    stats.sim_ms = ms( phase::region ) + ms( phase::animal ) + ms( phase::npc ) +
                   ms( phase::monster ) + ms( phase::fire ) + ms( phase::history ) +
                   ms( phase::restore ) + ms( phase::other );
    if( automation::telemetry::recording() ) {
        const auto work = animal_region::performance();
        automation::telemetry::emit( "timing", "主线程性能采样", [&]( JsonOut &out ) {
            out.member( "action", action );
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
