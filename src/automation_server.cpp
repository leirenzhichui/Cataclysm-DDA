#include "automation_server.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>

#if defined(_WIN32)
#include <winsock2.h>
#if defined(_MSC_VER)
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace automation::server
{
namespace
{
#if defined(_WIN32)
using handle = SOCKET;
constexpr handle invalid = INVALID_SOCKET;
bool would_block()
{
    return WSAGetLastError() == WSAEWOULDBLOCK;
}
void release( handle fd )
{
    closesocket( fd );
}
bool nonblocking( handle fd )
{
    u_long on = 1;
    return ioctlsocket( fd, FIONBIO, &on ) == 0;
}
#else
using handle = int;
constexpr handle invalid = -1;
bool would_block()
{
    return errno == EAGAIN || errno == EINTR
#if EAGAIN != EWOULDBLOCK
           || errno == EWOULDBLOCK
#endif
           ;
}
void release( handle fd )
{
    close( fd );
}
bool nonblocking( handle fd )
{
#if defined(SO_NOSIGPIPE)
    int on = 1;
    setsockopt( fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof( on ) );
#endif
    return fcntl( fd, F_SETFL, O_NONBLOCK ) == 0;
}
#endif

using clock_type = std::chrono::steady_clock;
struct client {
    handle fd = invalid;
    int id = 0;
    clock_type::time_point deadline;
    std::string input;
    std::string output;
    bool dispatched = false;

    void reset() {
        if( fd != invalid ) {
            release( fd );
        }
        *this = client{};
    }

    void flush() {
#if defined(MSG_NOSIGNAL)
        constexpr int flags = MSG_NOSIGNAL;
#else
        constexpr int flags = 0;
#endif
        const int n = send( fd, output.data(), static_cast<int>( output.size() ), flags );
        if( n > 0 ) {
            output.erase( 0, n );
        }
        if( output.empty() || n == 0 || ( n < 0 && !would_block() ) ) {
            reset();
        }
    }
};

struct listener {
    handle fd = invalid;
    std::array<client, 12> clients;
    int serial = 0;
    ~listener() {
        for( client &c : clients ) {
            c.reset();
        }
        if( fd != invalid ) {
            release( fd );
#if defined(_WIN32)
            WSACleanup();
#endif
        }
    }
};

listener &service()
{
    static listener instance;
    return instance;
}
} // namespace

bool listen_local( int port )
{
    listener &s = service();
    if( s.fd != invalid || port < 1 || port > 65535 ) {
        return false;
    }
#if defined(_WIN32)
    WSADATA data;
    if( WSAStartup( MAKEWORD( 2, 2 ), &data ) != 0 ) {
        return false;
    }
#endif
    handle fd = socket( AF_INET, SOCK_STREAM, IPPROTO_TCP );
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
    addr.sin_port = htons( static_cast<uint16_t>( port ) );
    if( fd == invalid || !nonblocking( fd ) ||
        bind( fd, reinterpret_cast<sockaddr *>( &addr ), sizeof( addr ) ) != 0 ||
        listen( fd, 12 ) != 0 ) {
        if( fd != invalid ) {
            release( fd );
        }
#if defined(_WIN32)
        WSACleanup();
#endif
        return false;
    }
    s.fd = fd;
    return true;
}

request receive()
{
    listener &s = service();
    const auto now = clock_type::now();
    bool accepting = true;
    for( client &c : s.clients ) {
        if( c.fd != invalid && !c.dispatched && now > c.deadline ) {
            c.reset();
        }
        if( c.fd == invalid && accepting ) {
            handle fd = accept( s.fd, nullptr, nullptr );
            if( fd == invalid ) {
                accepting = false;
            } else if( !nonblocking( fd ) ) {
                release( fd );
            } else {
                c.fd = fd;
                s.serial = s.serial == std::numeric_limits<int>::max() ? 1 : s.serial + 1;
                c.id = s.serial;
                c.deadline = now + std::chrono::seconds( 3 );
            }
        }
        if( c.fd == invalid || c.dispatched ) {
            continue;
        }
        if( !c.output.empty() ) {
            c.flush();
            continue;
        }
        char buf[4096];
        const int n = recv( c.fd, buf, sizeof( buf ), 0 );
        if( n <= 0 ) {
            if( n == 0 || !would_block() ) {
                c.reset();
            }
            continue;
        }
        c.input.append( buf, n );
        if( c.input.size() > sizeof( buf ) || c.input.front() != '{' ) {
            c.reset();
            continue;
        }
        const auto end = c.input.find( '\n' );
        if( end != std::string::npos ) {
            // Never run an abandoned command after a long map load.
            if( end + 1 != c.input.size() || recv( c.fd, buf, 1, MSG_PEEK ) == 0 ) {
                c.reset();
                continue;
            }
            c.dispatched = true;
            return { c.id, c.input.substr( 0, end ) };
        }
    }
    return {};
}

void reply( int id, const std::string &response )
{
    for( client &c : service().clients ) {
        if( c.id == id && c.dispatched ) {
            c.output = response + "\n";
            c.dispatched = false;
            c.deadline = clock_type::now() + std::chrono::seconds( 3 );
            c.flush();
            break;
        }
    }
}
} // namespace automation::server
