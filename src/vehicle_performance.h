#pragma once
#ifndef CATA_SRC_VEHICLE_PERFORMANCE_H
#define CATA_SRC_VEHICLE_PERFORMANCE_H

namespace simulation_performance
{
// Count vehicle work within the current action, independent of nested timing scopes.
void vehicle_step();
void vehicle_redraw();
void vehicle_skipped();
void vehicle_cache_update( bool local, int tiles, int full_tiles );
} // namespace simulation_performance

#endif // CATA_SRC_VEHICLE_PERFORMANCE_H
