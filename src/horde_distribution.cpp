#include "horde_region.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "avatar.h"
#include "basecamp.h"
#include "calendar.h"
#include "clzones.h"
#include "creature_tracker.h"
#include "horde_simulation.h"
#include "line.h"
#include "map.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "monster.h"
#include "mtype.h"
#include "offscreen_events.h"
#include "options.h"
#include "overmap.h"
#include "overmapbuffer.h"
#include "point.h"
#include "submap.h"
#include "trap.h"
#include "type_id.h"
#include "vpart_position.h"

namespace horde_region
{
namespace
{
constexpr int side = 8 * SEEX;
constexpr int count = side * side;
static_assert( SEEX == SEEY, "Distribution needs square submaps" );

int tile( int index )
{
    return index % side / ( SEEX * 2 ) + 4 * ( index / side / ( SEEY * 2 ) );
}

int period( int seconds )
{
    // A single draw at return, regardless of how many deadlines passed.
    if( seconds < 21600 ) {
        return 0;
    }
    if( seconds < 86400 ) {
        return seconds / 10800;
    }
    if( seconds < 604800 ) {
        return 8 + ( seconds - 86400 ) / 43200;
    }
    return 20 + ( seconds - 604800 ) / 86400;
}

struct candidate {
    monster *mon;
    std::string id;
    int age;
};

struct batch {
    overmap *owner = nullptr;
    std::vector<candidate> units;
    std::vector<tripoint_abs_ms> reserved;
};

struct patch {
    std::array<std::vector<int>, 16> cells;
    int anchor = -1;
    int followers = 0;
    int initial = 0;
    bool open = false;
};

// Partition the loaded part of one region by four-way outdoor connectivity.
// A road on the far side of a solid wall cannot attract a zombie through it.
class layout
{
    public:
        layout( const tripoint_abs_ms &where, map &m ) :
            key( where ), here( m ), weights( terrain_weights( key ) ) {
            for( int i = 0; i < 16; ++i ) {
                const auto at = project_to<coords::omt>( key ) + point( i % 4, i / 4 );
                if( weights[i] && protected_site( at ) ) {
                    weights[i] = 0;
                }
            }
        }

        void run( batch &b ) {
            // Keep source squares reserved until the ordinary handoff has
            // completed. A failure can never strand two owners on one tile.
            for( const auto &pos : b.reserved ) {
                reserve( index( pos ) );
            }
            std::sort( b.units.begin(), b.units.end(), []( const candidate &a, const candidate &b ) {
                return a.id < b.id;
            } );
            for( const auto &unit : b.units ) {
                if( !assign( *b.owner, unit, b.units.size() ) ) {
                    ++changes.held;
                }
            }
            record_layout( key, changes );
        }

    private:
        const tripoint_abs_ms key;
        map &here;
        density_grid weights;
        layout_changes changes;
        std::vector<int> component = std::vector<int>( count, -1 );
        std::vector<int> clearance = std::vector<int>( count, 9 );
        std::vector<patch> patches;

        static bool protected_site( const tripoint_abs_omt &at ) {
            const auto &loaded = overmap_buffer.loaded_overmaps();
            for( int x : { -1, 1 } ) {
                for( int y : { -1, 1 } ) {
                    const auto it = loaded.find( project_to<coords::om>( at.xy() + point( x, y ) ) );
                    if( it != loaded.end() ) {
                        for( const auto &camp : it->second->camps ) {
                            if( square_dist( camp.camp_omt_pos(), at ) <= 1 ) {
                                return true;
                            }
                        }
                    }
                }
            }
            return false;
        }

        int index( const tripoint_abs_ms &p ) const {
            return p.x() - key.x() + side * ( p.y() - key.y() );
        }

        tripoint_abs_ms position( int i ) const {
            return key + point( i % side, i / side );
        }

        void reserve( int i ) {
            for( int y = std::max( 0, i / side - 8 ); y <= std::min( side - 1, i / side + 8 ); ++y ) {
                for( int x = std::max( 0, i % side - 8 ); x <= std::min( side - 1, i % side + 8 ); ++x ) {
                    int &d = clearance[y * side + x];
                    d = std::min( d, std::max( std::abs( x - i % side ), std::abs( y - i / side ) ) );
                }
            }
        }

        bool passable( int i ) const {
            const auto abs = position( i );
            if( !weights[tile( i )] || !here.inbounds( abs ) ) {
                return false;
            }
            const auto p = here.get_bub( abs );
            return here.is_outside( p ) && here.passable( p ) && !here.veh_at( p ) &&
                   here.tr_at( p ).is_null() && !here.dangerous_field_at( p ) &&
                   !here.has_flag( ter_furn_flag::TFLAG_NO_FLOOR, p ) &&
                   !here.has_flag( ter_furn_flag::TFLAG_SWIMMABLE, p ) &&
                   !here.has_flag( ter_furn_flag::TFLAG_DEEP_WATER, p );
        }

        int flood( int start ) {
            if( component[start] != -1 ) {
                return component[start];
            }
            const int id = static_cast<int>( patches.size() );
            std::vector<int> queue;
            const auto try_add = [&]( int i ) {
                if( component[i] == -1 ) {
                    component[i] = -2;
                    if( passable( i ) ) {
                        component[i] = id;
                        queue.push_back( i );
                    }
                }
            };
            try_add( start );
            if( queue.empty() ) {
                return -2;
            }
            patch &part = patches.emplace_back();
            for( size_t n = 0; n < queue.size(); ++n ) {
                const int i = queue[n];
                part.cells[tile( i )].push_back( i );
                if( i % side == 0 || i % side == side - 1 || i < side || i >= count - side ) {
                    part.open = true;
                }
                if( i % side > 0 ) {
                    try_add( i - 1 );
                }
                if( i % side < side - 1 ) {
                    try_add( i + 1 );
                }
                if( i >= side ) {
                    try_add( i - side );
                }
                if( i < count - side ) {
                    try_add( i + side );
                }
            }
            return id;
        }

        bool destination( const candidate &unit, int i, int spacing ) const {
            if( clearance[i] < spacing ) {
                return false;
            }
            const auto abs = position( i );
            const auto p = here.get_bub( abs );
            const avatar &u = get_avatar();
            // On a long teleport the avatar is still on the previous map.
            // The old sight cache cannot describe the new map.
            if( here.inbounds( u.pos_abs() ) ) {
                if( rl_dist( abs, u.pos_abs() ) < 24 || u.sees( here, p ) ) {
                    return false;
                }
            } else if( square_dist( p, tripoint_bub_ms( HALF_MAPSIZE_X, HALF_MAPSIZE_Y, 0 ) ) < 24 ) {
                return false;
            }
            const int limit = unit.age < 21600 ? 24 : unit.age < 86400 ? 48 : side;
            const int distance = square_dist( abs, unit.mon->pos_abs() );
            if( distance < 3 || distance > limit ||
                get_creature_tracker().creature_at<Creature>( p ) ||
                zone_manager::get_manager().get_zone_at( abs ) || !unit.mon->can_move_to( p ) ) {
                return false;
            }
            const submap *sm = MAPBUFFER.lookup_submap( project_to<coords::sm>( abs ) );
            return sm && !sm->camp && sm->partial_constructions.empty();
        }

        bool assign( overmap &om, const candidate &unit, size_t population ) {
            // A pending restoration may be retried while the bubble is still
            // here. Only a subsequent real departure can earn another layout.
            horde_simulation::mark_open( *unit.mon, false );
            if( get_creature_tracker().creature_at<Creature>( unit.mon->pos_abs() ) ) {
                return false;
            }
            const int start = index( unit.mon->pos_abs() );
            const int group = flood( start );
            if( group < 0 || !patches[group].open ) {
                return false;
            }
            patch &part = patches[group];
            unsigned seed = 2166136261U;
            for( unsigned char c : unit.id ) {
                seed = ( seed ^ c ) * 16777619U;
            }
            std::minstd_rand rng( seed ^ ( 2654435761U * period( unit.age ) ) );
            int chosen = -1;
            bool joined = false;
            if( part.followers > 0 && unit.age >= 21600 ) {
                for( int k = 0; k < 12; ++k ) {
                    const int x = part.anchor % side + static_cast<int>( rng() % 9 ) - 4;
                    const int y = part.anchor / side + static_cast<int>( rng() % 9 ) - 4;
                    const int i = x + y * side;
                    if( x >= 0 && x < side && y >= 0 && y < side && component[i] == group &&
                        destination( unit, i, 1 ) ) {
                        chosen = i;
                        joined = true;
                        break;
                    }
                }
            }
            density_grid cdf = {};
            int mass = 0;
            for( int j = 0; j < 16; ++j ) {
                mass += weights[j] * static_cast<int>( part.cells[j].size() );
                cdf[j] = mass;
            }
            if( mass == 0 ) {
                return false;
            }
            const int preferred = 3 + rng() % 6;
            for( int k = 0; chosen < 0 && k < 48; ++k ) {
                const int roll = rng() % mass;
                const int t = static_cast<int>( std::upper_bound( cdf.begin(), cdf.end(), roll ) - cdf.begin() );
                const auto &cells = part.cells[t];
                const int i = cells[rng() % cells.size()];
                if( destination( unit, i, k < 24 ? preferred : k < 40 ? 3 : 1 ) ) {
                    chosen = i;
                }
            }
            if( chosen < 0 ) {
                return false;
            }
            // Transfer the existing node; never synthesize a second creature.
            auto &stored = om.monster_map;
            const auto old_key = project_remain<coords::om>( unit.mon->pos_abs_sm() ).remainder_tripoint;
            const auto range = stored.equal_range( old_key );
            const auto it = std::find_if( range.first, range.second, [&]( const auto &entry ) {
                return &entry.second == unit.mon;
            } );
            if( it == range.second ) {
                return false;
            }
            auto node = stored.extract( it );
            node.mapped().spawn( position( chosen ) );
            node.key() = project_remain<coords::om>( node.mapped().pos_abs_sm() ).remainder_tripoint;
            stored.insert( std::move( node ) );
            reserve( chosen );
            changes.crossed += tile( start ) != tile( chosen );
            if( joined ) {
                if( part.anchor >= 0 && part.followers == part.initial ) {
                    ++changes.clusters;
                    --changes.scattered;
                    ++changes.clustered;
                }
                --part.followers;
                ++changes.clustered;
            } else {
                ++changes.scattered;
                if( population >= 8 && unit.age >= 21600 && !part.followers &&
                    weights[tile( chosen )] >= 10 && rng() % 10 == 0 ) {
                    part.anchor = chosen;
                    part.initial = part.followers = 1 + rng() % 4;
                }
            }
            return true;
        }
};
} // namespace

void redistribute()
{
    if( !get_option<bool>( "OFFSCREEN_SIMULATION" ) ) {
        return;
    }
    map &here = get_map();
    std::map<tripoint_abs_ms, batch> batches;
    const auto &loaded = overmap_buffer.loaded_overmaps();
    const auto base = here.get_abs_sub();
    for( int y = 0; y < here.getmapsize(); ++y ) {
        for( int x = 0; x < here.getmapsize(); ++x ) {
            const auto pos = base + point( x, y );
            const auto split = project_remain<coords::om>( pos );
            const auto found = loaded.find( project_to<coords::om>( pos.xy() ) );
            if( found == loaded.end() ) {
                continue;
            }
            overmap &om = *found->second;
            const auto range = om.monster_map.equal_range( split.remainder_tripoint );
            for( auto it = range.first; it != range.second; ++it ) {
                monster &mon = it->second;
                if( mon.pos_abs_sm() != pos || !here.inbounds( mon.pos_abs() ) ) {
                    continue;
                }
                batch &b = batches[origin( mon.pos_abs() )];
                b.owner = &om;
                b.reserved.push_back( mon.pos_abs() );
                const int age = horde_simulation::age_seconds( mon );
                if( age < 1800 || mon.get_speed() <= 30 || !horde_simulation::can_rejoin( mon ) || mon.has_dest() ||
                    mon.movement_impaired() || mon.has_flag( mon_flag_AQUATIC ) ) {
                    continue;
                }
                const std::string id = offscreen::identity( mon );
                if( !offscreen::engaged( pos, id ) ) {
                    b.units.push_back( { &mon, id, age } );
                }
            }
        }
    }
    for( auto &[key, b] : batches ) {
        if( !b.units.empty() ) {
            here.build_outside_cache( 0 );
            layout( key, here ).run( b );
        }
    }
}
} // namespace horde_region
