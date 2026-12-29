#include "automation.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <exception>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "action.h"
#include "automation_server.h"
#include "automation_telemetry.h"
#include "automation_watch.h"
#include "avatar.h"
#include "bodypart.h"
#include "calendar.h"
#include "cata_scope_helpers.h"
#include "catacharset.h"
#include "coordinates.h"
#include "creature.h"
#include "creature_tracker.h"
#include "field.h"
#include "field_type.h"
#include "map.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "memory_fast.h"
#include "monster.h"
#include "npc.h"
#include "item.h"
#include "overmapbuffer.h"
#include "simulation_performance.h"
#include "submap.h"
#include "game.h"
#include "horde_region.h"
#include "imgui/imgui.h"
#include "input.h"
#include "input_context.h"
#include "input_enums.h"
#include "json.h"
#include "json_loader.h"
#include "offscreen_wilderness.h"
#include "offscreen_anomaly.h"
#include "animal_needs.h"
#include "automation_ecology.h"
#include "animal_habitat.h"
#include "offscreen_events.h"
#include "offscreen_history.h"
#include "offscreen_region.h"
#include "mapdata.h"
#include "trap.h"
#include "output.h"
#include "path_info.h"
#include "point.h"
#include "sdltiles.h"
#include "type_id.h"
#include "ui_manager.h"
#include "uilist.h"

namespace automation
{
namespace
{
bool active = false;
bool paused = false;
input_context *player_context = nullptr;
struct list_view {
    input_context &context;
    uilist &menu;
    const std::vector<int> &filtered;
};
list_view *current_list = nullptr;
const input_event *pointer = nullptr;
std::string session;
int serial = 0;
int sequence = 0;

struct entry {
    int seq;
    int number;
    std::string kind;
    std::string text;
    std::string status;
    int turn;
    long long wall_ms;
    int game_seconds;
    long long elapsed_ms;
};
std::deque<entry> history;
std::string plan;
std::string latest_message;
std::string last_warning;
bool ignoring_threat = false;
bool stop_reported = false;
int safety_count = 0;

void record( const std::string &kind, const std::string &text, const std::string &status = "",
             int number = 0, int seconds = 0, long long elapsed = 0 )
{
    history.push_back( { ++sequence, number, kind, text, status, to_turn<int>( calendar::turn ),
                         telemetry::wall_ms(), seconds, elapsed } );
    telemetry::emit( kind, text, [&]( JsonOut &out ) {
        out.member( "status", status );
        out.member( "number", number );
        out.member( "seq", sequence );
        if( kind == "result" ) {
            out.member( "game_seconds", seconds );
            out.member( "elapsed_ms", elapsed );
        }
    } );
    if( history.size() > 512 ) {
        history.pop_front();
    }
}

int turn()
{
    return to_turn<int>( calendar::turn );
}

std::vector<int> position( const Creature &who )
{
    const auto p = who.pos_abs();
    return { p.x(), p.y(), p.z() };
}

struct pending_input {
    int id = 0;
    std::string action;
    int before = 0;
    std::vector<int> origin;
    std::chrono::steady_clock::time_point started;
    int timeout_ms = 0;
};
pending_input pending;
struct delivery {
    int number = 0;
    int before = 0;
    std::chrono::steady_clock::time_point started;
};
delivery sent;

void respond( int id, const std::string &status, const prompt *ctxt = nullptr,
              int number = 0, int since = -1, bool observe = false )
{
    std::ostringstream buffer;
    JsonOut out( buffer );
    out.start_object();
    out.member( "status", status );
    out.member( "session", session );
    out.member( "paused", paused );
    if( number ) {
        out.member( "number", number );
    }
    if( ctxt ) {
        out.member( "context", ctxt->category );
        if( ctxt->debug_id ) {
            out.member( "debug_id", ctxt->debug_id );
        }
        out.member( "playing", &ctxt->ctxt == player_context );
        if( &ctxt->ctxt == player_context ) {
            out.member( "safe_mode", g->safe_mode == SAFE_MODE_STOP ? "stop" :
                        g->safe_mode == SAFE_MODE_ON ? "on" : "off" );
            out.member( "threats", g->mostseen );
            out.member( "safety_ignored", safety_count );
            out.member( "last_message", latest_message );
            out.member( "last_warning", last_warning );
            offscreen::region::write( out, get_avatar().pos_abs_omt() );
        }
    }
    if( since >= 0 ) {
        out.member( "turn", turn() );
        if( ctxt && &ctxt->ctxt == player_context ) {
            ecology::write( out );
            horde_region::write( out );
        }
        out.member( "telemetry", telemetry::path() );
        out.member( "testing", telemetry::in_case() );
        out.member( "cursor", sequence );
        out.member( "plan", plan );
        tracking::write( out, ctxt && &ctxt->ctxt == player_context );
        out.member( "events" );
        out.start_array();
        for( const entry &e : history ) {
            if( e.seq <= since ) {
                continue;
            }
            out.start_object();
            out.member( "seq", e.seq );
            out.member( "number", e.number );
            out.member( "kind", e.kind );
            out.member( "text", e.text );
            out.member( "status", e.status );
            out.member( "turn", e.turn );
            out.member( "wall_ms", e.wall_ms );
            if( e.kind == "result" ) {
                out.member( "game_seconds", e.game_seconds );
                out.member( "elapsed_ms", e.elapsed_ms );
            }
            out.end_object();
        }
        out.end_array();
    } else if( ctxt && &ctxt->ctxt == player_context ) {
        const avatar &u = get_avatar();
        out.member( "position", position( u ) );
        out.member( "turn", turn() );
        out.member( "torso_hp", u.get_part_hp_cur( body_part_torso ) );
        out.member( "stamina", u.get_stamina() );
        out.member( "thirst", u.get_thirst() );
        out.member( "hunger", u.get_hunger() );
        if( observe ) {
            out.member( "visible" );
            out.start_array();
            for( const Creature *other : u.get_visible_creatures( 60 ) ) {
                out.start_object();
                out.member( "name", other->get_name() );
                out.member( "type", other->as_npc() ? "npc" : "monster" );
                out.member( "position", position( *other ) );
                out.end_object();
            }
            out.end_array();
        }
    }
    if( since < 0 && ctxt && ( &ctxt->ctxt != player_context || status == "read" ) ) {
        out.member( "actions", ctxt->actions );
    }
    out.end_object();
    server::reply( id, buffer.str() );
}

// A new input prompt is the first point at which we can verify the last action.
void finish( const prompt *ctxt )
{
    if( sent.number ) {
        const auto duration = std::chrono::steady_clock::now() - sent.started;
        record( "result", "", "sent", sent.number, turn() - sent.before,
                std::chrono::duration_cast<std::chrono::milliseconds>( duration ).count() );
        sent = {};
    }
    if( !pending.id ) {
        return;
    }
    std::string status = "ended";
    if( ctxt ) {
        if( &ctxt->ctxt != player_context ) {
            status = "needs_input";
        } else if( g->safe_mode == SAFE_MODE_STOP && pending.before == turn() &&
                   ( pending.action == "move" || pending.action == "wait" ) ) {
            status = "safety_stop";
        } else if( pending.action == "move" ) {
            status = position( get_avatar() ) != pending.origin ? "moved" : "unchanged";
        } else if( pending.action == "wait" ) {
            status = turn() != pending.before ? "waited" : "same_turn";
        } else {
            status = "dispatched";
        }
    }
    const auto duration = std::chrono::steady_clock::now() - pending.started;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>( duration ).count();
    record( "result", "", status, serial, turn() - pending.before, ms );
    if( pending.timeout_ms > 0 && ms >= pending.timeout_ms ) {
        telemetry::emit( "timeout", "指令 " + std::to_string( serial ) + " 超过等待时间，实际用时 " +
                         std::to_string( ms ) + " 毫秒" );
    }
    respond( pending.id, status, ctxt, serial );
    pending = {};
}

// Bind commands to the actual input context. These two names describe input
// capabilities, not actions that can be triggered without a physical event.
bool direct_action( const std::string &name )
{
    return name != "ANY_INPUT" && name != "COORDINATE" && name != "MOUSE_MOVE" &&
           name != "CLICK_AND_DRAG" && name != "SELECT" && name != "SEC_SELECT";
}

bool has_list( const prompt &p )
{
    return current_list && &current_list->context == &p.ctxt;
}

bool text_field( const prompt &p )
{
    // WantTextInput can refer to a filter that was closed on the previous frame.
    return !p.debug_id && &p.ctxt != player_context &&
           ( p.ctxt.is_registered_action( "TEXT.BACKSPACE" ) ||
             ( p.ctxt.is_registered_action( "TEXT.CONFIRM" ) &&
               ( p.category == "STRING_INPUT" ||
                 ( ImGui::GetCurrentContext() && ImGui::GetIO().WantTextInput ) ) ) );
}

void describe_prompt( int id, const prompt &p, const JsonObject &obj )
{
    const int offset = obj.get_int( "offset", 0 );
    if( offset < 0 ) {
        respond( id, "invalid" );
        return;
    }
    std::ostringstream buf;
    JsonOut out( buf );
    out.start_object();
    out.member( "status", "read" );
    out.member( "session", session );
    out.member( "context", p.category );
    out.member( "playing", &p.ctxt == player_context );
    out.member( "paused", paused );
    out.member( "text_input", text_field( p ) );
    if( p.debug_id ) {
        out.member( "debug_id", p.debug_id );
    }
#if defined(TILES)
    out.member( "width", get_window_width() );
    out.member( "height", get_window_height() );
#endif
    out.member( "actions", p.actions );
    out.member( "bindings" );
    out.start_array();
    for( const std::string &name : p.actions ) {
        out.start_object();
        out.member( "name", name );
        out.member( "label", p.ctxt.get_action_name( name ) );
        out.member( "direct", direct_action( name ) );
        out.member( "keys" );
        out.start_array();
        for( const input_event &k : p.ctxt.keys_bound_to( name, -1, false, false ) ) {
            out.write( k.long_description() );
        }
        out.end_array();
        // The physical device filter hides gamepad bindings on machines without
        // a controller. Synthetic events still use these bindings.
        out.member( "gamepad" );
        out.start_array();
        for( const input_event &k : inp_mngr.get_input_for_action( name, p.category ) ) {
            if( k.type == input_event_t::gamepad && k.sequence.size() == 1 ) {
                out.write( inp_mngr.get_keyname( k.get_first_input(), k.type, true ) );
            }
        }
        out.end_array();
        out.end_object();
    }
    out.end_array();
    if( has_list( p ) ) {
        const uilist &list = current_list->menu;
        const auto &indices = current_list->filtered;
        out.member( "title", remove_color_tags( list.title ) );
        out.member( "selected", list.fselected );
        out.member( "total", static_cast<int>( indices.size() ) );
        out.member( "rows" );
        out.start_array();
        for( size_t i = offset; i < indices.size() && i < static_cast<size_t>( offset ) + 80; ++i ) {
            const auto &entry = list.entries.at( indices[i] );
            out.start_object();
            out.member( "index", static_cast<int>( i ) );
            out.member( "text", remove_color_tags( entry.txt ) );
            out.member( "enabled", entry.enabled && list.allow_confirm );
            if( entry.hotkey && !entry.hotkey->sequence.empty() ) {
                out.member( "key", entry.hotkey->long_description() );
            }
            out.end_object();
        }
        out.end_array();
    }
    out.end_object();
    server::reply( id, buf.str() );
}

void screen( int id, const prompt &p )
{
#if defined(TILES)
    // A fixed, session-local path. The protocol never accepts a destination path.
    const std::string path = PATH_INFO::user_dir() + "automation-" + session + ".png";
    if( save_screenshot( path ) ) {
        std::ostringstream buf;
        JsonOut out( buf );
        out.start_object();
        out.member( "status", "read" );
        out.member( "session", session );
        out.member( "context", p.category );
        out.member( "path", path );
        out.member( "width", get_window_width() );
        out.member( "height", get_window_height() );
        out.end_object();
        record( "command", "screen", "read", ++serial );
        server::reply( id, buf.str() );
        return;
    }
#endif
    respond( id, "unavailable", &p );
}

bool plain( const std::string &value, size_t limit )
{
    return !value.empty() && value.size() <= limit &&
           std::none_of( value.begin(), value.end(), []( unsigned char c ) {
        return c < 32 || c == 127;
    } );
}

input_event keyboard_event( const input_context &ctxt, std::string name )
{
    if( !plain( name, 64 ) ) {
        return {};
    }
    const bool codes = ctxt.is_event_type_enabled( input_event_t::keyboard_code );
    const auto type = codes ? input_event_t::keyboard_code : input_event_t::keyboard_char;
    std::set<keymod_t> mods;
    while( name.size() > 1 ) {
        const auto pos = name.find( '+' );
        if( pos == std::string::npos ) {
            break;
        }
        const std::string mod = name.substr( 0, pos );
        if( mod == "CTRL" ) {
            mods.insert( keymod_t::ctrl );
        } else if( mod == "ALT" ) {
            mods.insert( keymod_t::alt );
        } else if( mod == "SHIFT" ) {
            mods.insert( keymod_t::shift );
        } else {
            return {};
        }
        name.erase( 0, pos + 1 );
    }
    if( name == "ENTER" ) {
        name = "RETURN";
    } else if( name == "ESCAPE" ) {
        name = "ESC";
    } else if( name == "PAGE_UP" ) {
        name = "PPAGE";
    } else if( name == "PAGE_DOWN" ) {
        name = "NPAGE";
    }
    if( name.empty() || name.compare( 0, 8, "UNKNOWN_" ) == 0 ) {
        return {};
    }
    if( !codes && mods.count( keymod_t::ctrl ) && name.size() == 1 ) {
        const char c = name.front();
        if( ( c >= 'A' && c <= 'Z' ) || ( c >= 'a' && c <= 'z' ) ) {
            mods.erase( keymod_t::ctrl );
            return input_event( mods, c & 31, type );
        }
    }
    const auto chars = utf8_to_utf32( name );
    int code = chars.size() == 1 ? static_cast<int>( chars.front() ) :
               inp_mngr.get_keycode( type, name );
    if( code == 0 ) {
        return {};
    }
    if( codes && code >= 'A' && code <= 'Z' ) {
        mods.insert( keymod_t::shift );
        code += 'a' - 'A';
    } else if( !codes && mods.count( keymod_t::shift ) ) {
        if( code >= 'a' && code <= 'z' ) {
            code -= 'a' - 'A';
            mods.erase( keymod_t::shift );
            name.assign( 1, static_cast<char>( code ) );
        } else if( name == "TAB" ) {
            mods.erase( keymod_t::shift );
            code = inp_mngr.get_keycode( type, "BACKTAB" );
        }
    }
    input_event event( mods, code, type );
    if( !codes && mods.empty() ) {
        event.text = name == "SPACE" ? " " : chars.size() == 1 ? name : "";
    }
    return event;
}

input_event pointer_event( const JsonObject &obj, const std::string &name )
{
#if defined(TILES)
    const point pos( obj.get_int( "x" ), obj.get_int( "y" ) );
    if( pos.x < 0 || pos.y < 0 || pos.x >= get_window_width() || pos.y >= get_window_height() ||
        name.compare( 0, 8, "UNKNOWN_" ) == 0 ) {
        return {};
    }
    const int code = inp_mngr.get_keycode( input_event_t::mouse, name );
    if( code ) {
        input_event event( code, input_event_t::mouse );
        event.mouse_pos = pos;
        return event;
    }
#else
    ( void )obj;
    ( void )name;
#endif
    return {};
}

// Some dialogs edit a Dear ImGui buffer instead of consuming input_event::text.
// Feed only the game's active GUI. No OS events or cursor movement are involved.
void forward_gui( const input_event &event, const prompt &p )
{
    if( !ImGui::GetCurrentContext() ) {
        return;
    }
    ImGuiIO &io = ImGui::GetIO();
    if( event.type == input_event_t::mouse ) {
        if( ui_adaptor::has_imgui() && !pointer ) {
            // Render the widget's response before its input loop checks for a click.
            restore_on_out_of_scope<const input_event *> restore( pointer );
            restore_on_out_of_scope<ImGuiConfigFlags> flags( io.ConfigFlags );
            if( event.get_first_input() == static_cast<int>( MouseInput::LeftButtonPressed ) ) {
                input_event hover( static_cast<int>( MouseInput::Move ), input_event_t::mouse );
                hover.mouse_pos = event.mouse_pos;
                pointer = &hover;
                ui_manager::redraw();
            }
            pointer = &event;
            ui_manager::redraw();
        }
    } else if( text_field( p ) && !p.ctxt.is_registered_action( "TEXT.BACKSPACE" ) ) {
        if( !event.text.empty() ) {
            io.AddInputCharactersUTF8( event.text.c_str() );
        } else if( event.type == input_event_t::keyboard_char || event.type == input_event_t::keyboard_code ) {
            static const std::map<std::string, ImGuiKey> keys = {
                { "BACKSPACE", ImGuiKey_Backspace }, { "DELETE", ImGuiKey_Delete },
                { "HOME", ImGuiKey_Home }, { "END", ImGuiKey_End }, { "TAB", ImGuiKey_Tab },
                { "LEFT", ImGuiKey_LeftArrow }, { "RIGHT", ImGuiKey_RightArrow },
                { "UP", ImGuiKey_UpArrow }, { "DOWN", ImGuiKey_DownArrow }
            };
            const auto found = keys.find( inp_mngr.get_keyname( event.get_first_input(), event.type, true ) );
            if( found != keys.end() ) {
                io.AddKeyEvent( found->second, true );
                io.AddKeyEvent( found->second, false );
            }
        }
    }
}

void raw_input( int id, const JsonObject &obj, const prompt &p, const std::string &action,
                input_event &key )
{
    const std::string name = obj.get_string( "name", "" );
    std::string status;
    std::string label = action == "text" ? "text" :
                        action + ":" + ( plain( name, 64 ) ? name : "?" );
    input_event event;
    if( paused ) {
        status = "paused";
    } else if( obj.get_string( "context", "" ) != p.category ) {
        status = "wrong_context";
    } else if( action == "text" ) {
        const std::string text = obj.get_string( "text" );
        if( !text_field( p ) ) {
            status = "wrong_context";
        } else if( plain( text, 3000 ) ) {
            // No leading hotkey: the entire string is a single text insertion.
            event = input_event( 0, input_event_t::keyboard_char );
            event.text = text;
        }
    } else if( action == "key" ) {
        event = keyboard_event( p.ctxt, name );
    } else if( action == "mouse" ) {
        event = pointer_event( obj, name );
        if( event.type == input_event_t::mouse ) {
            label += ":" + std::to_string( event.mouse_pos.x ) + "," + std::to_string( event.mouse_pos.y );
        }
    } else if( plain( name, 48 ) && name.compare( 0, 8, "UNKNOWN_" ) != 0 ) {
        const int code = inp_mngr.get_keycode( input_event_t::gamepad, name );
        if( code || name == "JOY_0" ) {
            event = input_event( code, input_event_t::gamepad );
        }
    }
    if( status.empty() ) {
        if( event.type == input_event_t::error ) {
            status = "invalid";
        } else {
            key = event;
            forward_gui( event, p );
            status = "sent";
        }
    }
    record( "command", label, status, ++serial );
    respond( id, status, &p, serial );
}

const std::string *dispatch( int id, const JsonObject &obj, const prompt &ctxt, input_event &key )
{
    obj.allow_omitted_members();
    const std::string action = obj.get_string( "action" );
    if( action != "events" && action != "debug" &&
        obj.get_string( "session", session ) != session ) {
        respond( id, "wrong_context", &ctxt );
        return nullptr;
    }
    if( action == "region-catalog" && &ctxt.ctxt == player_context ) {
        std::ostringstream buffer;
        JsonOut out( buffer );
        out.start_object();
        out.member( "status", "read" );
        offscreen::region::catalog( out, obj.get_int( "offset", 0 ) );
        out.end_object();
        server::reply( id, buffer.str() );
        return nullptr;
    }
    if( action == "events" ) {
        int since = obj.get_int( "since", 0 );
        if( obj.get_string( "session", "" ) != session || since > sequence || since < 0 ) {
            since = 0;
        }
        respond( id, "ok", &ctxt, 0, since );
        return nullptr;
    }
    if( action == "plan" || action == "note" ) {
        const std::string text = obj.get_string( "text" );
        if( text.empty() || text.size() > 900 ||
            text.find_first_of( "\r\n\t" ) != std::string::npos ) {
            respond( id, "invalid" );
            return nullptr;
        }
        if( action == "plan" ) {
            plan = text;
        }
        record( action, text );
        respond( id, "ok" );
        return nullptr;
    }
    if( action == "pause" || action == "resume" ) {
        paused = action == "pause";
        record( "control", action );
        respond( id, "ok" );
        return nullptr;
    }
    if( action == "actions" ) {
        describe_prompt( id, ctxt, obj );
        return nullptr;
    }
    if( action == "screen" ) {
        screen( id, ctxt );
        return nullptr;
    }
    if( action == "state" || action == "observe" || action == "region" ) {
        record( "command", action, "read", ++serial );
        respond( id, "read", &ctxt, serial, -1, action == "observe" );
        return nullptr;
    }

    const bool player = &ctxt.ctxt == player_context;
    if( action == "case-start" || action == "case-end" ) {
        const bool begin = action == "case-start";
        if( paused || !player || begin == telemetry::in_case() ) {
            respond( id, paused ? "paused" : "wrong_context", &ctxt );
            return nullptr;
        }
        if( begin ) {
            const std::string title = obj.get_string( "name" );
            const std::string goal = obj.get_string( "goal" );
            const auto checks = obj.get_string_array( "checks" );
            if( !plain( title, 120 ) || !plain( goal, 900 ) || checks.empty() || checks.size() > 32 ||
                std::any_of( checks.begin(), checks.end(), []( const std::string &condition ) {
                    return !plain( condition, 80 );
                } ) ) {
                respond( id, "invalid" );
                return nullptr;
            }
            telemetry::begin( title, goal, checks );
            plan = goal;
            record( "plan", goal );
        } else {
            tracking::sample_changes( true );
            record( "note", "测试结束，判定结果见测试报告。" );
            telemetry::end();
        }
        respond( id, "ok", &ctxt, 0, sequence );
        return nullptr;
    }
    if( action == "debug" ) {
        const std::string mode = obj.get_string( "mode" );
        if( mode != "continue" && mode != "ignore" ) {
            respond( id, "invalid" );
            return nullptr;
        }
        const bool current = ctxt.debug_id && obj.get_int( "debug_id", 0 ) == ctxt.debug_id &&
                             obj.get_string( "session", "" ) == session;
        const std::string result = paused ? "paused" : current ? "sent" : "wrong_context";
        record( "command", "debug:" + mode, result, ++serial );
        respond( id, result, &ctxt, serial );
        if( current && !paused ) {
            key = input_event( mode == "ignore" ? 'i' : ' ', input_event_t::keyboard_char );
        }
        return nullptr;
    }
    // Never let an ordinary key (or a delayed menu reply) dismiss a diagnostic.
    if( ctxt.debug_id ) {
        respond( id, "wrong_context", &ctxt );
        return nullptr;
    }
    if( action == "hazard" ) {
        const std::string mode = obj.get_string( "mode", "" );
        if( !player || paused || !telemetry::in_case() || obj.get_string( "session", "" ) != session ||
            ( mode != "portal" && mode != "fungal" && mode != "clear" ) ) {
            respond( id, paused ? "paused" : "wrong_context", &ctxt );
            return nullptr;
        }
        // Fixtures are confined to ordinary bare grass. Never clear a natural
        // source or accept caller-supplied coordinates for destructive actions.
        const auto pos = get_avatar().pos_abs_omt();
        const auto loc = offscreen::region::inspect( pos );
        const auto origin = project_to<coords::ms>( pos );
        const auto base = project_to<coords::sm>( pos );
        const ter_str_id grass( "t_grass" );
        const ter_str_id bed( "t_fungus" );
        const trap_str_id gate( "tr_portal" );
        struct fixture {
            std::string session;
            std::string mode;
            tripoint_abs_ms target;
        };
        static std::map<tripoint_abs_omt, fixture> fixtures;
        offscreen::history::footprint parts{};
        for( int q = 0; q < 4; ++q ) {
            parts[q] = MAPBUFFER.lookup_submap( base + point( q % 2, q / 2 ) );
        }
        map &here = get_map();
        auto it = fixtures.find( pos );
        bool valid = false;
        tripoint_abs_ms target = origin;
        if( !offscreen::anomaly::target( loc ) || offscreen::history::is_start( pos ) ||
            std::find( parts.begin(), parts.end(), nullptr ) != parts.end() ) {
            respond( id, "unavailable", &ctxt );
            return nullptr;
        }
        if( mode == "clear" && it != fixtures.end() && it->second.session == session ) {
            target = it->second.target;
            const auto p = here.get_bub( target );
            if( it->second.mode == "portal" && here.tr_at( p ).id == gate ) {
                here.remove_trap( p );
                valid = true;
            } else if( it->second.mode == "fungal" && here.ter( p ) == bed.id() ) {
                valid = here.ter_set( p, grass.id() );
            }
            if( valid ) {
                fixtures.erase( it );
                offscreen::anomaly::refresh( pos );
            }
        } else if( mode != "clear" && !offscreen::anomaly::protected_core( pos ) &&
                   !offscreen::anomaly::avoids( pos, to_minutes<int>( offscreen::enabled_elapsed(
                                                calendar::start_of_cataclysm, calendar::turn ) ) ) ) {
            for( int y = 0; y < 2 * SEEY && !valid; ++y ) {
                for( int x = 2 * SEEX - 1; x >= 0; --x ) {
                    target = origin + point( x, y );
                    const auto p = here.get_bub( target );
                    const auto offset = project_remain<coords::sm>( target.xy() ).remainder;
                    const auto &sm = *parts[x / SEEX + 2 * ( y / SEEY )];
                    if( !here.inbounds( target ) || here.ter( p ) != grass.id() ||
                        get_creature_tracker().creature_at<Creature>( target ) ||
                        sm.get_field( offset ).field_count() || !offscreen::wild::fuel( target, sm, offset ) ) {
                        continue;
                    }
                    if( mode == "portal" ) {
                        here.trap_set( p, gate.id() );
                        valid = true;
                    } else {
                        valid = here.ter_set( p, bed.id() );
                    }
                    if( valid ) {
                        fixtures[pos] = { session, mode, target };
                        offscreen::anomaly::observe( loc, parts );
                        break;
                    }
                }
            }
        }
        if( valid ) {
            record( "command", "hazard:" + mode + ":" + target.to_string(), "ok", ++serial );
        }
        respond( id, valid ? "ok" : "unavailable", &ctxt );
        return nullptr;
    }
    if( action == "teleport" ) {
        if( !player || paused || !telemetry::in_case() || obj.get_string( "session", "" ) != session ) {
            respond( id, paused ? "paused" : "wrong_context", &ctxt );
            return nullptr;
        }
        tripoint_abs_omt target;
        // Keep the test interface within a range safe for map-square arithmetic.
        constexpr int limit = 1000000;
        if( !obj.read( "position", target ) || target.x() < -limit || target.x() > limit ||
            target.y() < -limit || target.y() > limit || target.z() < -OVERMAP_DEPTH ||
            target.z() > OVERMAP_HEIGHT ) {
            respond( id, "invalid", &ctxt );
            return nullptr;
        }
        avatar &who = get_avatar();
        map &here = get_map();
        const tripoint_abs_ms before = who.pos_abs();
        const tripoint_abs_sm origin = here.get_abs_sub();
        const point offset = project_remain<coords::sm>( before.xy() ).remainder.raw();
        const tripoint_abs_ms preferred = project_to<coords::ms>( target ) + offset;
        record( "note", "指令 " + std::to_string( ++serial ) + "  传送到地块 " +
                target.to_string() + "，首选落点 " + preferred.to_string() );
        simulation_performance::sample timing( "teleport" );
        const bool moved = g->place_player_overmap( target );
        const tripoint_abs_ms actual = who.pos_abs();
        const bool inside = here.inbounds( actual ) && here.get_abs_sub().z() == actual.z();
        const bool arrived = moved && inside && who.pos_abs_omt() == target;
        const bool restored = !moved && inside && actual == before && here.get_abs_sub() == origin;
        const bool alternate = arrived && preferred != actual;
        const std::string status = arrived ? "ok" : restored ? "blocked" : "location_mismatch";
        const std::string detail = arrived ? ( alternate ? "首选格不可用，改到附近安全格 " : "已到达 " ) :
                                   restored ? "没有可用落点，已返回原地，终止本次测试 " : "位置核对失败，终止本次测试 ";
        record( "note", detail + actual.to_string() + "，地块 " + who.pos_abs_omt().to_string(),
                arrived ? ( alternate ? "redirected" : "arrived" ) : status );
        g->invalidate_main_ui_adaptor();
        ui_manager::redraw();
        tracking::sample_changes( true );
        timing.finish();
        if( !arrived ) {
            telemetry::end();
        }
        std::ostringstream data;
        JsonOut out( data );
        out.start_object();
        out.member( "status", status );
        out.member( "target", target );
        out.member( "before", before );
        out.member( "preferred", preferred );
        out.member( "actual", actual );
        out.member( "omt", who.pos_abs_omt() );
        out.member( "origin", here.get_abs_sub() );
        out.member( "inside", inside );
        out.member( "alternate", alternate );
        out.member( "restored", restored );
        out.member( "turn", turn() );
        out.end_object();
        server::reply( id, data.str() );
        return nullptr;
    }
    if( action == "horde" ) {
        const std::string mode = obj.get_string( "mode", "sample" );
        if( !player || ( paused && mode != "sample" ) ) {
            respond( id, paused ? "paused" : "wrong_context", &ctxt );
            return nullptr;
        }
        std::optional<tripoint_abs_ms> position;
        if( obj.has_member( "position" ) ) {
            tripoint_abs_ms p;
            constexpr int limit = 24000000;
            if( mode == "stop" || !obj.read( "position", p ) || p.x() < -limit || p.x() > limit ||
                p.y() < -limit || p.y() > limit || p.z() != 0 ) {
                respond( id, "invalid", &ctxt );
                return nullptr;
            }
            position = p;
        }
        std::string label;
        if( mode == "start" ) {
            if( !horde_region::start( position.value_or( get_avatar().pos_abs() ) ) ) {
                respond( id, "unavailable", &ctxt );
                return nullptr;
            }
            label = "锁定尸群样区";
        } else if( mode == "stop" ) {
            horde_region::stop();
            label = "尸群统计恢复跟随";
        } else if( mode == "sample" ) {
            label = "核对尸群样区";
        } else {
            respond( id, "invalid", &ctxt );
            return nullptr;
        }
        record( "note", "指令 " + std::to_string( ++serial ) + "  " + label );
        const auto write = [&]( JsonOut &out ) {
            horde_region::write( out, position, true );
        };
        telemetry::emit( "horde", label, write );
        std::ostringstream data;
        JsonOut out( data );
        out.start_object();
        out.member( "status", "ok" );
        out.member( "session", session );
        out.member( "turn", turn() );
        out.member( "number", serial );
        write( out );
        out.end_object();
        server::reply( id, data.str() );
        return nullptr;
    }
    if( action == "ecology" ) {
        if( !player || paused || !telemetry::in_case() || obj.get_string( "session", "" ) != session ) {
            respond( id, paused ? "paused" : "wrong_context", &ctxt );
            return nullptr;
        }
        const std::string mode = obj.get_string( "mode", "" );
        static const std::map<std::string, std::string> labels = {
            { "start", "锁定生态样区" }, { "sample", "核对生态样区" }, { "populate", "布置混合种群" },
            { "paired", "布置成对繁殖样本" },
            { "hunt", "模拟猎杀试验动物" }, { "ignite", "点燃样区地表" }, { "invade", "放入普通丧尸" }
        };
        const auto label = labels.find( mode );
        if( label == labels.end() ) {
            respond( id, "invalid", &ctxt );
            return nullptr;
        }
        const int changed = ecology::command( mode );
        if( changed ) {
            record( "note", "指令 " + std::to_string( ++serial ) + "  " + label->second +
                    ( mode == "start" || mode == "sample" ? "" : " × " + std::to_string( changed ) ) );
            // Archive explicit checkpoints only. Polling the UI must not grow the journal.
            telemetry::emit( "census", label->second, ecology::write );
            g->invalidate_main_ui_adaptor();
        }
        respond( id, changed ? "ok" : "unavailable", &ctxt, 0, sequence );
        return nullptr;
    }
    if( action == "encounter" ) {
        const std::string mode = obj.get_string( "mode", "" );
        if( !player || paused || !telemetry::in_case() || obj.get_string( "session", "" ) != session ||
            ( mode != "gunfire" && mode != "fire" && mode != "duel" && mode != "monsters" &&
              mode != "zombies" &&
              mode != "home" && mode != "survival" && mode != "resupply" &&
              mode != "settlement" && mode != "pasture" && mode != "hunt" &&
              mode != "feed" && mode != "fasting" && mode != "wild" && mode != "penned" &&
              mode != "migration" && mode != "colony" && mode != "predator" &&
              mode != "spread" && mode != "immigrate" && mode != "reseed" ) || get_avatar().posz() != 0 ) {
            respond( id, paused ? "paused" : "wrong_context", &ctxt );
            return nullptr;
        }
        const bool armed = mode == "gunfire";
        const bool duel = mode == "duel";
        const bool monsters = mode == "monsters";
        const bool hunt = mode == "hunt";
        const bool recovery = mode == "spread" || mode == "immigrate" || mode == "reseed";
        const bool crossing = mode == "migration";
        const bool colony = mode == "colony";
        const bool wild = mode == "wild" || crossing || colony || mode == "predator";
        const bool pen = mode == "pasture" || mode == "feed" || mode == "fasting" || hunt ||
                         mode == "penned";
        const bool settlement = mode == "settlement";
        const bool resupply = mode == "resupply";
        const bool home = mode == "home" || mode == "survival" || resupply;
        const bool room = mode == "fire" || home;
        const int distance = pen ? ( mode == "pasture" ? 3 : 1 ) :
                             ( settlement || colony ) ? 1 : armed ? 9 : room ? 2 : 3;
        map &here = get_map();
        const auto center = get_avatar().pos_abs();
        const auto free_ground = [&]( const tripoint_abs_ms &pos ) {
            if( !here.inbounds( pos ) || ( !recovery && !get_avatar().sees( here, here.get_bub( pos ) ) ) ||
                get_creature_tracker().creature_at<Creature>( pos ) ) {
                return false;
            }
            const submap *sm = MAPBUFFER.lookup_submap( project_to<coords::sm>( pos ) );
            const auto p = project_remain<coords::sm>( pos.xy() ).remainder;
            if( !sm || sm->camp || !sm->vehicles.empty() || !sm->partial_constructions.empty() ||
                sm->get_furn( p ) != furn_str_id::NULL_ID().id() || sm->get_trap( p ) != tr_null ||
                sm->get_field( p ).field_count() || !sm->get_items( p ).empty() || sm->has_graffiti( p ) ) {
                return false;
            }
            const auto &t = sm->get_ter( p ).id().str();
            return t == "t_grass" || t == "t_grass_long" || t == "t_dirt" || t == "t_grass_dead";
        };
        tripoint_abs_ms site = center;
        if( mode == "zombies" ) {
            // Three parallel tracks, wholly inside one submap. Never clear
            // terrain or displace an existing actor to make room for a test.
            for( int dy = -36; dy <= 36 && site == center; ++dy ) {
                for( int dx = -36; dx <= 28 && site == center; ++dx ) {
                    const auto at = center + point( dx, dy );
                    const auto local = project_remain<coords::sm>( at.xy() ).remainder;
                    if( local.x() != 1 || local.y() != 3 || std::max( std::abs( dx ), std::abs( dy ) ) < 16 ) {
                        continue;
                    }
                    bool clear = true;
                    for( int row = 0; clear && row < 3; ++row ) {
                        for( int step = 0; clear && step <= 8; ++step ) {
                            const auto pos = at + point( step, row * 2 );
                            const auto tile = here.get_bub( pos );
                            clear = here.inbounds( pos ) && !get_creature_tracker().creature_at<Creature>( pos ) &&
                                    here.passable( tile ) && !here.veh_at( tile ) && !here.has_field_at( tile, fd_fire ) &&
                                    !here.has_flag( ter_furn_flag::TFLAG_INDOORS, tile ) &&
                                    !here.has_flag( ter_furn_flag::TFLAG_DEEP_WATER, tile );
                        }
                    }
                    if( clear ) {
                        site = at;
                    }
                }
            }
            std::vector<monster *> placed;
            for( int i = 0; site != center && i < 3; ++i ) {
                const auto pos = site + point( 0, 2 * i );
                monster *mon = g->place_critter_at( mtype_id( "mon_zombie" ), here.get_bub( pos ) );
                if( !mon ) {
                    break;
                }
                placed.push_back( mon );
                const auto goal = pos + point( 8, 0 );
                if( i == 0 ) {
                    mon->wander_to( goal, 300 );
                } else {
                    mon->set_dest( goal );
                }
                mon->set_horde_attraction( MHA_ALWAYS );
            }
            if( placed.size() != 3 ) {
                for( monster *mon : placed ) {
                    g->remove_zombie( *mon );
                }
                respond( id, "unavailable", &ctxt );
                return nullptr;
            }
            g->invalidate_main_ui_adaptor();
            record( "command", "encounter:zombies:" + site.to_string(), "ok", ++serial );
            std::ostringstream data;
            JsonOut out( data );
            out.start_object();
            out.member( "status", "ok" );
            out.member( "monster", site );
            out.member( "near", site + point( 0, 2 ) );
            out.member( "far", site + point( 0, 4 ) );
            out.end_object();
            server::reply( id, data.str() );
            return nullptr;
        }
        if( recovery ) {
            // Use only unoccupied ground and kill only the two animals just
            // placed by this isolated case. Leave the real corpses in the map.
            const int count = mode == "spread" ? 3 : mode == "immigrate" ? 2 : 0;
            const int offset = mode == "immigrate" ? 2 * SEEX : SEEX;
            std::set<tripoint_abs_sm> busy;
            for( const monster &mon : g->all_monsters() ) {
                busy.insert( mon.pos_abs_sm() );
            }
            for( int dy = -45; dy <= 45 && site == center; ++dy ) {
                for( int dx = -37; dx <= 23; ++dx ) {
                    const auto pos = center + point( dx, dy );
                    const auto key = project_to<coords::sm>( pos );
                    const auto p = project_remain<coords::sm>( pos.xy() ).remainder;
                    if( p.x() != 4 || p.y() != 5 || busy.count( key ) ||
                        std::max( std::abs( dx ), std::abs( dy ) ) < 24 ) {
                        continue;
                    }
                    const int end = count ? offset + count - 1 : 1;
                    bool clear = true;
                    for( int i = 0; clear && i <= end; ++i ) {
                        const auto at = pos + point( i, 0 );
                        const auto k = project_to<coords::sm>( at );
                        if( busy.count( k ) || !free_ground( at ) ) {
                            clear = false;
                        } else if( i == 0 || i == offset ) {
                            clear = animal_habitat::suitable_site( at, *MAPBUFFER.lookup_submap( k ) );
                        }
                    }
                    if( clear ) {
                        site = pos;
                        break;
                    }
                }
            }
            std::vector<monster *> placed;
            std::vector<std::string> ids;
            const auto source = site + point( offset, 0 );
            if( site != center ) {
                for( int i = 0; i < 2 + count; ++i ) {
                    const auto at = i < 2 ? site + point( i, 0 ) : source + point( i - 2, 0 );
                    monster *mon = g->place_critter_at( mtype_id( i >= 2 && mode == "immigrate" ?
                                   "mon_squirrel" : "mon_wild_rabbit" ), here.get_bub( at ) );
                    if( !mon ) {
                        break;
                    }
                    placed.push_back( mon );
                    ids.push_back( offscreen::identity( *mon ) );
                }
            }
            if( static_cast<int>( placed.size() ) != 2 + count ) {
                for( monster *mon : placed ) {
                    g->remove_zombie( *mon );
                }
                respond( id, "unavailable", &ctxt );
                return nullptr;
            }
            for( monster *mon : placed ) {
                animal_needs::arrive( *mon );
            }
            for( int i = 0; i < 2; ++i ) {
                placed[i]->set_hp( 0 );
                placed[i]->die( &here, nullptr );
            }
            g->cleanup_dead();
            g->invalidate_main_ui_adaptor();
            record( "command", "encounter:" + mode + ":" + site.to_string(), "ok", ++serial );
            std::ostringstream data;
            JsonOut out( data );
            out.start_object();
            out.member( "status", "ok" );
            out.member( "target", site );
            out.member( "source", source );
            out.member( "donors", count );
            out.member( "ids", ids );
            out.end_object();
            server::reply( id, data.str() );
            return nullptr;
        }
        for( int r = 5; r <= 22 && site == center; ++r ) {
            for( int dy : { r, -r } ) {
                for( int n = 0; n <= 24; ++n ) {
                    const int dx = n <= 12 ? n : 12 - n;
                    const auto pos = center + point( dx, dy );
                    const auto key = project_to<coords::sm>( pos );
                    if( crossing ) {
                        const auto off = project_remain<coords::sm>( pos.xy() ).remainder;
                        const auto exit = pos + point( 3, 0 );
                        bool clear = off.x() == SEEX - 3 && off.y() >= 2 && off.y() < SEEY - 2;
                        for( int x = -1; clear && x <= 2; ++x ) {
                            for( int y = -1; clear && y <= 1; ++y ) {
                                clear = free_ground( pos + point( x, y ) );
                            }
                        }
                        if( clear && free_ground( exit ) && animal_habitat::suitable_site( exit,
                                *MAPBUFFER.lookup_submap( project_to<coords::sm>( exit ) ) ) ) {
                            site = pos;
                            break;
                        }
                        continue;
                    }
                    if( wild ) {
                        if( colony && ( key != project_to<coords::sm>( pos + point::east ) ||
                                        !free_ground( pos + point::east ) ) ) {
                            continue;
                        }
                        if( free_ground( pos ) && here.ter( here.get_bub( pos ) ) == ter_str_id( "t_grass" ) &&
                            animal_habitat::suitable_site( pos, *MAPBUFFER.lookup_submap( key ) ) ) {
                            site = pos;
                            break;
                        }
                        continue;
                    }
                    if( pen ) {
                        bool clear = key == project_to<coords::sm>( pos + point( distance, 0 ) );
                        for( int x = -1; clear && x <= distance + 1; ++x ) {
                            for( int y = -1; clear && y <= 1; ++y ) {
                                clear = free_ground( pos + point( x, y ) );
                            }
                        }
                        if( clear ) {
                            site = pos;
                            break;
                        }
                        continue;
                    }
                    if( settlement ? key != project_to<coords::sm>( pos + point::east ) ||
                        key != project_to<coords::sm>( pos + point::north ) ||
                        !free_ground( pos + point::north ) :
                        key == project_to<coords::sm>( pos + point( distance, 0 ) ) ) {
                        continue;
                    }
                    bool ok = !resupply || ( free_ground( pos + point( 23, 0 ) ) &&
                                              free_ground( pos + point( 24, 0 ) ) );
                    for( int x = -1; ok && x <= ( armed ? 9 : 3 ); ++x ) {
                        ok = free_ground( pos + point( x, 0 ) );
                        if( room && x > 0 ) {
                            ok = ok && free_ground( pos + point( x, -1 ) ) && free_ground( pos + point( x, 1 ) );
                        }
                    }
                    if( ok ) {
                        site = pos;
                        break;
                    }
                }
                if( site != center ) {
                    break;
                }
            }
        }
        if( site == center ) {
            respond( id, "unavailable", &ctxt );
            return nullptr;
        }
        const auto near_pos = site + point::west;
        const auto far_pos = site + point( distance, 0 );
        const auto survivor = [&]( const tripoint_abs_ms &where, const std::string &name,
                                   const std::string &faction, bool guard ) {
            auto person = make_shared_fast<npc>();
            person->normalize();
            person->setID( g->assign_npc_id(), false );
            person->name = name;
            person->set_fac( faction_id( faction ) );
            person->mission = guard ? NPC_MISSION_GUARD : NPC_MISSION_NULL;
            person->spawn_at_precise( where );
            if( guard ) {
                item gun( itype_id( "glock_19" ) );
                gun.ammo_set( itype_id( "9mm" ), 2 );
                person->set_wielded_item( gun );
            }
            return person;
        };
        if( wild ) {
            monster *animal = g->place_critter_at( mtype_id( mode == "predator" ? "mon_wolf" :
                              "mon_wild_rabbit" ), here.get_bub( site ) );
            if( !animal ) {
                respond( id, "unavailable", &ctxt );
                return nullptr;
            }
            animal_needs::arrive( *animal );
            if( colony ) {
                monster *mate = g->place_critter_at( mtype_id( "mon_wild_rabbit" ), here.get_bub( far_pos ) );
                if( !mate ) {
                    g->remove_zombie( *animal );
                    respond( id, "unavailable", &ctxt );
                    return nullptr;
                }
                animal_needs::arrive( *mate );
            }
            if( crossing ) {
                for( int x = -1; x <= 2; ++x ) {
                    for( int y = -1; y <= 1; ++y ) {
                        const char *terrain = x < 0 || y != 0 ? "t_reinforced_glass" : "t_dirt";
                        here.ter_set( here.get_bub( site + point( x, y ) ), ter_str_id( terrain ).id() );
                    }
                }
            }
        } else if( pen ) {
            monster *animal = g->place_critter_at( mtype_id( hunt ? "mon_wolf" :
                              mode == "feed" ? "mon_chicken" : mode == "penned" ? "mon_wild_rabbit" : "mon_rabbit" ), here.get_bub( site ) );
            monster *prey = animal && hunt ? g->place_critter_at( mtype_id( "mon_wild_rabbit" ),
                            here.get_bub( far_pos ) ) : nullptr;
            if( !animal || ( hunt && !prey ) ) {
                if( animal ) {
                    g->remove_zombie( *animal );
                }
                respond( id, "unavailable", &ctxt );
                return nullptr;
            }
            animal_needs::arrive( *animal );
            if( prey ) {
                animal_needs::arrive( *prey );
            }
            for( int x = -1; x <= distance + 1; ++x ) {
                for( int y = -1; y <= 1; ++y ) {
                    const char *terrain = y != 0 || x < 0 || x > distance ? "t_reinforced_glass" :
                                          mode == "pasture" && x == distance ? "t_grass" : "t_dirt";
                    here.ter_set( here.get_bub( site + point( x, y ) ), ter_str_id( terrain ).id() );
                }
            }
            if( mode == "feed" ) {
                for( int i = 0; i < 3; ++i ) {
                    item grain( itype_id( "kernels" ), calendar::turn, 1 );
                    grain.is_favorite = i == 2;
                    here.add_item( here.get_bub( far_pos ), grain );
                }
            }
        } else if( settlement ) {
            auto worker = survivor( site, "周宁", "no_faction", false );
            auto partner = survivor( far_pos, "苏禾", "no_faction", false );
            item water( itype_id( "water" ), calendar::turn, 2 );
            if( !partner->wear_item( item( itype_id( "backpack" ) ), false ) ||
                !partner->try_add( water.in_its_container(), nullptr, nullptr, false ) ||
                !partner->try_add( item( itype_id( "pur_tablets" ), calendar::turn, 1 ), nullptr, nullptr, false ) ) {
                respond( id, "unavailable", &ctxt );
                return nullptr;
            }
            for( npc *resident : { worker.get(), partner.get() } ) {
                resident->set_thirst( 0 );
                resident->set_hunger( 0 );
                resident->set_sleepiness( 0 );
                here.ter_set( here.get_bub( resident->pos_abs() ), ter_str_id( "t_floor" ).id() );
            }
            here.ter_set( here.get_bub( site + point::north ), ter_str_id( "t_window_empty" ).id() );
            for( int i = 0; i < 6; ++i ) {
                item part( itype_id( i < 4 ? "2x4" : i == 4 ? "hammer" : "nail" ),
                           calendar::turn, i == 5 ? 11 : 1 );
                offscreen::history::mark_food( part, site, i );
                here.add_item( here.get_bub( site ), part );
            }
            overmap_buffer.insert_npc( worker );
            overmap_buffer.insert_npc( partner );
        } else if( monsters ) {
            monster *first = g->place_critter_at( mtype_id( "mon_zombie" ), here.get_bub( site ) );
            monster *second = first ? g->place_critter_at( mtype_id( "mon_triffid" ),
                              here.get_bub( far_pos ) ) : nullptr;
            if( !second ) {
                if( first ) {
                    g->remove_zombie( *first );
                }
                respond( id, "unavailable", &ctxt );
                return nullptr;
            }
            first->anger = second->anger = 100;
        } else if( duel ) {
            overmap_buffer.insert_npc( survivor( site, "商队守卫", "free_merchants", true ) );
            overmap_buffer.insert_npc( survivor( far_pos, "劫掠者", "hells_raiders", true ) );
        } else if( armed ) {
            const mtype_id type( "mon_zombie" );
            monster *enemy = g->place_critter_at( type, here.get_bub( near_pos ) );
            monster *listener = enemy ? g->place_critter_at( type, here.get_bub( far_pos ) ) : nullptr;
            if( !listener ) {
                if( enemy ) {
                    g->remove_zombie( *enemy );
                }
                respond( id, "unavailable", &ctxt );
                return nullptr;
            }
            enemy->anger = listener->anger = 100;
            enemy->set_hp( 1 );
            overmap_buffer.insert_npc( survivor( site, "林哨", "no_faction", true ) );
        } else {
            auto person = survivor( site, home ? "周宁" : "陈安", "no_faction", false );
            if( home ) {
                if( !person->wear_item( item( itype_id( "backpack" ) ), false ) ) {
                    respond( id, "unavailable", &ctxt );
                    return nullptr;
                }
                if( mode == "survival" || resupply ) {
                    person->set_part_hp_cur( body_part_torso, person->get_part_hp_max( body_part_torso ) - 10 );
                    person->set_thirst( 0 );
                    person->set_hunger( 0 );
                    person->set_sleepiness( 0 );
                    item water( itype_id( "water_clean" ), calendar::turn, 2 );
                    if( !person->try_add( water.in_its_container(), nullptr, nullptr, false ) ) {
                        respond( id, "unavailable", &ctxt );
                        return nullptr;
                    }
                }
            } else if( !here.add_field( here.get_bub( near_pos ), fd_fire, 1 ) ) {
                respond( id, "unavailable", &ctxt );
                return nullptr;
            }
            for( int x = 1; x <= 3; ++x ) {
                for( int y = -1; y <= 1; ++y ) {
                    const char *tile = y == 0 && ( x == 1 || ( resupply && x == 3 ) ) ? "t_door_c" :
                                       y == 0 && x == 2 ? "t_floor" : "t_wall";
                    here.ter_set( here.get_bub( site + point( x, y ) ), ter_str_id( tile ).id() );
                }
            }
            if( home ) {
                item apple( itype_id( "apple" ) );
                offscreen::history::mark_food( apple, far_pos, 0 );
                here.add_item( here.get_bub( far_pos ), apple );
                if( resupply ) {
                    for( int index = 1; index <= 2; ++index ) {
                        item extra( itype_id( "apple" ) );
                        offscreen::history::mark_food( extra, far_pos, index );
                        here.add_item( here.get_bub( far_pos ), extra );
                    }
                    item bottle = item( itype_id( "water_clean" ), calendar::turn, 2 ).in_its_container();
                    offscreen::history::mark_food( bottle, far_pos, 3 );
                    here.add_item( here.get_bub( far_pos ), bottle );
                    const auto source = site + point( 24, 0 );
                    here.ter_set( here.get_bub( source ), ter_str_id( "t_water_dispenser" ).id() );
                    for( item &water : here.i_at( here.get_bub( source ) ) ) {
                        if( water.typeId() == itype_id( "water_clean" ) ) {
                            water.charges = 12;
                            offscreen::history::mark_food( water, source, 0 );
                        }
                    }
                }
                item kept( itype_id( "apple" ) );
                kept.is_favorite = true;
                here.add_item( here.get_bub( far_pos ), kept );
            }
            overmap_buffer.insert_npc( person );
        }
        g->load_npcs();
        g->invalidate_main_ui_adaptor();
        record( "command", "encounter:" + mode + ":" + site.to_string(), "ok", ++serial );
        std::ostringstream data;
        JsonOut out( data );
        out.start_object();
        out.member( "status", "ok" );
        out.member( monsters || pen || wild ? "monster" : "npc", site );
        out.member( "near", near_pos );
        out.member( "far", far_pos );
        if( settlement ) {
            out.member( "window", site + point::north );
        }
        if( resupply ) {
            out.member( "source", site + point( 24, 0 ) );
        }
        out.end_object();
        server::reply( id, data.str() );
        return nullptr;
    }
    if( action == "wildfire" ) {
        const std::string mode = obj.get_string( "mode", "" );
        if( !player || paused || !telemetry::in_case() ||
            obj.get_string( "session", "" ) != session ||
            ( mode != "inspect" && mode != "ignite" && mode != "extinguish" ) ) {
            respond( id, paused ? "paused" : "wrong_context", &ctxt );
            return nullptr;
        }
        map &here = get_map();
        const tripoint_abs_ms avatar_pos = get_avatar().pos_abs();
        const auto base = project_to<coords::ms>( get_avatar().pos_abs_omt() );
        tripoint_abs_ms target = base;
        bool valid = false;
        if( mode != "inspect" ) {
            if( !obj.read( "position", target ) || target.z() != 0 ||
                project_to<coords::omt>( target ) != get_avatar().pos_abs_omt() ) {
                respond( id, "invalid", &ctxt );
                return nullptr;
            }
        }
        for( int y = 3; y < 2 * SEEY - 3 && !valid; ++y ) {
            for( int x = 3; x < 2 * SEEX - 3; ++x ) {
                const auto p = base + point( x, y );
                if( ( mode != "inspect" && p != target ) || !here.inbounds( p ) ||
                    std::max( std::abs( avatar_pos.x() - p.x() ), std::abs( avatar_pos.y() - p.y() ) ) < 5 ) {
                    continue;
                }
                const auto local = here.get_bub( p );
                const auto offset = project_remain<coords::sm>( p.xy() ).remainder;
                const submap *sm = MAPBUFFER.lookup_submap( project_to<coords::sm>( p ) );
                if( !sm || !offscreen::wild::fuel( p, *sm, offset ) ||
                    get_creature_tracker().creature_at<Creature>( p ) ) {
                    continue;
                }
                if( mode == "extinguish" ) {
                    if( !here.has_field_at( local, fd_fire ) ) {
                        continue;
                    }
                    here.remove_field( local, fd_fire );
                } else if( sm->get_field( offset ).field_count() != 0 ||
                           ( mode == "ignite" && !here.add_field( local, fd_fire, 1 ) ) ) {
                    continue;
                }
                target = p;
                valid = true;
                break;
            }
        }
        if( !valid ) {
            respond( id, "unavailable", &ctxt );
            return nullptr;
        }
        record( "command", "wildfire:" + mode + ":" + target.to_string(), "ok", ++serial );
        std::ostringstream buffer;
        JsonOut out( buffer );
        out.start_object();
        out.member( "status", "ok" );
        out.member( "position", target );
        out.member( "burning", here.has_field_at( here.get_bub( target ), fd_fire ) );
        out.end_object();
        server::reply( id, buffer.str() );
        return nullptr;
    }
    if( action == "watch" || action == "unwatch" ) {
        std::string description;
        const std::string status = player ? tracking::change( obj, action == "unwatch",
                                   description ) : "wrong_context";
        if( status == "ok" ) {
            record( action, description );
        }
        respond( id, status, &ctxt, 0, sequence );
        return nullptr;
    }
    if( action == "key" || action == "mouse" || action == "text" || action == "gamepad" ) {
        raw_input( id, obj, ctxt, action, key );
        return nullptr;
    }
    const bool menu = action == "menu" || action == "choose";
    std::string name;
    std::string label = action;
    if( action == "move" ) {
        static const std::map<std::string, point> directions = {
            { "north", { 0, -1 } }, { "south", { 0, 1 } }, { "east", { 1, 0 } }, { "west", { -1, 0 } },
            { "northeast", { 1, -1 } }, { "northwest", { -1, -1 } },
            { "southeast", { 1, 1 } }, { "southwest", { -1, 1 } }
        };
        const auto it = directions.find( obj.get_string( "direction" ) );
        if( it == directions.end() || obj.get_int( "steps", 1 ) != 1 ) {
            respond( id, "invalid" );
            return nullptr;
        }
        label += ":" + it->first;
        name = action_ident( get_movement_action_from_delta(
                                 tripoint_rel_ms( it->second.x, it->second.y, 0 ), iso_rotate::yes ) );
    } else if( action == "wait" ) {
        name = "pause";
    } else if( action == "choose" ) {
        name = "CONFIRM";
    } else if( action == "command" || menu ) {
        name = obj.get_string( "name" );
        if( !plain( name, 160 ) || !direct_action( name ) ||
            ( action == "command" && !ctxt.ctxt.is_registered_action( name ) ) ) {
            respond( id, "invalid" );
            return nullptr;
        }
        label += ":" + name;
    } else {
        respond( id, "invalid" );
        return nullptr;
    }

    const auto &actions = ctxt.actions;
    const auto found = std::find( actions.begin(), actions.end(), name );
    std::string rejection;
    if( paused ) {
        rejection = "paused";
    } else if( player == menu || obj.get_string( "context", menu ? "" : ctxt.category ) != ctxt.category ) {
        rejection = "wrong_context";
    } else if( found == actions.end() ) {
        rejection = "unavailable";
    } else if( action == "choose" ) {
        const int index = obj.get_int( "index" );
        if( !has_list( ctxt ) || index < 0 || static_cast<size_t>( index ) >= current_list->filtered.size() ) {
            rejection = "unavailable";
        } else {
            uilist &list = current_list->menu;
            const int row = current_list->filtered[index];
            const uilist_entry &entry = list.entries.at( row );
            const std::string text = remove_color_tags( entry.txt );
            if( text != obj.get_string( "text" ) ) {
                rejection = "wrong_context";
            } else if( !entry.enabled || !list.allow_confirm ) {
                rejection = "unavailable";
            } else {
                list.set_selected( row );
                list.fselected = index;
                label = "choose:" + text;
            }
        }
    } else if( action == "command" || menu ) {
        label = "do:" + ctxt.ctxt.get_action_name( name );
    }
    ++serial;
    if( !rejection.empty() ) {
        record( "command", label, rejection, serial );
        respond( id, rejection, &ctxt, serial );
        return nullptr;
    }
    if( menu ) {
        record( "command", label, "sent", serial );
        respond( id, "sent", &ctxt, serial );
    } else {
        const std::string operation = action == "command" ? "command:" + name : action;
        pending = { id, operation, turn(), position( get_avatar() ), std::chrono::steady_clock::now(),
                    obj.get_int( "timeout_ms", 0 ) };
        record( "command", label, "pending", serial );
    }
    return &*found;
}
} // namespace

bool start( int port )
{
    active = server::listen_local( port );
    session = std::to_string( std::chrono::system_clock::now().time_since_epoch().count() );
    if( active ) {
        telemetry::initialize( session );
    }
    return active;
}

bool enabled()
{
    return active;
}

void game_message( const std::string &text, int count, bool warning )
{
    latest_message = remove_color_tags( text );
    if( warning ) {
        last_warning = latest_message;
    }
    record( "message", latest_message, warning ? "warning" : "info", count );
}

bool debug_menu_requested()
{
    return active && pending.id && pending.action == "command:debug";
}

bool drawing_pointer()
{
    return pointer != nullptr;
}

// SDL refreshes the physical mouse position each frame. Apply this input afterwards.
void apply_pointer()
{
    if( !pointer ) {
        return;
    }
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags &= ~ImGuiConfigFlags_NoMouse;
    io.AddMousePosEvent( pointer->mouse_pos.x, pointer->mouse_pos.y );
    const auto button = static_cast<MouseInput>( pointer->get_first_input() );
    if( button == MouseInput::ScrollWheelUp || button == MouseInput::ScrollWheelDown ) {
        io.AddMouseWheelEvent( 0, button == MouseInput::ScrollWheelUp ? 1 : -1 );
    } else if( button == MouseInput::LeftButtonPressed || button == MouseInput::LeftButtonReleased ) {
        io.AddMouseButtonEvent( 0, button == MouseInput::LeftButtonPressed );
    } else if( button == MouseInput::RightButtonPressed || button == MouseInput::RightButtonReleased ) {
        io.AddMouseButtonEvent( 1, button == MouseInput::RightButtonPressed );
    }
}

int report_error( const std::string &message, bool ignored )
{
    // Bound the event history even when a diagnostic includes an entire data file.
    size_t end = std::min<size_t>( message.size(), 1200 );
    while( end && end < message.size() && ( message[end] & 0xc0 ) == 0x80 ) {
        --end;
    }
    record( "error", message.substr( 0, end ) +
            ( end < message.size() ? "… (debug.log)" : "" ), ignored ? "ignored" : "pending" );
    return sequence;
}

void error_handled( int id, bool ignored )
{
    record( "error_result", "", ignored ? "ignored" : "continued", id );
}

std::string player_input( input_context &ctxt )
{
    tracking::sample_changes();
    restore_on_out_of_scope<input_context *> restore( player_context );
    player_context = &ctxt;
    return ctxt.handle_input();
}

std::string list_input( input_context &ctxt, int timeout, uilist &menu,
                        const std::vector<int> &filtered )
{
    restore_on_out_of_scope<list_view *> restore( current_list );
    list_view view{ ctxt, menu, filtered };
    current_list = &view;
    return ctxt.handle_input( timeout );
}

const std::string *poll( const prompt &ctxt, input_event &key )
{
    // Use the real ignore action, once per stop. Never toggle the safety option,
    // whitelist a creature, or dismiss a laser lock, debug screen or user pause.
    if( &ctxt.ctxt == player_context ) {
        const bool stopped = g->safe_mode == SAFE_MODE_STOP;
        if( ignoring_threat ) {
            ignoring_threat = false;
            if( !stopped ) {
                ++safety_count;
                record( "safety", "已忽略当前威胁，安全模式仍开启。", "cleared" );
            } else {
                record( "safety", "安全提示未解除，停止自动重试。", "blocked" );
            }
        }
        if( !stopped ) {
            stop_reported = false;
        } else if( !paused && !stop_reported && ( telemetry::in_case() || pending.id || sent.number ) ) {
            static const efftype_id laser( "laserlocked" );
            const auto it = std::find( ctxt.actions.begin(), ctxt.actions.end(), "ignore_enemy" );
            if( it != ctxt.actions.end() && !get_avatar().has_effect( laser ) &&
                !g->check_safe_mode_allowed() ) {
                stop_reported = true;
                ignoring_threat = true;
                record( "safety", "检测到安全暂停，执行「忽略当前敌人」。", "detected" );
                return &*it;
            }
        }
    }
    // Stop at the next input request, before any human or client wait.
    simulation_performance::finish_action();
    finish( &ctxt );
    // Bound work per frame so local input remains responsive.
    for( int i = 0; i < 8; ++i ) {
        const server::request req = server::receive();
        if( !req.id ) {
            break;
        }
        try {
            const auto obj = json_loader::from_string( req.line ).get_object();
            const std::string *result = dispatch( req.id, obj, ctxt, key );
            if( result || key.type != input_event_t::error ) {
                if( !pending.id && !ctxt.debug_id ) {
                    sent = { serial, turn(), std::chrono::steady_clock::now() };
                }
                return result;
            }
        } catch( const std::exception & ) {
            respond( req.id, "invalid" );
        }
    }
    return nullptr;
}

void game_ended()
{
    if( active ) {
        simulation_performance::finish_action();
        finish( nullptr );
        tracking::clear();
        ecology::clear();
        horde_region::stop();
        latest_message.clear();
        last_warning.clear();
        ignoring_threat = stop_reported = false;
        safety_count = 0;
        plan.clear();
        record( "control", "ended" );
        telemetry::reset();
    }
}
} // namespace automation
