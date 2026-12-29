#pragma once
#ifndef CATA_SRC_HORDE_SIMULATION_H
#define CATA_SRC_HORDE_SIMULATION_H

class monster;
class time_point;

namespace horde_simulation
{
void depart( monster &mon );
void arrive( monster &mon );
bool can_rejoin( const monster &mon );
int age_seconds( const monster &mon );
int age_at( const monster &mon, time_point when );
int next_step( int age );
void expire_target( monster &mon, int age );
void mark_open( monster &mon, bool open );
} // namespace horde_simulation

#endif // CATA_SRC_HORDE_SIMULATION_H
