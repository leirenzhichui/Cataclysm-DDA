#pragma once
#ifndef CATA_SRC_OFFSCREEN_SIMULATION_H
#define CATA_SRC_OFFSCREEN_SIMULATION_H

class npc;

// These activities debit moves_left directly. Do not also grant the worker
// the same time as free moves in npc::on_load.
bool offscreen_timed_work( const npc &worker );

#endif // CATA_SRC_OFFSCREEN_SIMULATION_H
