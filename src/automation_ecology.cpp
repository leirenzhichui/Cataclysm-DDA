#include "automation_ecology.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "animal_habitat.h"
#include "animal_needs.h"
#include "animal_population.h"
#include "avatar.h"
#include "calendar.h"
#include "creature_tracker.h"
#include "field.h"
#include "field_type.h"
#include "item.h"
#include "game.h"
#include "json.h"
#include "map.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "mapdata.h"
#include "math_parser_diag_value.h"
#include "monster.h"
#include "mtype.h"
#include "offscreen_events.h"
#include "submap.h"

namespace automation::ecology
{
namespace
{
constexpr int radius = 4;
constexpr int width = radius * 2 + 1;
struct counts {
    int initial = 0;
    int born = 0;
    int dead = 0;
    int entered = 0;
    int left = 0;
    int added = 0;
    int abstracted = 0;
    int realized = 0;
    int juvenile_abstracted = 0;
    int juvenile_realized = 0;
    int spread = 0;
    int arrival = 0;
    int starved = 0;
    int old_age = 0;
    int hunted = 0;
    int predator_local = 0;
    int predator_range = 0;
    int predator_kill = 0;
    int predator_carrion = 0;
    int juvenile_initial = 0;
    int juvenile_born = 0;
    int juvenile_matured = 0;
    int juvenile_dead = 0;
    int juvenile_starved = 0;
    int juvenile_in = 0;
    int juvenile_out = 0;
    int pup_meals = 0;
};
struct population {
    int alive = 0;
    int young = 0;
    int descendants = 0;
    int max_generation = 0;
    int reserve = 0;
    int hungry = 0;
};
struct snapshot {
    int turn = -1;
    int grass = 0;
    int grazed = 0;
    int stores = 0;
    int stock = 0;
    int capacity = 0;
    int prey = 0;
    int growing = 0;
    int restored = 0;
    int winter = 0;
    int fires = 0;
    int zombies = 0;
    int micros = 0;
    std::map<mtype_id, population> species;
};
struct survey {
    tripoint_abs_sm center;
    int start = -1;
    bool local = false;
    bool populated = false;
    bool dirty = false;
    std::map<mtype_id, counts> events;
    std::set<std::string> trial;
    snapshot last;
    std::deque<std::pair<int, std::map<std::string, int>>> history;
};
survey area;

bool inside( const tripoint_abs_sm &key )
{
    return key.z() == area.center.z() && std::abs( key.x() - area.center.x() ) <= radius &&
           std::abs( key.y() - area.center.y() ) <= radius;
}

bool covered()
{
    const map &here = get_map();
    const point edge( radius, radius );
    return get_avatar().posz() == area.center.z() &&
           here.inbounds( project_to<coords::ms>( area.center - edge ) ) &&
           here.inbounds( project_to<coords::ms>( area.center + edge ) );
}

mtype_id species( const monster &mon )
{
    return mon.type->age_grow > 0 && mon.type->upgrade_into && mon.type->upgrade_into.is_valid() ?
           mon.type->upgrade_into : mon.type->id;
}

bool is_juvenile( const monster &mon, const mtype_id &adult )
{
    // Naturally spawned juveniles may predate the managed growth clock.
    return adult != mon.type->id || animal_needs::juvenile( mon );
}

void sample( bool force )
{
    const int now = to_turn<int>( calendar::turn );
    if( area.start < 0 || now < area.start ) {
        return;
    }
    // Never load a remote map to read statistics. Its clocks may not have caught up.
    const bool was_local = area.local;
    area.local = covered();
    if( !area.local || ( was_local && !force && !area.dirty &&
                         now - area.last.turn < 3600 ) ) {
        return;
    }
    const auto begin = std::chrono::steady_clock::now();
    snapshot s;
    s.turn = now;
    for( const monster &mon : g->all_monsters() ) {
        if( !inside( mon.pos_abs_sm() ) || mon.is_dead() ) {
            continue;
        }
        if( mon.type->id == mtype_id( "mon_zombie" ) ) {
            ++s.zombies;
        }
        if( !animal_needs::managed( mon ) ) {
            continue;
        }
        const mtype_id id = species( mon );
        population &p = s.species[id];
        const auto state = animal_needs::inspect( mon );
        ++p.alive;
        p.young += is_juvenile( mon, id );
        const diag_value *generation = mon.maybe_get_value( "__eco_generation" );
        if( generation && generation->is_dbl() && generation->dbl() >= 1 &&
            generation->dbl() <= 2147483647 ) {
            ++p.descendants;
            p.max_generation = std::max( p.max_generation, static_cast<int>( generation->dbl() ) );
        }
        p.reserve += state.reserve;
        p.hungry += state.fullness < 25;
    }
    static const ter_str_id grazed( "t_grass_grazed" );
    static const ter_str_id grass( "t_grass" );
    static const ter_str_id tall( "t_grass_tall" );
    static const ter_str_id long_grass( "t_grass_long" );
    for( int y = -radius; y <= radius; ++y ) {
        for( int x = -radius; x <= radius; ++x ) {
            const auto key = area.center + point( x, y );
            const auto r = animal_habitat::inspect( key );
            s.stores += r.limit > 0;
            s.stock += r.portions;
            s.capacity += r.limit;
            s.prey += animal_habitat::prey_stock( key );
            s.growing += r.recovering;
            s.restored += r.restored;
            s.winter += r.winter_store;
            const submap *sm = MAPBUFFER.lookup_submap( key );
            if( !sm ) {
                area.local = false;
                return;
            }
            for( int j = 0; j < SEEY; ++j ) {
                for( int i = 0; i < SEEX; ++i ) {
                    const point_sm_ms p( i, j );
                    const ter_id t = sm->get_ter( p );
                    s.grass += t == grass || t == tall || t == long_grass;
                    s.grazed += t == grazed;
                    s.fires += sm->get_field( p ).find_field( fd_fire ) != nullptr;
                }
            }
        }
    }
    std::map<std::string, int> series;
    for( const auto &[id, p] : s.species ) {
        series[id.str()] = p.alive;
        counts &c = area.events[id];
        if( area.last.turn < 0 ) {
            c.initial = p.alive;
            c.juvenile_initial = p.young;
        }
    }
    // Coalesce repeated polls and short movements, retaining the baseline.
    auto &h = area.history;
    const int elapsed = now - area.start;
    if( !h.empty() && ( h.back().first == elapsed ||
                        ( h.size() > 1 && h.back().first / 86400 == elapsed / 86400 ) ) ) {
        h.pop_back();
    }
    if( h.size() >= 64 ) {
        h.erase( h.begin() + 1 );
    }
    h.emplace_back( elapsed, std::move( series ) );
    s.micros = std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now() - begin ).count();
    area.last = std::move( s );
    area.dirty = false;
}

void baseline()
{
    area.events.clear();
    area.history.clear();
    area.last = snapshot();
    area.start = to_turn<int>( calendar::turn );
    sample( true );
}

// Set up cohorts in separate patches. Do not clear terrain or displace existing creatures.
int place( const std::string &mode )
{
    const bool seed = mode == "populate" || mode == "paired";
    const bool fire = mode == "ignite";
    const int limit = seed ? 16 : fire ? 1 : 4;
    int groups = 0;
    int placed = 0;
    std::optional<tripoint_abs_sm> first_pack;
    map &here = get_map();
    for( int n = 0; n < width * width && groups < limit; ++n ) {
        const int k = ( n * 31 + ( seed ? 10 : 20 ) ) % ( width * width );
        const auto key = area.center + point( k % width - radius, k / width - radius );
        const auto base = project_to<coords::ms>( key );
        const submap *sm = MAPBUFFER.lookup_submap( key );
        if( !sm || rl_dist( base + point( 6, 6 ), get_avatar().pos_abs() ) < 24 ) {
            continue;
        }
        const char *id = !seed ? "mon_zombie" : groups % 8 == 3 ? "mon_wolf" :
                         groups % 4 == 1 ? "mon_deer" : groups % 4 == 2 ? "mon_squirrel" : "mon_wild_rabbit";
        const int wolves = mode == "paired" ? 2 : 1;
        // Leave a full hunting range between the two test packs.
        if( wolves == 2 && groups % 8 == 3 && first_pack && rl_dist( key, *first_pack ) < 5 ) {
            continue;
        }
        const int target = !seed ? 1 : groups % 8 == 3 ? wolves : 3;
        int count = 0;
        for( int i = 0; i < 36 && count < target; ++i ) {
            const point_sm_ms p( 3 + i % 6, 3 + i / 6 );
            const auto pos = base + p.raw();
            const auto local = here.get_bub( pos );
            if( !animal_habitat::natural_step( pos, *sm ) || !sm->get_items( p ).empty() ||
                get_creature_tracker().creature_at<Creature>( pos ) ||
                !animal_habitat::suitable_site( pos, *sm ) ) {
                continue;
            }
            if( fire ) {
                return here.add_field( local, fd_fire, 2 ) ? 1 : 0;
            }
            if( monster *mon = g->place_critter_at( mtype_id( id ), local ) ) {
                if( seed ) {
                    animal_needs::arrive( *mon );
                    area.trial.insert( offscreen::identity( *mon ) );
                }
                ++count;
            }
        }
        if( count && groups % 8 == 3 && !first_pack ) {
            first_pack = key;
        }
        groups += count > 0;
        placed += count;
    }
    return placed;
}
} // namespace

void clear()
{
    area = survey();
}

void event( const monster &mon, const std::string &type )
{
    if( area.start < 0 || !inside( mon.pos_abs_sm() ) || !animal_needs::managed( mon ) ) {
        return;
    }
    const mtype_id id = species( mon );
    counts &c = area.events[id];
    // Count every meal, even when telemetry only logs a sample. These
    // counters are written directly and need no terrain or population scan.
    if( type == "predator_local" || type == "predator_range" ) {
        ++( type == "predator_local" ? c.predator_local : c.predator_range );
        if( id.str() == "mon_wolf" && is_juvenile( mon, id ) ) {
            ++c.pup_meals;
        }
        return;
    }
    if( type == "predator_kill" ) {
        ++c.predator_kill;
        return;
    }
    if( type == "predator_carrion" ) {
        ++c.predator_carrion;
        return;
    }
    area.dirty = true;
    if( type == "birth" ) {
        ++c.born;
        c.juvenile_born += is_juvenile( mon, id );
    } else if( type == "abstracted" ) {
        ++c.abstracted;
        c.juvenile_abstracted += is_juvenile( mon, id );
    } else if( type == "realized" ) {
        ++c.realized;
        c.juvenile_realized += is_juvenile( mon, id );
    } else if( type == "juvenile_matured" ) {
        ++c.juvenile_matured;
    } else if( type == "death" ) {
        ++c.dead;
        c.juvenile_dead += is_juvenile( mon, id );
    } else if( type == "animal_restock" ) {
        ++c.added;
    } else if( type == "animal_spread" ) {
        ++c.spread;
    } else if( type == "animal_arrival" ) {
        ++c.arrival;
    } else if( type == "starved" ) {
        ++c.starved;
        // record_death / die reports the death itself exactly once.
        c.juvenile_starved += is_juvenile( mon, id );
    } else if( type == "old_age" ) {
        // Total deaths are accounted for separately by record_death / die.
        ++c.old_age;
    } else if( type == "hunted" ) {
        ++c.hunted;
    }
}

void moved( const monster &mon, const tripoint_abs_ms &from )
{
    if( area.start < 0 ) {
        return;
    }
    const bool before = inside( project_to<coords::sm>( from ) );
    const bool after = inside( mon.pos_abs_sm() );
    if( before != after && animal_needs::managed( mon ) ) {
        const mtype_id id = species( mon );
        counts &c = area.events[id];
        ++( after ? c.entered : c.left );
        if( is_juvenile( mon, id ) ) {
            ++( after ? c.juvenile_in : c.juvenile_out );
        }
        area.dirty = true;
    }
}

int command( const std::string &mode )
{
    if( mode == "start" ) {
        clear();
        area.center = get_avatar().pos_abs_sm();
        baseline();
        return 1;
    }
    if( area.start < 0 ) {
        return 0;
    }
    int changed = 0;
    if( mode == "sample" ) {
        changed = 1;
    } else if( !covered() || area.center.z() != 0 ) {
        return 0;
    } else if( ( mode == "populate" || mode == "paired" ) && !area.populated ) {
        changed = place( mode );
        area.populated = changed > 0;
        baseline();
        return changed;
    } else if( mode == "invade" || mode == "ignite" ) {
        changed = place( mode );
    } else if( mode == "hunt" ) {
        std::vector<monster *> targets;
        for( monster &mon : g->all_monsters() ) {
            const diag_value *v = mon.maybe_get_value( "__offscreen_identity" );
            if( inside( mon.pos_abs_sm() ) && v && v->is_str() && area.trial.count( v->str() ) &&
                !mon.is_dead() && animal_needs::free_wildlife( mon ) ) {
                targets.push_back( &mon );
            }
        }
        for( size_t i = 0; i < targets.size(); i += 2 ) {
            targets[i]->set_hp( 0 );
            targets[i]->die( &get_map(), nullptr );
            ++changed;
        }
        g->cleanup_dead();
    }
    sample( true );
    return changed;
}

void write( JsonOut &out )
{
    if( area.start < 0 ) {
        return;
    }
    sample( false );
    const snapshot &s = area.last;
    out.member( "ecology" );
    out.start_object();
    out.member( "center", area.center );
    out.member( "local", area.local );
    out.member( "start", area.start );
    out.member( "sampled", s.turn );
    out.member( "season", calendar::name_season( season_of_year( time_point( s.turn ) ) ) );
    out.member( "year_days", 4 * to_days<int>( calendar::season_length() ) );
    out.member( "grass", s.grass );
    out.member( "grazed", s.grazed );
    out.member( "stores", s.stores );
    out.member( "stock", s.stock );
    out.member( "capacity", s.capacity );
    out.member( "prey", s.prey );
    out.member( "winter", s.winter );
    out.member( "growing", s.growing );
    out.member( "restored", s.restored );
    out.member( "fires", s.fires );
    out.member( "zombies", s.zombies );
    out.member( "micros", s.micros );
    out.member( "history", area.history );
    animal_population::write_region( out, area.center, radius );
    out.member( "species" );
    out.start_array();
    for( const auto &[id, c] : area.events ) {
        const auto it = s.species.find( id );
        const population p = it == s.species.end() ? population{} : it->second;
        out.start_object();
        out.member( "id", id.str() );
        out.member( "name", id->nname( 1 ) );
        out.member( "initial", c.initial );
        out.member( "alive", p.alive );
        out.member( "young", p.young );
        out.member( "descendants", p.descendants );
        out.member( "max_generation", p.max_generation );
        out.member( "hungry", p.hungry );
        out.member( "reserve", p.alive ? p.reserve / p.alive : 0 );
        out.member( "born", c.born );
        out.member( "dead", c.dead );
        out.member( "in", c.entered );
        out.member( "out", c.left );
        out.member( "added", c.added );
        out.member( "abstracted", c.abstracted );
        out.member( "realized", c.realized );
        out.member( "juvenile_abstracted", c.juvenile_abstracted );
        out.member( "juvenile_realized", c.juvenile_realized );
        out.member( "spread", c.spread );
        out.member( "arrival", c.arrival );
        out.member( "starved", c.starved );
        out.member( "old_age", c.old_age );
        out.member( "hunted", c.hunted );
        out.member( "predator_local", c.predator_local );
        out.member( "predator_range", c.predator_range );
        out.member( "predator_kill", c.predator_kill );
        out.member( "predator_carrion", c.predator_carrion );
        out.member( "juvenile_initial", c.juvenile_initial );
        out.member( "juvenile_born", c.juvenile_born );
        out.member( "juvenile_matured", c.juvenile_matured );
        out.member( "juvenile_dead", c.juvenile_dead );
        out.member( "juvenile_starved", c.juvenile_starved );
        out.member( "juvenile_in", c.juvenile_in );
        out.member( "juvenile_out", c.juvenile_out );
        out.member( "pup_meals", c.pup_meals );
        out.end_object();
    }
    out.end_array();
    out.end_object();
}
} // namespace automation::ecology
