#pragma once
#ifndef CATA_SRC_AUTOMATION_H
#define CATA_SRC_AUTOMATION_H

#include <string>
#include <vector>

class input_context;
class uilist;
struct input_event;

namespace automation
{
bool start( int port );
bool enabled();
void game_message( const std::string &text, int count, bool warning );
bool debug_menu_requested();
bool drawing_pointer();
void apply_pointer();
std::string player_input( input_context &ctxt );
std::string list_input( input_context &ctxt, int timeout, uilist &menu,
                        const std::vector<int> &filtered );
struct prompt {
    input_context &ctxt;
    const std::string &category;
    const std::vector<std::string> &actions;
    int debug_id = 0;
};
int report_error( const std::string &message, bool ignored );
void error_handled( int id, bool ignored );
const std::string *poll( const prompt &ctxt, input_event &key );
void game_ended();
} // namespace automation

#endif // CATA_SRC_AUTOMATION_H
