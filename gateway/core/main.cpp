/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// rocketnet_gateway_core: the gateway's data path as a program. The Go gateway (gateway/door) starts it, and keeps
// what is not data: HTTPS, the grants, WebSockets, and the machine's certificate.
// It answers on standard output, a line for each thing, and listens on standard input:
//
//   rocketnet_gateway_core --port P --public IP --game IP:PORT --origins A,B [--players N] [--cores N] [--cpus a,b]
//                     [--name NAME, and on file 3 a certificate browsers trust for it, with its key (PEM)]
//                     [--first-answer SECONDS: a connect token's life and the server's wait for its challenge's answer. 40]
//                     [--client-timeout SECONDS: the longest silence the game server takes from a client. 10]
//                     [--bundle-port P] [--pad BYTES] [--spread DATAGRAMS:MICROSECONDS]
//
//   < grant WT MULTI SINGLE HTTP EXPIRES       > granted STATUS                      PUT /grant, checked already
//   < drain SECONDS                            > drained                             no more joins. It then exits
//   < stats                                    > stats {json}
//                                              > pin SHA256                          the certificate to advertise:
//                                                                                    first once it is serving, then
//                                                                                    whenever it changes
//                                              > named NAME                          before the first pin: it answers
//                                                                                    to this name too, without a pin
//                                              > failed REASON                       it exits with 1
//
// The end of standard input is the parent's: it drains at once and exits.

#include "gateway_core.h"
#include "quic_library.h"

#include <arpa/inet.h>
#include <algorithm>
#include <atomic>
#include <errno.h>
#include <memory>
#include <mutex>
#include <openssl/mem.h>
#include <openssl/rand.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

static const int64_t Second = 1000000000;
static const int NamedCertificateFile = 3;
static const int64_t CertificateLife = 12 * 24 * 3600;          // seconds, of 13 days

static int64_t clock_of( clockid_t id )
{
    struct timespec now;
    clock_gettime( id, &now );
    return (int64_t) now.tv_sec * Second + now.tv_nsec;
}

// a line is one write, so lines from different threads never mix

static void say( const char * format, ... )
{
    char line[16384];
    va_list arguments;
    va_start( arguments, format );
    const int bytes = vsnprintf( line, sizeof( line ) - 1, format, arguments );
    va_end( arguments );
    const int length = bytes < (int) sizeof( line ) - 1 ? bytes : (int) sizeof( line ) - 2;
    line[length] = '\n';
    (void) !write( STDOUT_FILENO, line, (size_t) length + 1 );
}

[[noreturn]] static void fail( const char * reason )
{
    say( "failed %s", reason );
    _exit( 1 );
}

struct Options
{
    int port = 0;
    int players = 1000;
    int cores = 1;
    int bundles = 0;                        // the port both ends use for many players' packets in one datagram (server_bundle.h). 0: none
    PacketIoAddress local = {};
    PacketIoAddress game = {};
    std::string origins;
    std::string name;
    int first_answer = 40, client_timeout = 10;     // seconds
    int pad = QuicConfig().max_pad;         // the most a packet is padded, to leave in one train with others

    // A player's burst of forty packets leaves over 8 ms. In one piece it never fits a router with 30 ms of queue on an
    // 8 Mbit/s line. Smaller steps cost more sends and help no more. 0 datagrams: all at once

    int spread = 16, round = 4000;          // datagrams, and microseconds between rounds
    std::vector<int> cpus;
};

static bool address_from( const std::string & ip, int port, PacketIoAddress * address )
{
    address->ipv4.sin_family = AF_INET;
    address->ipv4.sin_port = htons( (uint16_t) port );
    return inet_pton( AF_INET, ip.c_str(), &address->ipv4.sin_addr ) == 1;
}

static bool read_options( int count, char ** arguments, Options * options )
{
    std::string public_ip;
    for ( int i = 1; i < count; i += 2 )
    {
        if ( i + 1 == count )
        {
            return false;
        }
        const std::string name = arguments[i], value = arguments[i + 1];
        if ( name == "--port" )
        {
            options->port = atoi( value.c_str() );
        }
        else if ( name == "--public" )
        {
            public_ip = value;
        }
        else if ( name == "--game" )
        {
            const size_t colon = value.find( ':' );
            if ( colon == std::string::npos || !address_from( value.substr( 0, colon ), atoi( value.c_str() + colon + 1 ), &options->game ) )
            {
                return false;
            }
        }
        else if ( name == "--origins" )
        {
            options->origins = value;
        }
        else if ( name == "--name" )
        {
            options->name = value;
        }
        else if ( name == "--players" )
        {
            options->players = atoi( value.c_str() );
        }
        else if ( name == "--cores" )
        {
            options->cores = atoi( value.c_str() );
        }
        else if ( name == "--bundle-port" )
        {
            options->bundles = atoi( value.c_str() );
        }
        else if ( name == "--first-answer" )
        {
            options->first_answer = atoi( value.c_str() );
        }
        else if ( name == "--client-timeout" )
        {
            options->client_timeout = atoi( value.c_str() );
        }
        else if ( name == "--pad" )
        {
            options->pad = atoi( value.c_str() );
        }
        else if ( name == "--spread" )
        {
            if ( sscanf( value.c_str(), "%d:%d", &options->spread, &options->round ) != 2 )
            {
                return false;
            }
        }
        else if ( name == "--cpus" )
        {
            for ( const char * at = value.c_str(); *at; at += strcspn( at, "," ), at += *at == ',' )
            {
                options->cpus.push_back( atoi( at ) );
            }
        }
        else
        {
            return false;
        }
    }
    return options->port > 0 && options->port < 65536 && options->game.ipv4.sin_port && !options->origins.empty() && options->players > 0 && options->cores > 0 && options->first_answer > 0 && options->client_timeout > 0 && options->bundles >= 0 && options->bundles < 65536 &&
           ( options->cpus.empty() || (int) options->cpus.size() == options->cores ) && address_from( public_ip, options->port, &options->local );
}

struct Shared                               // between the main thread and the cores
{
    std::mutex mutex;
    std::shared_ptr<QuicCertificate> certificate;               // behind the mutex
    std::shared_ptr<const QuicCertificate> named;               // before the cores start, and may be none
    std::atomic<int> certificateNumber = 0;
    std::atomic<int> certificatesTaken = 0;                     // by cores, of the newest
    std::atomic<int64_t> drainDeadline = 0;                     // on the steady clock. 0: play on
    std::atomic<int> entered = 0, drained = 0;
};

struct Core
{
    std::atomic<GatewayCore *> core = nullptr;
    std::atomic<QuicServer *> quic = nullptr;
    std::atomic<int64_t> cpu = 0;           // the thread's, nanoseconds
    std::atomic<int64_t> longest = 0;       // turn since somebody last asked, and the most cpu one took. A turn may wait 10 ms:
    std::atomic<int64_t> longestCpu = 0;    // much longer without the cpu to show for it means that the thread was not let run
};

static void run_core( const Options & options, const PacketIoConfig & io_config, PacketIo * io, Admission * admission, const uint8_t * secret, Shared * shared, Core * self, int index )
{
    char error[QUIC_ERROR_BYTES];
    PacketIoCore * packets = packet_io_core( io, index );
    if ( !packet_io_enter( packets, error ) )
    {
        fail( error );
    }

    GatewayConfig config;
    config.players = options.players;
    config.sockets = io_config.game_sockets;
    config.spread = std::clamp( options.spread, 0, PACKET_IO_MAX_TRAIN_PACKETS );
    config.round = std::clamp( options.round, 100, 20000 ) * INT64_C( 1000 );
    config.first_answer = options.first_answer * Second;
    config.socket_rest = std::max<int64_t>( ( options.client_timeout + 2 ) * Second, GATEWAY_LEAST_REST );
    config.hellos = 512;                    // a page may look at this way for a second before it joins, and everybody may come at once
    if ( io_config.server_bundle_port )
    {
        do
        {
            RAND_bytes( (uint8_t *) &config.bundles, sizeof( config.bundles ) );
        } while ( config.bundles == 0 );
    }
#if defined( GATEWAY_LAB )
    config.players_per_address = 2 * config.players;                               // a load test's players share one, and come back before
    config.hellos_per_address = config.players;                                     // anybody knows that they were gone
#endif // #if defined( GATEWAY_LAB )
    GatewayCore core( config, packets, admission, []()
                      { return GatewayTime{ clock_of( CLOCK_MONOTONIC ), clock_of( CLOCK_REALTIME ) }; } );

    QuicConfig quic_config;
    quic_config.core = index;
    quic_config.cores = options.cores;
    quic_config.max_connections = config.players + config.hellos;
    quic_config.max_handshakes = config.hellos;
    quic_config.retry_handshakes = config.hellos / 4;
    quic_config.max_pad = options.pad;
    memcpy( quic_config.secret, secret, sizeof( quic_config.secret ) );
    std::shared_ptr<QuicCertificate> certificate;
    {
        const std::lock_guard<std::mutex> lock( shared->mutex );
        certificate = shared->certificate;
    }
    int certificate_number = 1;
    const std::unique_ptr<QuicLibrary> quic( QuicLibrary::Create( quic_config, certificate.get(), options.origins.c_str(), packets, &core, error, []( void *, const char * line )
                                                                  { say( "log %s", line ); } ) );
    if ( !quic )
    {
        fail( error );
    }
    if ( shared->named && !quic_server_set_named_certificate( quic->Server(), shared->named.get(), error ) )
    {
        fail( error );
    }
    core.SetQuic( quic.get() );
    self->quic = quic->Server();
    self->core = &core;
    shared->entered++;
    while ( shared->entered < options.cores )               // until then the others take their memory, which holds up all of the process
    {
        usleep( 1000 );
    }

    bool draining = false;
    int64_t turn = clock_of( CLOCK_MONOTONIC );
    int64_t cpu = clock_of( CLOCK_THREAD_CPUTIME_ID );
    while ( !core.Drained() )
    {
        if ( !core.Update( Second / 100 ) )
        {
            snprintf( error, sizeof( error ), "core %d: the kernel failed it: %s", index, strerror( packet_io_failure( packets ) ) );
            fail( error );
        }
        const int64_t turn_end = clock_of( CLOCK_MONOTONIC );
        const int64_t cpu_end = clock_of( CLOCK_THREAD_CPUTIME_ID );
#if defined( GATEWAY_LAB )
        if ( turn_end - turn > Second / 40 )
        {
            say( "long core %d ended %.3f took %.1f ms, %.1f of cpu", index, (double) turn_end * 1e-9, (double) ( turn_end - turn ) * 1e-6, (double) ( cpu_end - cpu ) * 1e-6 );
        }
#endif // #if defined( GATEWAY_LAB )
        self->longest = std::max( self->longest.load(), turn_end - turn );
        self->longestCpu = std::max( self->longestCpu.load(), cpu_end - cpu );
        self->cpu = cpu = cpu_end;
        turn = turn_end;

        if ( shared->certificateNumber.load( std::memory_order_acquire ) != certificate_number )
        {
            const std::lock_guard<std::mutex> lock( shared->mutex );
            certificate_number = shared->certificateNumber;
            certificate = shared->certificate;
            if ( !quic_server_set_certificate( quic->Server(), certificate.get(), error ) )
            {
                fail( error );
            }
            shared->certificatesTaken++;
        }
        const int64_t deadline = shared->drainDeadline.load( std::memory_order_relaxed );
        if ( deadline && !draining )
        {
            draining = true;
            core.Drain( deadline );
            quic_server_drain( quic->Server() );
        }
    }

    // the last goodbyes. Browsers let go at once when they are told, and nobody is waited for longer than a second

    int64_t until = clock_of( CLOCK_MONOTONIC ) + 5 * Second / 4;
    while ( clock_of( CLOCK_MONOTONIC ) < until && core.Update( Second / 100 ) )
    {
        if ( !quic_server_connections( quic->Server() ) )
        {
            until = std::min( until, clock_of( CLOCK_MONOTONIC ) + Second / 20 );
        }
    }
    packet_io_stop( packets );
    packet_io_leave( packets );
    {
        const std::lock_guard<std::mutex> lock( shared->mutex );                // nobody is reading their counters
        self->core = nullptr;
        self->quic = nullptr;
    }
    shared->drained++;
}

static void add( std::string * json, const char * group, const char * name, uint64_t value )
{
    if ( !value )
    {
        return;
    }
    char text[128];
    snprintf( text, sizeof( text ), "%s\"%s%s\":%llu", json->back() == '{' ? "" : ",", group, name, (unsigned long long) value );
    *json += text;
}

// Everything that is not zero, over all cores. Counts only grow, but for hello_now, playing_now and send_queued, and the longest turn is since the last question

static std::string stats( const PacketIo * io, const std::vector<std::unique_ptr<Core>> & cores, Shared * shared, int64_t started )
{
    const std::lock_guard<std::mutex> lock( shared->mutex );
    std::string json = "{";
    uint64_t cpu = 0, longest = 0, longest_cpu = 0;
    for ( const std::unique_ptr<Core> & core : cores )
    {
        cpu += (uint64_t) core->cpu;
        longest = std::max( longest, (uint64_t) core->longest.exchange( 0 ) );
        longest_cpu = std::max( longest_cpu, (uint64_t) core->longestCpu.exchange( 0 ) );
    }
    add( &json, "", "cores", cores.size() );
    add( &json, "", "uptime_ms", (uint64_t) ( clock_of( CLOCK_MONOTONIC ) - started ) / 1000000 );
    add( &json, "", "cpu_ms", cpu / 1000000 );
    add( &json, "", "longest_turn_us", longest / 1000 );
    add( &json, "", "longest_turn_cpu_us", longest_cpu / 1000 );
    for ( int i = 0; i < (int) GatewayCounter::Count; i++ )
    {
        uint64_t sum = 0;
        for ( const std::unique_ptr<Core> & core : cores )
        {
            if ( const GatewayCore * c = core->core )
            {
                sum += c->Counter( (GatewayCounter) i );
            }
        }
        add( &json, "", gateway_counter_name( (GatewayCounter) i ), sum );
    }
    for ( int i = 0; i < QuicCounter_Count; i++ )
    {
        uint64_t sum = 0;
        for ( const std::unique_ptr<Core> & core : cores )
        {
            if ( const QuicServer * q = core->quic )
            {
                sum += quic_server_counter( q, (QuicCounter) i );
            }
        }
        add( &json, "quic_", quic_server_counter_name( (QuicCounter) i ), sum );
    }
    for ( int channel = 0; channel < PacketIoChannelName_Count; channel++ )
    {
        for ( int i = 0; i < PacketIoCounter_Count; i++ )
        {
            uint64_t sum = 0;
            for ( int c = 0; c < (int) cores.size(); c++ )
            {
                sum += packet_io_counter( packet_io_core( const_cast<PacketIo *>( io ), c ), (PacketIoChannelName) channel, (PacketIoCounter) i );
            }
            add( &json, channel == PacketIoChannelName_Public ? "public_" : "game_", packet_io_counter_name( (PacketIoCounter) i ), sum );
        }
    }
    return json + "}";
}

// a new certificate. The cores take it at their next update, and only then is it advertised

static std::string make_certificate( const Options & options, Shared * shared )
{
    char error[QUIC_ERROR_BYTES];
    QuicCertificate * certificate = quic_certificate_create( options.local, (int64_t) time( nullptr ), error );
    if ( !certificate )
    {
        fail( error );
    }
    uint8_t sha256[32];
    quic_certificate_sha256( certificate, sha256 );
    std::string pin;
    for ( const uint8_t byte : sha256 )
    {
        char text[3];
        snprintf( text, sizeof( text ), "%02x", byte );
        pin += text;
    }
    const std::lock_guard<std::mutex> lock( shared->mutex );
    shared->certificate.reset( certificate, quic_certificate_destroy );
    shared->certificatesTaken = 0;
    shared->certificateNumber++;
    return pin;
}

// without it everybody still comes by the address, so a bad one is said and not fatal

static void read_named_certificate( const Options & options, Shared * shared )
{
    char error[QUIC_ERROR_BYTES], bytes[4096];
    std::string pem;
    for ( ssize_t got; pem.size() < 65536 && ( got = read( NamedCertificateFile, bytes, sizeof( bytes ) ) ) > 0; )
    {
        pem.append( bytes, (size_t) got );
    }
    close( NamedCertificateFile );
    shared->named.reset( quic_certificate_load( options.name.c_str(), pem.data(), (int) pem.size(), error ), quic_certificate_destroy );
    OPENSSL_cleanse( pem.data(), pem.size() );
    OPENSSL_cleanse( bytes, sizeof( bytes ) );
    if ( shared->named )
    {
        say( "named %s", options.name.c_str() );
    }
    else
    {
        say( "log the named certificate is not used: %s", error );
    }
}

static void grant( Admission * admission, const char * line )
{
    char text[4][40];
    long long expires = 0;
    TransportHandle handles[4];
    int status = 400;
    bool good = sscanf( line, "grant %39s %39s %39s %39s %lld", text[0], text[1], text[2], text[3], &expires ) == 5;
    for ( int i = 0; good && i < 4; i++ )
    {
        good = transport_handle_read( text[i], strlen( text[i] ), &handles[i] );
    }
    if ( good )
    {
        status = admission->Install( { handles[0], handles[1], handles[2], handles[3] }, ADMISSION_WS_LANES, clock_of( CLOCK_REALTIME ), expires * Second );
    }
    say( "granted %d", status );
}

#ifndef GATEWAY_BUILD_COMMIT
#define GATEWAY_BUILD_COMMIT ""
#endif // #ifndef GATEWAY_BUILD_COMMIT

int main( int count, char ** arguments )
{
    if ( count == 2 && strcmp( arguments[1], "--version" ) == 0 )
    {
        say( "commit %s", GATEWAY_BUILD_COMMIT );
        return 0;
    }
    signal( SIGPIPE, SIG_IGN );
#if defined( GATEWAY_LAB )
    fprintf( stderr, "rocketnet_gateway_core: a lab build, without the limits by address\n" );
#endif // #if defined( GATEWAY_LAB )
    signal( SIGINT, SIG_IGN );                  // the parent's to act on
    signal( SIGTERM, SIG_IGN );
    Options options;
    if ( !read_options( count, arguments, &options ) )
    {
        fail( "the command line makes no sense" );
    }
    const int64_t started = clock_of( CLOCK_MONOTONIC );

    char error[QUIC_ERROR_BYTES];
    PacketIoConfig io_config;
    address_from( "0.0.0.0", options.port, &io_config.address );
    io_config.cores = options.cores;
    io_config.cpus = options.cpus.empty() ? nullptr : options.cpus.data();
    io_config.players = options.players;
    // a burst of forty packets is five trains, at most seven. At most ten when padded within 64 bytes, and
    // without padding one for nearly every packet
    io_config.player_tick_trains = options.pad >= 200 ? 8 : options.pad >= 64 ? 11
                                                                              : 60;
    io_config.spare_trains = 256;
    io_config.game = options.game;
    io_config.game_sockets = options.players * 3;           // they rest between players (gateway_core.h)
    io_config.server_bundle_port = options.bundles;
    PacketIo * io = packet_io_create( io_config, error );
    if ( !io )
    {
        fail( error );
    }

    Admission admission( options.players, "" );
    uint8_t secret[32];
    RAND_bytes( secret, sizeof( secret ) );
    Shared shared;
    std::string pin = make_certificate( options, &shared );
    if ( !options.name.empty() )
    {
        read_named_certificate( options, &shared );
    }
    int64_t renew = started + CertificateLife * Second;
    bool advertised = false;

    std::vector<std::unique_ptr<Core>> cores;
    std::vector<std::thread> threads;
    for ( int i = 0; i < options.cores; i++ )
    {
        cores.push_back( std::make_unique<Core>() );
    }
    for ( int i = 0; i < options.cores; i++ )
    {
        threads.emplace_back( run_core, std::cref( options ), std::cref( io_config ), io, &admission, secret, &shared, cores[(size_t) i].get(), i );
    }

    std::string input;
    bool listening = true;
    while ( shared.drained < options.cores )
    {
        const int64_t now = clock_of( CLOCK_MONOTONIC );
        if ( !advertised && shared.entered == options.cores && ( shared.certificateNumber == 1 || shared.certificatesTaken == options.cores ) )
        {
            advertised = true;
            say( "pin %s", pin.c_str() );
        }
        if ( now >= renew )
        {
            renew = now + CertificateLife * Second;
            pin = make_certificate( options, &shared );
            advertised = false;
        }

        struct pollfd ready = { STDIN_FILENO, POLLIN, 0 };
        if ( !listening )
        {
            usleep( 20000 );
        }
        else if ( poll( &ready, 1, advertised ? 200 : 5 ) > 0 )
        {
            char bytes[4096];
            const ssize_t got = read( STDIN_FILENO, bytes, sizeof( bytes ) );
            if ( got <= 0 )
            {
                listening = false;
                shared.drainDeadline = now + 1;
                continue;
            }
            input.append( bytes, (size_t) got );
            for ( size_t end; ( end = input.find( '\n' ) ) != std::string::npos; input.erase( 0, end + 1 ) )
            {
                const std::string line = input.substr( 0, end );
                if ( line.rfind( "grant ", 0 ) == 0 )
                {
                    grant( &admission, line.c_str() );
                }
                else if ( line.rfind( "drain ", 0 ) == 0 )
                {
                    shared.drainDeadline = now + 1 + atoll( line.c_str() + 6 ) * Second;
                }
                else if ( line == "stats" )
                {
                    say( "stats %s", stats( io, cores, &shared, started ).c_str() );
                }
                else if ( line == "renew" )     // tests: as when the certificate grows old
                {
                    renew = now;
                }
            }
            if ( input.size() > sizeof( bytes ) )
            {
                fail( "a line from the parent has no end" );
            }
        }
    }
    for ( std::thread & thread : threads )
    {
        thread.join();
    }
    packet_io_destroy( io );
    say( "drained" );
    return 0;
}
