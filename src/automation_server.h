#pragma once
#ifndef CATA_SRC_AUTOMATION_SERVER_H
#define CATA_SRC_AUTOMATION_SERVER_H

#include <string>

namespace automation
{
namespace server
{
// Each connection supplies exactly one newline-terminated request. All I/O
// runs on the input thread, with bounded work and no blocking socket calls.
struct request {
    int id = 0;
    std::string line;
};

bool listen_local( int port );
request receive();
void reply( int id, const std::string &response );
} // namespace server
} // namespace automation
#endif // CATA_SRC_AUTOMATION_SERVER_H
