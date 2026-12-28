#pragma once
#ifndef CATA_SRC_AUTOMATION_ECOLOGY_H
#define CATA_SRC_AUTOMATION_ECOLOGY_H

#include <string>

#include "coordinates.h"

class JsonOut;
class monster;

namespace automation::ecology
{
void clear();
void event( const monster &mon, const std::string &type );
void moved( const monster &mon, const tripoint_abs_ms &from );
int command( const std::string &mode );
void write( JsonOut &out );
} // namespace automation::ecology
#endif
