#include "automation_telemetry.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <system_error>

#include "automation_watch.h"
#include "calendar.h"
#include "coordinates.h"
#include "json.h"
#include "path_info.h"
#include "sdltiles.h"

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#endif

namespace automation::telemetry
{
namespace
{
std::string filename;
std::ofstream stream;
bool running = false;
bool capturing = false;
#if defined(TILES)
int shots = 0;
#endif
double peak = 0;
int npc_count = 0;
int monster_count = 0;
using timer = std::chrono::steady_clock;
timer::time_point last_frame;
int frames = 0;
double fps = 0;

int now()
{
    return to_turn<int>( calendar::turn );
}

double memory()
{
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters{};
    if( GetProcessMemoryInfo( GetCurrentProcess(), &counters, sizeof( counters ) ) ) {
        return counters.WorkingSetSize / 1048576.0;
    }
#endif
    return -1;
}

// Keep an independent high-water mark rather than trusting the scheduler's own last time.
// Intervals are half open. A return before the next tick can leave an unsimulated tail.
std::map<tripoint_abs_sm, int> covered;

void area( const tripoint_abs_sm &pos, const std::string &phase, const std::string &label,
           int seconds, int gap, int overlap, int steps = 0, int npcs = 0, int monsters = 0,
           int pending_seconds = 0, int paused_seconds = 0 )
{
    const std::string slots = tracking::watched_slots( pos );
    const std::string location = ( slots.empty() ? "" : "[" + slots + "] " ) + pos.to_string();
    const std::string issue = gap || overlap ? "，未覆盖 " + std::to_string( gap ) +
                              " 秒，重复 " + std::to_string( overlap ) + " 秒" : "";
    emit( "simulation", location + " " + label + " " + std::to_string( seconds ) + " 秒" + issue,
    [&]( JsonOut &out ) {
        out.member( "slots", slots );
        out.member( "phase", phase );
        out.member( "pos", std::vector<int>{pos.x(), pos.y(), pos.z()} );
        out.member( "seconds", seconds );
        out.member( "gap", gap );
        out.member( "overlap", overlap );
        out.member( "steps", steps );
        out.member( "pending_seconds", pending_seconds );
        out.member( "paused_seconds", paused_seconds );
        out.member( "npcs", npcs );
        out.member( "monsters", monsters );
    } );
    if( !issue.empty() && !slots.empty() ) {
        emit( "anomaly", location + " 模拟时间不连续" + issue );
    }
}
} // namespace

long long wall_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch() ).count();
}

void initialize( const std::string &session )
{
    std::error_code ec;
    const auto dir = std::filesystem::absolute( std::filesystem::u8path( PATH_INFO::user_dir() ), ec );
    if( !ec ) {
        filename = ( dir.lexically_normal() / ( "automation-" + session + ".jsonl" ) ).u8string();
    }
}

const std::string &path()
{
    return filename;
}

bool recording()
{
    return !filename.empty();
}

void emit( const std::string &kind, const std::string &text,
           const std::function<void( JsonOut & )> &fields )
{
    if( !recording() || capturing ) {
        return;
    }
    // Open lazily, since the user directory is created after argument parsing.
    if( !stream.is_open() ) {
        stream.open( std::filesystem::u8path( filename ), std::ios::app | std::ios::binary );
    }
    if( !stream ) {
        return;
    }
    std::ostringstream line;
    JsonOut out( line );
    out.start_object();
    out.member( "kind", kind );
    out.member( "text", text );
    out.member( "turn", now() );
    out.member( "wall_ms", wall_ms() );
    if( fields ) {
        fields( out );
    }
#if defined(TILES)
    if( ( kind == "error" || kind == "anomaly" || kind == "timeout" ) && last_frame != timer::time_point{} ) {
        const std::string shot = filename.substr( 0, filename.size() - 6 ) + "-" +
                                 std::to_string( ++shots ) + ".png";
        capturing = true;
        const bool saved = save_screenshot( shot );
        capturing = false;
        if( saved ) {
            out.member( "shot", shot );
        }
    }
#endif
    out.end_object();
    stream << line.str() << '\n';
    // Batch high-volume submap records, flush at the end of each scheduler tick.
    if( kind != "simulation" ) {
        stream.flush();
    }
}

bool in_case()
{
    return running;
}

void begin( const std::string &name, const std::string &goal, const std::vector<std::string> &checks )
{
    running = true;
    peak = 0;
    emit( "start", name, [&]( JsonOut &out ) {
        out.member( "goal", goal );
        out.member( "checks", checks );
    } );
    tracking::sample_changes( true );
}

void end()
{
    if( running ) {
        emit( "end", "结束测试" );
        running = false;
    }
}

void reset()
{
    end();
    covered.clear();
    peak = 0;
    npc_count = monster_count = 0;
}

void frame()
{
    if( !recording() ) {
        return;
    }
    const auto t = timer::now();
    const double delta = std::chrono::duration<double>( t - last_frame ).count();
    ++frames;
    if( delta >= 1 ) {
        fps = frames / delta;
        frames = 0;
        last_frame = t;
    }
}

void scheduled( const tripoint_abs_sm &pos )
{
    if( recording() ) {
        covered[pos] = now();
        area( pos, "register", "登记后台区域", 0, 0, 0 );
    }
}

void simulated( const tripoint_abs_sm &pos, bool catch_up, int seconds, int steps,
                int npcs, int monsters, bool remains, int end_turn, int active_seconds )
{
    if( !recording() ) {
        return;
    }
    const int start = end_turn - seconds;
    int &through = covered.emplace( pos, start ).first->second;
    const int gap = std::max( 0, start - through );
    const int overlap = std::clamp( through - start, 0, seconds );
    through = std::max( through, end_turn );
    area( pos, catch_up ? "catch_up" : "background", catch_up ? "载入补算" : "后台推进",
          active_seconds, gap, overlap, steps, npcs, monsters, now() - end_turn,
          seconds - active_seconds );
    if( !catch_up ) {
        npc_count += npcs;
        monster_count += monsters;
        if( !remains ) {
            covered.erase( pos );
        }
    }
}

void resumed( const tripoint_abs_sm &pos, int elapsed, bool ran )
{
    if( !recording() ) {
        return;
    }
    const auto it = covered.find( pos );
    const int tail = it != covered.end() ? now() - it->second : ran ? 0 : elapsed;
    area( pos, "resume", "区域重新载入，距上次调度", elapsed, std::max( 0, tail ), std::max( 0, -tail ) );
    covered.erase( pos );
}

void performance( int active, int due, int processed, double ms )
{
    if( !recording() ) {
        return;
    }
    peak = std::max( peak, ms );
    emit( "performance", "后台调度完成", [&]( JsonOut &out ) {
        out.member( "active", active );
        out.member( "due", due );
        out.member( "processed", processed );
        out.member( "backlog", due - processed );
        out.member( "npcs", npc_count );
        out.member( "monsters", monster_count );
        out.member( "ms", ms );
        out.member( "peak_ms", peak );
        out.member( "fps", std::chrono::duration<double>( timer::now() - last_frame ).count() > 2 ? 0.0 : fps );
        out.member( "memory_mb", memory() );
    } );
    npc_count = monster_count = 0;
}
} // namespace automation::telemetry
