/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// Everybody comes back at once, through real QUIC and WebTransport, by hand (gateway_return.sh):
//
//   quic_return <ip> <port> --sessions N [--stay S] [--waves 12,37] [--away MS] [--within MS] [--slow PERCENT]
//               [--threads T] [--drop 0|1] [--seconds S]
//
// Players join and play. At each wave all but S of them are gone in the same instant, half without a goodbye. Each
// comes back after MS away and a random part of --within, with a new grant, and tries again with another when it is
// refused or five seconds pass. Slow ones have 150 ms more each way and lose a packet in twenty. With --drop 0
// nobody leaves by himself: the gateway ends them, because the game server went.
//
// Standard output is the gateway core's standard input: grants when they are due, and stats around each wave.
// The report goes to standard error. What the game's stand-in sends says when, so those who stay show what a wave
// costs those who play.

#include "quic_test_client.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <netinet/udp.h>
#include <random>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <thread>
#include <time.h>
#include <unistd.h>

#ifndef UDP_GRO
#define UDP_GRO 104
#endif // #ifndef UDP_GRO

static std::map<std::string, std::string> options;

static int number( const char * name, int otherwise )
{
    const auto found = options.find( name );
    return found == options.end() ? otherwise : atoi( found->second.c_str() );
}

static const int64_t Millisecond = 1000000;
static const int64_t Second = 1000000000;
static const int Tries = 2;                             // grants for each player and wave

static int64_t nanoseconds()
{
    timespec t;
    clock_gettime( CLOCK_MONOTONIC, &t );
    return int64_t( t.tv_sec ) * Second + t.tv_nsec;
}

static std::string handle_of( int grant, int choice )
{
    char text[40];
    snprintf( text, sizeof( text ), "%016x%016x", 0x78, grant * 4 + choice );
    return text;
}

static int grant_of( int players, int player, int wave, int attempt )
{
    return ( wave * Tries + attempt % Tries ) * players + player;
}

struct Phase                                            // what those who stay saw of the game in some seconds of its time
{
    int64_t from = 0, to = 0;
    std::vector<uint32_t> late;                         // microseconds
    uint64_t lost = 0, got = 0;
};

struct Back
{
    bool slow, asked_twice, proven;
    int64_t begun, open, plays;                         // when it first tried, had its session, and heard the game
    int64_t gone;                                       // when it was dropped
};

struct Shared
{
    std::mutex mutex;
    std::vector<std::vector<Back>> waves;
    std::vector<Phase> phases;                          // two for each wave: before and during
    std::map<int, int> refused;                         // by status, -1 for no answer in time, -2 for an error
    std::atomic<int> playing = 0;
    std::atomic<int> ended = 0;                         // by the gateway
    std::vector<int64_t> wave_at;
};

static void run( sockaddr_in to, int first, int count, int64_t start, Shared * shared )
{
    struct Seen
    {
        uint32_t low = 0, high = 0;
        uint64_t got = 0;
    };
    struct Player
    {
        std::unique_ptr<QuicTestClient> client;
        int fd = -1, number = 0, attempt = 0, wave = 0;
        bool slow = false, stays = false, playing = false, twice = false, proven = false;
        int64_t due = 0, begun = 0, tried = 0, open = 0, gone = 0;
        std::deque<std::pair<int64_t, std::vector<uint8_t>>> out, in;           // a slow one's packets on their way
        std::vector<Seen> seen;
    };
    std::mt19937 random( uint32_t( first + 1 ) );
    const auto below = [&]( int64_t n )
    { return n > 0 ? int64_t( ( uint64_t( random() ) << 32 | uint64_t( random() ) ) % uint64_t( n ) ) : 0; };
    const int players = number( "sessions", 1000 ), stay = number( "stay", 0 ), slow = number( "slow", 10 );
    const int64_t away = number( "away", 0 ) * Millisecond, within = number( "within", 3000 ) * Millisecond;
    const bool drop = number( "drop", 1 ) != 0;
    const int poll = epoll_create1( 0 );
    std::vector<uint8_t> buffer( 65536 );
    const std::string input( 100, 'i' );
    const int64_t period = Second / 60, delay = 150 * Millisecond;
    std::vector<std::vector<uint32_t>> late( shared->phases.size() );

    std::vector<Player> all( static_cast<size_t>( count ) );
    for ( int i = 0; i < count; i++ )
    {
        Player & p = all[size_t( i )];
        p.number = first + i;
        p.stays = p.number * 7 % players < stay;                                // spread over the threads
        p.slow = !p.stays && p.number * 13 % 100 < slow;
        p.due = start + below( 4 * Second );
        p.seen.resize( shared->phases.size() );
    }

    const auto flush = [&]( Player & p, const std::string * payload = nullptr )
    {
        if ( !p.client )
        {
            return;
        }
        p.client->write( [&]( const uint8_t * d, size_t n )
                         {
            if ( !p.slow ){
                (void) !send( p.fd, d, n, 0 );
}
            else if ( below( 20 ) ){
                p.out.emplace_back( nanoseconds() + delay, std::vector<uint8_t>( d, d + n ) );
} }, payload );
    };
    const auto leave = [&]( Player & p, bool goodbye )
    {
        if ( goodbye && p.client && !p.client->error )
        {
            p.client->close( [&]( const uint8_t * d, size_t n )
                             { (void) !send( p.fd, d, n, 0 ); } );
        }
        p.client.reset();
        if ( p.fd >= 0 )
        {
            close( p.fd );
        }
        p.fd = -1;
        p.out.clear();
        p.in.clear();
        if ( p.playing )
        {
            shared->playing--;
        }
        p.playing = false;
    };
    const auto lose = [&]( Player & p, int64_t now, int wave )
    {
        p.gone = now;
        p.wave = wave;
        p.attempt = 0;
        p.twice = p.proven = false;
        p.begun = p.open = 0;
        p.due = now + away + below( within );
    };

    int64_t tick = ( nanoseconds() / period + 1 ) * period;
    size_t wave = 0;                                    // those behind us
    for ( ;; )
    {
        int64_t now = nanoseconds();
        if ( wave < shared->wave_at.size() && now >= shared->wave_at[wave] )
        {
            wave++;
            for ( Player & p : all )
            {
                if ( p.stays || !drop )
                {
                    continue;
                }
                leave( p, p.number % 2 == 0 );
                lose( p, now, int( wave ) );
            }
        }

        epoll_event events[64];
        const int ready = epoll_wait( poll, events, 64, tick - now > 1500000 ? 1 : 0 );
        now = nanoseconds();
        for ( int i = 0; i < ready; i++ )
        {
            Player & p = all[events[i].data.u64];
            if ( !p.client )
            {
                continue;
            }
            p.client->now = now;
            for ( int reads = 0; reads < 8; reads++ )
            {
                char control[64];
                iovec part = { buffer.data(), buffer.size() };
                msghdr message = {};
                message.msg_iov = &part;
                message.msg_iovlen = 1;
                message.msg_control = control;
                message.msg_controllen = sizeof( control );
                const ssize_t bytes = recvmsg( p.fd, &message, 0 );
                if ( bytes <= 0 )
                {
                    break;
                }
                int segment = int( bytes );
                for ( cmsghdr * c = CMSG_FIRSTHDR( &message ); c; c = CMSG_NXTHDR( &message, c ) )
                {
                    if ( c->cmsg_level == IPPROTO_UDP && c->cmsg_type == UDP_GRO )
                    {
                        memcpy( &segment, CMSG_DATA( c ), sizeof( segment ) );
                    }
                }
                for ( ssize_t at = 0; at < bytes; at += segment )
                {
                    const uint8_t * d = buffer.data() + at;
                    const size_t n = size_t( std::min<ssize_t>( segment, bytes - at ) );
                    if ( !p.slow )
                    {
                        p.client->receive( d, n );
                    }
                    else if ( below( 20 ) )
                    {
                        p.in.emplace_back( now + delay, std::vector<uint8_t>( d, d + n ) );
                    }
                }
            }
            flush( p );
        }

        const bool ticks = now >= tick;
        if ( ticks )
        {
            tick = ( now / period + 1 ) * period;       // all send in the same instant
        }
        for ( Player & p : all )
        {
            if ( p.slow && p.client )
            {
                p.client->now = now;
                bool any = false;
                for ( ; !p.in.empty() && p.in.front().first <= now; p.in.pop_front(), any = true )
                {
                    p.client->receive( p.in.front().second.data(), p.in.front().second.size() );
                }
                if ( any )
                {
                    flush( p );
                }
                for ( ; !p.out.empty() && p.out.front().first <= now; p.out.pop_front() )
                {
                    (void) !send( p.fd, p.out.front().second.data(), p.out.front().second.size(), 0 );
                }
            }

            if ( p.client && p.open == 0 && p.client->status == 200 )
            {
                p.open = now;
                p.proven = p.proven || p.client->retries > 0;
            }
            const bool failed = p.client && !p.open && ( p.client->status > 200 || p.client->error || now - p.tried > 5 * Second );
            const bool ended = p.client && p.open && ( p.client->error || p.client->sessionEnded );
            if ( failed )
            {
                {
                    const std::lock_guard<std::mutex> lock( shared->mutex );
                    shared->refused[p.client->status > 200 ? p.client->status : p.client->error ? -2
                                                                                                : -1]++;
                }
                leave( p, false );
                p.attempt++;
                p.twice = true;
                p.due = now + 250 * Millisecond;
            }
            else if ( ended )
            {
                shared->ended++;
                leave( p, false );
                lose( p, now, int( wave ) );
            }

            if ( !p.client && p.due && now >= p.due )
            {
                p.due = 0;
                p.tried = now;
                p.begun = p.begun ? p.begun : now;
                p.fd = socket( AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0 );
                (void) !connect( p.fd, (sockaddr *) &to, sizeof( to ) );
                const int on = 1, room = 1 << 20;
                setsockopt( p.fd, IPPROTO_UDP, UDP_GRO, &on, sizeof( on ) );
                setsockopt( p.fd, SOL_SOCKET, SO_RCVBUF, &room, sizeof( room ) );
                p.client = std::make_unique<QuicTestClient>( 0x0A000002, uint16_t( 1000 + p.number ), now );
                p.client->path = "/game?group=" + handle_of( grant_of( players, p.number, p.wave, p.attempt ), 0 );
                Player * const self = &p;
                p.client->datagram = [self, shared, &late]( const uint8_t * d, size_t n )
                {
                    if ( n < 12 )
                    {
                        return;
                    }
                    int64_t time;
                    uint32_t sequence;
                    memcpy( &time, d, 8 );
                    memcpy( &sequence, d + 8, 4 );
                    if ( !self->playing )
                    {
                        self->playing = true;
                        shared->playing++;
                        const std::lock_guard<std::mutex> lock( shared->mutex );
                        shared->waves[size_t( self->wave )].push_back( { self->slow, self->twice, self->proven, self->begun, self->open, self->client->now, self->gone } );
                    }
                    if ( !self->stays )
                    {
                        return;
                    }
                    for ( size_t i = 0; i < shared->phases.size(); i++ )
                    {
                        if ( time < shared->phases[i].from || time >= shared->phases[i].to )
                        {
                            continue;
                        }
                        Seen & seen = self->seen[i];
                        seen.low = seen.got ? std::min( seen.low, sequence ) : sequence;
                        seen.high = seen.got ? std::max( seen.high, sequence ) : sequence;
                        seen.got++;
                        late[i].push_back( uint32_t( ( nanoseconds() - time ) / 1000 ) );
                    }
                };
                epoll_event event = {};
                event.events = EPOLLIN;
                event.data.u64 = size_t( &p - all.data() );
                epoll_ctl( poll, EPOLL_CTL_ADD, p.fd, &event );
                flush( p );
            }
            else if ( ticks && p.client )
            {
                p.client->now = now;
                flush( p, p.open ? &input : nullptr );
            }
        }

        if ( now >= start + number( "seconds", 60 ) * Second )
        {
            break;
        }
    }
    const std::lock_guard<std::mutex> lock( shared->mutex );
    for ( size_t i = 0; i < shared->phases.size(); i++ )
    {
        Phase & phase = shared->phases[i];
        phase.late.insert( phase.late.end(), late[i].begin(), late[i].end() );
        for ( const Player & p : all )
        {
            phase.got += p.seen[i].got;
            phase.lost += p.seen[i].got ? p.seen[i].high - p.seen[i].low + 1 - p.seen[i].got : 0;
        }
    }
}

template <typename T> static T at( std::vector<T> & values, double share )
{
    if ( values.empty() )
    {
        return 0;
    }
    std::sort( values.begin(), values.end() );
    return values[size_t( share * double( values.size() - 1 ) )];
}

int main( int count, char ** arguments )
{
    if ( count < 3 )
    {
        fprintf( stderr, "usage: quic_return <ip> <port> --option value ... (see the top of quic_return.cpp)\n" );
        return 2;
    }
    for ( int i = 3; i + 1 < count; i += 2 )
    {
        options[arguments[i] + 2] = arguments[i + 1];
    }
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons( uint16_t( atoi( arguments[2] ) ) );
    inet_pton( AF_INET, arguments[1], &to.sin_addr );

    Shared shared;
    const int64_t start = nanoseconds() + number( "after", 1 ) * Second;
    const std::string waves = options.count( "waves" ) ? options["waves"] : "12,37";
    for ( const char * p = waves.c_str(); *p; p += strcspn( p, "," ), p += *p == ',' )
    {
        shared.wave_at.push_back( start + atoi( p ) * Second );
    }
    shared.waves.resize( shared.wave_at.size() + 1 );
    for ( const int64_t wave : shared.wave_at )
    {
        shared.phases.push_back( { wave - 5 * Second, wave - Second / 2, {}, 0, 0 } );
        shared.phases.push_back( { wave, wave + ( number( "away", 0 ) + number( "within", 3000 ) ) * Millisecond + 2 * Second, {}, 0, 0 } );
    }

    const int players = number( "sessions", 1000 ), threads = number( "threads", 8 );
    std::vector<std::thread> running;
    for ( int i = 0; i < threads; i++ )
    {
        running.emplace_back( run, to, players * i / threads, players * ( i + 1 ) / threads - players * i / threads, start, &shared );
    }

    // the backend: each wave's grants a second before it

    for ( size_t wave = 0; wave < shared.waves.size(); wave++ )
    {
        const int64_t when = wave ? shared.wave_at[wave - 1] - Second : start - Second;
        while ( nanoseconds() < when )
        {
            usleep( 1000 );
        }
        const long long expires = (long long) time( nullptr ) + 29;
        for ( int attempt = 0; attempt < Tries; attempt++ )
        {
            for ( int i = 0; i < players; i++ )
            {
                const int grant = grant_of( players, i, int( wave ), attempt );
                printf( "grant %s %s %s %s %lld\n", handle_of( grant, 0 ).c_str(), handle_of( grant, 1 ).c_str(), handle_of( grant, 2 ).c_str(), handle_of( grant, 3 ).c_str(), expires );
            }
        }
        if ( wave )
        {
            const Phase & during = shared.phases[wave * 2 - 1];
            const auto stats_at = [&]( int64_t time )
            {
                fflush( stdout );
                while ( nanoseconds() < time )
                {
                    usleep( 1000 );
                }
                printf( "stats\n" );
                fflush( stdout );
            };
            fprintf( stderr, "wave %zu at %.3f: %d playing\n", wave, double( during.from ) * 1e-9, shared.playing.load() );
            stats_at( during.from - Second / 4 );
            stats_at( during.to );
            fprintf( stderr, "wave %zu, %.1f s later: %d playing\n", wave, double( during.to - during.from ) * 1e-9, shared.playing.load() );
        }
        fflush( stdout );
    }
    for ( std::thread & thread : running )
    {
        thread.join();
    }
    printf( "drain 0\n" );
    fflush( stdout );

    fprintf( stderr, "at the end: %d playing. Sessions the gateway ended: %d. Tries that failed:", shared.playing.load(), shared.ended.load() );
    for ( const auto & [status, number_of] : shared.refused )
    {
        fprintf( stderr, " %s %d,", status == -1 ? "no answer in 5 s" : status == -2 ? "an error"
                                                                                     : std::to_string( status ).c_str(),
                 number_of );
    }
    fprintf( stderr, "%s\n", shared.refused.empty() ? " none" : "" );
    for ( size_t wave = 0; wave < shared.waves.size(); wave++ )
    {
        std::vector<Back> & back = shared.waves[wave];
        int64_t last = 0;
        int twice = 0, proven = 0;
        std::vector<double> took[2], heard[2];
        for ( const Back & b : back )
        {
            last = std::max( last, b.plays );
            twice += b.asked_twice;
            proven += b.proven;
            took[b.slow].push_back( double( b.open - b.begun ) * 1e-6 );
            heard[b.slow].push_back( double( b.plays - b.begun ) * 1e-6 );
        }
        const int64_t zero = wave ? shared.wave_at[wave - 1] : start;
        fprintf( stderr, "%s: %zu came in, the last %.2f s after %s. Tried twice %d, had to prove their address %d\n", wave ? "return" : "join", back.size(), double( last - zero ) * 1e-9, wave ? "the drop" : "the start", twice, proven );
        for ( int slow = 0; slow < 2; slow++ )
        {
            if ( !took[slow].empty() )
            {
                fprintf( stderr, "   %s, ms from first try to session: p50 %.0f p99 %.0f most %.0f; to the first of the game: p50 %.0f p99 %.0f most %.0f\n", slow ? "slow ones" : "others", at( took[slow], 0.5 ), at( took[slow], 0.99 ),
                         at( took[slow], 1 ), at( heard[slow], 0.5 ), at( heard[slow], 0.99 ), at( heard[slow], 1 ) );
            }
        }
    }
    for ( size_t i = 0; i < shared.phases.size(); i++ )
    {
        Phase & p = shared.phases[i];
        if ( p.got )
        {
            fprintf( stderr, "those who stay, %s wave %zu: ms from the game p50 %.1f p99 %.1f p99.9 %.1f most %.1f, lost %llu of %llu\n", i % 2 ? "during" : "before", i / 2 + 1, at( p.late, 0.5 ) * 1e-3, at( p.late, 0.99 ) * 1e-3,
                     at( p.late, 0.999 ) * 1e-3, at( p.late, 1 ) * 1e-3, (unsigned long long) p.lost, (unsigned long long) ( p.lost + p.got ) );
        }
    }
    fflush( stderr );
    _exit( 0 );
}
