#pragma once
#ifndef CATA_SRC_OFFSCREEN_ANOMALY_H
#define CATA_SRC_OFFSCREEN_ANOMALY_H

#include "offscreen_history.h"

namespace offscreen::region
{
struct location;
}

namespace offscreen::anomaly
{
using tile = tripoint_abs_omt;
using history::footprint;

void observe( const region::location &loc, const footprint &parts );
void refresh( const tile &pos );
bool avoids( const tile &pos, int minute );
bool protected_core( const tile &pos );
bool target( const region::location &loc );
void resume( const tripoint_abs_sm &pos, submap &sm );
void write( JsonOut &out, const tile &pos );
void save( JsonOut &out );
void load( const JsonObject &obj );
void clear();
} // namespace offscreen::anomaly
#endif
