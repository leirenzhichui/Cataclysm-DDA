#pragma once
#ifndef CATA_SRC_AUTOMATION_TELEMETRY_H
#define CATA_SRC_AUTOMATION_TELEMETRY_H

#include <functional>
#include <string>
#include <vector>

#include "coords_fwd.h"

class JsonOut;

namespace automation::telemetry
{
void initialize( const std::string &session );
bool recording();
const std::string &path();
long long wall_ms();
void emit( const std::string &kind, const std::string &text,
           const std::function<void( JsonOut & )> &fields = {} );
void begin( const std::string &name, const std::string &goal, const std::vector<std::string> &checks );
void end();
bool in_case();
void frame();
void scheduled( const tripoint_abs_sm &pos );
void simulated( const tripoint_abs_sm &pos, bool catch_up, int seconds, int steps,
                int npcs, int monsters, bool remains, int end_turn, int active_seconds );
void resumed( const tripoint_abs_sm &pos, int elapsed, bool ran );
void performance( int active, int due, int processed, double ms );
void reset();
} // namespace automation::telemetry

#endif // CATA_SRC_AUTOMATION_TELEMETRY_H
