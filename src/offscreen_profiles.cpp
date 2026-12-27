#include "offscreen_region.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "debug.h"
#include "json.h"
#include "omdata.h"
#include "type_id.h"

namespace offscreen::region
{
namespace
{
struct definition {
    rule data;
    std::vector<std::string> targets;
};

std::map<std::string, definition> definitions;
std::map<std::string, std::string> parents;
std::map<std::string, std::string> by_terrain;
std::set<std::string> conflicts;
std::vector<match> coverage;

const std::set<std::string> bases = {
    "grocery", "home", "warehouse", "settlement", "forest", "wetland", "field", "road",
    "water", "farm", "facility", "anomaly", "unknown"
};

int score( const JsonObject &obj, const std::string &key, int fallback )
{
    const int value = obj.get_int( key, fallback );
    if( value < 0 || value > 100 ) {
        obj.throw_error( key + " must be in [0,100]" );
    }
    return value;
}

std::string infer( const oter_t &ot )
{
    const auto travel = ot.get_travel_cost_type();
    if( ot.has_flag( oter_flags::bridge ) || ot.has_flag( oter_flags::road ) ||
        travel == oter_travel_cost_type::road || travel == oter_travel_cost_type::highway ||
        travel == oter_travel_cost_type::dirt_road || travel == oter_travel_cost_type::trail ) {
        return "road";
    }
    if( ot.is_river() || ot.is_lake() || ot.is_ocean() || ot.is_water() ) {
        return "water";
    }
    if( travel == oter_travel_cost_type::swamp ||
        ( ot.is_wooded() && ot.get_land_use_code() != land_use_code_forest ) ) {
        return "wetland";
    }
    if( ot.is_wooded() || travel == oter_travel_cost_type::forest ) {
        return "forest";
    }
    if( travel == oter_travel_cost_type::field ) {
        return "field";
    }
    if( ot.has_flag( oter_flags::source_farming ) ) {
        return "farm";
    }
    if( ot.has_flag( oter_flags::source_food ) && ot.has_flag( oter_flags::source_drink ) ) {
        return "grocery";
    }
    if( ot.has_flag( oter_flags::source_people ) ) {
        return "settlement";
    }
    if( ot.has_flag( oter_flags::source_medicine ) || ot.has_flag( oter_flags::source_ammo ) ||
        ot.has_flag( oter_flags::source_fuel ) ) {
        return "facility";
    }
    return "unknown";
}

void describe( JsonOut &out, const match &m )
{
    out.member( "terrain", m.terrain );
    out.member( "source", m.source );
    out.member( "method", m.method );
    out.member( "parent", m.parent );
    out.member( "profile", m.attributes.id );
    out.member( "base", m.attributes.base );
    out.member( "guard", m.guard );
}
} // namespace

void reset()
{
    definitions.clear();
    parents.clear();
    by_terrain.clear();
    conflicts.clear();
    coverage.clear();
}

// generic_factory intentionally clears the source lineage for a new ID.
// Remember the declared chain separately, including abstract and array ids.
void track_parent( const JsonObject &jo )
{
    const std::string parent = jo.get_string( "copy-from", "" );
    const auto see = [&]( const std::string &id ) {
        if( id != parent ) {
            parents[id] = parent;
        }
    };
    if( jo.has_array( "id" ) ) {
        for( const std::string &id : jo.get_string_array( "id" ) ) {
            see( id );
        }
    } else if( jo.has_string( "id" ) ) {
        see( jo.get_string( "id" ) );
    } else if( jo.has_string( "abstract" ) ) {
        see( jo.get_string( "abstract" ) );
    }
}

void load( const JsonObject &jo, const std::string &src )
{
    definition d;
    rule &r = d.data;
    r.id = jo.get_string( "id" );
    r.source = src;
    r.base = jo.get_string( "base_profile" );
    if( r.id.empty() || !bases.count( r.base ) ) {
        jo.throw_error( "Invalid history id or base_profile" );
    }
    d.targets = jo.get_string_array( "terrain" );
    if( d.targets.empty() && r.id != r.base ) {
        jo.throw_error( "Only a base template may have no terrain targets" );
    }
    const bool familiar = r.base == "home" || r.base == "grocery" || r.base == "warehouse";
    r.read_only = jo.get_bool( "read_only", !familiar );
    r.anomaly = jo.get_string( "anomaly", "" );
    const JsonObject props = jo.get_object( "properties" );
    r.resources = score( props, "resource_richness", 0 );
    r.activity = score( props, "human_activity", r.base == "grocery" ? 80 :
                        r.base == "warehouse" ? 17 : 53 );
    r.defense = score( props, "defense", 0 );
    r.fuel = score( props, "flammability", 0 );
    r.animals = score( props, "animal_activity", 0 );
    r.recovery = score( props, "recovery", 0 );
    r.settlement = props.get_bool( "settlement", false );
    const JsonObject events = jo.get_object( "events" );
    r.loot = events.get_bool( "looting", familiar );
    r.doors = events.get_bool( "doors", familiar );
    r.windows = events.get_bool( "windows", familiar );
    r.movement = events.get_bool( "movement", familiar );
    r.fire = events.get_bool( "fire", false );
    r.migration = events.get_bool( "migration", false );
    r.conflict = events.get_bool( "faction_conflict", false );
    const JsonObject guard = jo.get_object( "protect" );
    if( !guard.get_bool( "unique_npcs", true ) || !guard.get_bool( "mission_items", true ) ) {
        jo.throw_error( "Cannot disable protection of unique NPCs or mission items" );
    }
    auto existing = definitions.find( r.id );
    if( existing != definitions.end() && existing->second.data.source == src ) {
        jo.throw_error( "Duplicate history profile: " + r.id );
    }
    const std::string id = r.id;
    definitions[id] = std::move( d );
}

match classify( const oter_t &ot )
{
    match m;
    m.terrain = ot.get_type_id().str();
    const auto &sources = ot.get_type_id()->src;
    m.source = sources.empty() ? "" : sources.back().second.str();
    std::set<std::string> seen;
    std::string id = m.terrain;
    const auto parent = parents.find( id );
    if( parent != parents.end() ) {
        m.parent = parent->second;
    }
    while( !id.empty() && seen.insert( id ).second ) {
        if( conflicts.count( id ) ) {
            m.guard = "conflict";
            break;
        }
        const auto found = by_terrain.find( id );
        if( found != by_terrain.end() ) {
            m.attributes = definitions.at( found->second ).data;
            m.method = id == m.terrain ? "explicit" : "inherited";
            break;
        }
        const auto it = parents.find( id );
        id = it == parents.end() ? "" : it->second;
    }
    const std::string inferred = infer( ot );
    if( m.method.empty() ) {
        const auto fallback = definitions.find( inferred );
        if( fallback != definitions.end() ) {
            m.attributes = fallback->second.data;
        } else {
            m.attributes.id = m.attributes.base = inferred;
        }
        m.method = inferred == "unknown" ? "unknown" : "inferred";
        m.attributes.read_only = true;
    }
    rule &r = m.attributes;
    // RISK_EXTREME covers entire hospital complexes and military sites.
    // Only exact DDA frontage entries have a dedicated, bounded action.
    const bool frontage = m.method == "explicit" && m.source == "dda" && r.source == "dda" &&
                          r.base == "facility" && ( r.id == "hospital_front" ||
                                  r.id == "military_front" || r.id == "industrial_front" ||
                                  r.id == "underground_entry" );
    // A mod can redefine an existing id without inheriting its old semantics.
    // Don't apply destructive DDA defaults to a changed or sensitive terrain.
    if( m.guard.empty() && ( !r.anomaly.empty() || r.base == "anomaly" ||
                             ( ot.has_flag( oter_flags::risk_extreme ) && !frontage ) ||
                             !ot.get_entry_EOC().is_null() || !ot.get_exit_EOC().is_null() ) ) {
        m.guard = "sensitive";
    }
    if( m.guard.empty() && !r.read_only && r.source == "dda" && m.source != "dda" &&
        ( m.method != "inherited" || ( inferred != r.base && inferred != "unknown" ) ) ) {
        m.guard = "override";
    }
    if( m.method == "inherited" && r.source == "dda" &&
        ( r.id == "roadside_gas" || r.id == "roadside_farm" ) && m.guard.empty() ) {
        // Derived terrain includes quest farms, garages and roofs.
        m.guard = "special";
    }
    if( r.base == "facility" && !r.read_only && !frontage && m.guard.empty() ) {
        m.guard = "special";
    }
    if( m.guard.empty() && ( r.read_only || r.base == "unknown" ||
                             ( !frontage && !r.loot && !r.doors && !r.windows && !r.movement ) ) ) {
        m.guard = m.method == "unknown" ? "unknown" : "readonly";
    }
    return m;
}

void finalize()
{
    by_terrain.clear();
    conflicts.clear();
    coverage.clear();
    for( const auto &pair : definitions ) {
        const definition &d = pair.second;
        for( const std::string &id : d.targets ) {
            const auto prev = by_terrain.emplace( id, pair.first );
            if( prev.second || prev.first->second == pair.first ) {
                continue;
            }
            const rule &old = definitions.at( prev.first->second ).data;
            if( old.source == "dda" && d.data.source != "dda" ) {
                prev.first->second = d.data.id;
            } else if( d.data.source != "dda" || old.source == "dda" ) {
                conflicts.insert( id );
            }
        }
    }
    std::set<std::string> seen;
    for( const oter_t &ot : overmap_terrains::get_all() ) {
        if( seen.insert( ot.get_type_id().str() ).second ) {
            coverage.emplace_back( classify( ot ) );
        }
    }
    std::sort( coverage.begin(), coverage.end(), []( const match &a, const match &b ) {
        return a.terrain < b.terrain;
    } );
}

void catalog( JsonOut &out, int offset )
{
    out.member( "total", coverage.size() );
    out.member( "regions" );
    out.start_array();
    for( size_t i = std::max( 0, offset ); i < coverage.size() && i < static_cast<size_t>(
             std::max( 0, offset ) ) + 100; ++i ) {
        out.start_object();
        describe( out, coverage[i] );
        out.end_object();
    }
    out.end_array();
}
} // namespace offscreen::region
