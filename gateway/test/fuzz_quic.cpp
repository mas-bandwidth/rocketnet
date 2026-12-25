/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// A hostile client against one whole core: QuicServer, WebTransport, QuicLibrary and GatewayCore over the stand-in
// kernel, no socket and no clock. An input is a list of steps. The client has real keys, so what it makes up comes in
// behind the seal: frames, streams, HTTP/3, capsules, datagrams, transport parameters, TLS hellos. Beside it one honest
// player plays, and after every input he must still be heard and still hear.
//
//   quic_fuzz_test [inputs...]     the seeds below and the kept inputs (test/fuzz_quic), in any build
//   quic_fuzz                      libFuzzer's, with GATEWAY_FUZZ: gateway/test/fuzz.sh. --seeds <directory> writes the seeds

#include "fake_kernel.h"
#include "fuzz_seal.h"
#include "server_bundle.h"
#include "gateway_core.h"
#include "quic_library.h"
#include "quic_test_client.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <stdio.h>

#define FUZZ_CHECK( condition )                                                                 \
    do                                                                                          \
    {                                                                                           \
        if ( !( condition ) )                                                                   \
        {                                                                                       \
            fprintf( stderr, "FUZZ_CHECK %s:%d: %s\n", __FILE__, __LINE__, #condition );        \
            abort();                                                                            \
        }                                                                                       \
    } while ( 0 )

static const int64_t Second = 1000000000, Millisecond = 1000000;
static const uint32_t HonestAddress = 0x0A000001, HostileAddress = 0x0A000002;
static const std::string HonestHandle = "00000000000000770000000000000004", HostileHandle = "00000000000000770000000000000008";
static const uint32_t OurRun = 77, GameRun = 5;
static const size_t PacketRoom = 1150;      // for one packet's frames
static GatewayTime now_is;

// The input, from its front. Behind its end everything is zero

struct Input
{
    const uint8_t * at;
    size_t left;

    uint8_t Byte()
    {
        if ( !left )
        {
            return 0;
        }
        left--;
        return *at++;
    }
    uint64_t Number( int bytes )
    {
        uint64_t value = 0;
        for ( int i = 0; i < bytes; i++ )
        {
            value |= uint64_t( Byte() ) << ( 8 * i );
        }
        return value;
    }
    // near what matters, or at an end of what QUIC can write
    uint64_t Extreme( uint64_t near )
    {
        const uint64_t largest = ( UINT64_C( 1 ) << 62 ) - 1;
        const uint8_t kind = Byte();
        uint64_t value = 0;
        switch ( kind & 7 )
        {
            case 0:  value = near; break;
            case 1:  value = near + ( kind >> 3 ); break;
            case 2:  value = near - ( kind >> 3 ); break;
            case 3:  value = near + Number( 2 ); break;
            case 4:  value = kind >> 3; break;
            case 5:  value = largest - ( kind >> 3 ); break;
            case 6:  value = Number( 2 ); break;
            default: value = Number( 8 ); break;
        }
        return value & largest;
    }
    // a length byte and so many. 255: a long row of one letter instead
    std::string Text()
    {
        const size_t length = Byte();
        if ( length == 255 )
        {
            const size_t many = Number( 2 ) % 20000;
            return std::string( many, char( Byte() ) );
        }
        const size_t taken = std::min( length, left );
        std::string text( reinterpret_cast<const char *>( at ), taken );
        at += taken;
        left -= taken;
        return text;
    }
};

static void put_number( std::string * out, uint64_t value, int least = 0 )
{
    const int log = std::max( least, value < 64 ? 0 : value < 16384      ? 1
                                                  : value < ( 1u << 30 ) ? 2
                                                                         : 3 );
    for ( int i = ( 1 << log ) - 1; i >= 0; i-- )
    {
        out->push_back( char( uint8_t( value >> ( 8 * i ) ) | ( i == ( 1 << log ) - 1 ? log << 6 : 0 ) ) );
    }
}

// The client's transport parameters: ngtcp2's own, and the input's in their place or behind them

static std::string more_parameters, replaced_parameters;

extern "C" int __real_ngtcp2_crypto_set_local_transport_params( void * tls, const uint8_t * data, size_t bytes );
extern "C" int __wrap_ngtcp2_crypto_set_local_transport_params( void * tls, const uint8_t * data, size_t bytes );

extern "C" int __wrap_ngtcp2_crypto_set_local_transport_params( void * tls, const uint8_t * data, size_t bytes )
{
    if ( SSL_is_server( static_cast<SSL *>( tls ) ) || ( more_parameters.empty() && replaced_parameters.empty() ) )
    {
        return __real_ngtcp2_crypto_set_local_transport_params( tls, data, bytes );
    }
    std::string all;
    for ( size_t at = 0; at < bytes; )      // each an id, a length and so many bytes. Ours have one byte ids and lengths, or ids of more
    {
        const size_t start = at;
        const auto number = [&]()
        {
            const size_t size = size_t( 1 ) << ( data[at] >> 6 );
            uint64_t value = data[at] & 63;
            for ( size_t i = 1; i < size; i++ )
            {
                value = value << 8 | data[at + i];
            }
            at += size;
            return value;
        };
        const uint64_t id = number();
        at += number();
        if ( id >= 64 || replaced_parameters.find( char( id ) ) == std::string::npos )
        {
            all.append( reinterpret_cast<const char *>( data + start ), at - start );
        }
    }
    all += more_parameters;
    return __real_ngtcp2_crypto_set_local_transport_params( tls, reinterpret_cast<const uint8_t *>( all.data() ), all.size() );
}

#if defined( GATEWAY_FUZZ )

int fuzz_heap_pieces();

// The same input does the same again: ids, tokens and most keys

static uint64_t random_state;

extern "C" int __wrap_RAND_bytes( uint8_t * out, size_t bytes );
extern "C" int __wrap_RAND_bytes( uint8_t * out, size_t bytes )
{
    for ( size_t i = 0; i < bytes; i++ )
    {
        random_state = random_state * UINT64_C( 6364136223846793005 ) + 1442695040888963407u;
        out[i] = uint8_t( random_state >> 56 );
    }
    return 1;
}

#endif // #if defined( GATEWAY_FUZZ )

static GatewayConfig gateway_config()
{
    GatewayConfig config;
    config.players = 2;
    config.hellos = 2;
    config.sockets = 6;
    config.bundles = OurRun;
    return config;
}

static PacketIoConfig io_config( const GatewayConfig & config )
{
    PacketIoConfig io;
    io.public_sockets = 1;
    io.receive_buffers = 64;
    io.players = config.players;
    io.spare_trains = 16;
    io.game.ipv4.sin_family = AF_INET;
    io.game_sockets = config.sockets;
    io.game_receive_buffers = 64;
    io.server_bundle_port = 47999;
    return io;
}

static const QuicCertificate * certificate()
{
    static QuicCertificate * made = []()
    {
        char error[QUIC_ERROR_BYTES];
        PacketIoAddress local = {};
        local.ipv4.sin_family = AF_INET;
        return quic_certificate_create( local, 1700000000, error );
    }();
    return made;
}

struct World
{
    GatewayConfig config = gateway_config();
    FakeKernel kernel;
    Admission admission;
    GatewayCore core;
    std::unique_ptr<QuicLibrary> quic;
    QuicTestClient honest, hostile;
    int honestSocket = -1, hostileSocket = -1;
    uint32_t honestSaid = 0, honestLastHeard = 0, gameSaid = 0, gameLastHeard = 0;
    size_t hostileSent = 0, hostileGot = 0;
    std::vector<int> forHostile = { 1000 }; // the sizes of the game's packets to him at each trip
    bool deaf = false;                      // the hostile client's own half of QUIC hears nothing

    World( bool proves, bool waits, bool named ) : kernel( io_config( config ) ), admission( 10, "" ), core( config, kernel.core, &admission, []()
                                                                                                             { return now_is; } ),
                                                   honest( HonestAddress, 1000, now_is.steady ), hostile( HostileAddress, 2000, now_is.steady, 1452, nullptr, named ? 8 : 0 )
    {
        char error[QUIC_ERROR_BYTES];
        QuicConfig with;
        with.max_connections = config.players + config.hellos;
        with.max_handshakes = config.hellos;
        if ( proves )
        {
            with.retry_handshakes = 0;      // everybody proves his address first
        }
        if ( waits )
        {
            with.handshakes_per_second = 5; // and stands in line
        }
        quic.reset( QuicLibrary::Create( with, certificate(), "https://play.test", kernel.core, &core, error, []( void *, const char * line )
                                         { FUZZ_CHECK( strlen( line ) < 1024 ); } ) );
        FUZZ_CHECK( quic );
        core.SetQuic( quic.get() );
        FUZZ_CHECK( admission.Install( { { 0x77, 4 }, { 0x77, 5 }, { 0x77, 6 }, { 0x77, 7 } }, 64, now_is.wall, now_is.wall + 3600 * Second ) == 204 );
        FUZZ_CHECK( admission.Install( { { 0x77, 8 }, { 0x77, 9 }, { 0x77, 10 }, { 0x77, 11 } }, 64, now_is.wall, now_is.wall + 3600 * Second ) == 204 );
        honest.path = "/game?group=" + HonestHandle;
        honest.datagram = [this]( const uint8_t * data, size_t bytes )
        {
            // the game's words to him, whole, and nothing else

            uint32_t number;
            FUZZ_CHECK( bytes == 1000 );
            memcpy( &number, data + 1, sizeof( number ) );
            FUZZ_CHECK( number > gameLastHeard && number <= gameSaid && data[999] == uint8_t( number ) );
            gameLastHeard = number;
        };
        for ( int i = 0; i < 100 && honestSocket < 0; i++ )
        {
            Trip( Hears::Nobody );
        }
        FUZZ_CHECK( honest.status == 200 && honestSocket >= 0 );
    }

    ~World()
    {
        quic.reset();
#if defined( GATEWAY_FUZZ )
        FUZZ_CHECK( fuzz_heap_pieces() == 0 );
#endif // #if defined( GATEWAY_FUZZ )
    }

    void Throw( const uint8_t * data, size_t bytes, const QuicTestClient & from )
    {
        FakeRun run;
        run.payload.assign( data, data + bytes );
        run.address = ntohl( from.from.sin_addr.s_addr );
        run.port = ntohs( from.from.sin_port );
        kernel.network.push_back( run );
    }

    void FromHostile( const uint8_t * data, size_t bytes )
    {
        hostileSent += bytes;
        Throw( data, bytes, hostile );
    }

    // what the hostile client's own half of QUIC has to say

    void HostileWrites( const std::string * payload = nullptr )
    {
        hostile.now = now_is.steady;
        hostile.write( [this]( const uint8_t * data, size_t bytes )
                       { FromHostile( data, bytes ); }, payload );
    }

    void ToGame( const FakeSend & one )
    {
        ServerBundleHello hello;
        if ( server_bundle_read_hello( one.bytes.data(), int( one.bytes.size() ), &hello ) )
        {
            return;
        }
        // every record whole, and for a socket that somebody has. The honest player's are his own

        const auto packet = [this]( int socket, const uint8_t * data, int bytes )
        {
            FUZZ_CHECK( socket >= 0 && socket < config.sockets && bytes >= 0 && bytes <= GATEWAY_MAX_DATAGRAM_BYTES );
            if ( honestSocket < 0 && bytes )
            {
                honestSocket = socket;
            }
            if ( socket != honestSocket )
            {
                hostileSocket = socket;
                return;
            }
            uint32_t number;
            FUZZ_CHECK( bytes == 40 );
            memcpy( &number, data, sizeof( number ) );
            FUZZ_CHECK( number > honestLastHeard && number <= honestSaid && data[39] == uint8_t( number ) );
            honestLastHeard = number;
        };
        if ( one.file < config.sockets + 1 )
        {
            const int segment = one.segment_bytes ? one.segment_bytes : int( one.bytes.size() );
            for ( int at = 0; at < int( one.bytes.size() ); at += segment )
            {
                packet( one.file - 1, one.bytes.data() + at, std::min( segment, int( one.bytes.size() ) - at ) );
            }
            return;
        }
        int at = 0, socket, bytes;
        const uint8_t * data;
        while ( server_bundle_read( one.bytes.data(), int( one.bytes.size() ), &at, &socket, &data, &bytes ) )
        {
            packet( socket, data, bytes );
        }
        FUZZ_CHECK( at == int( one.bytes.size() ) );
    }

    enum class Hears
    {
        Nobody,
        Hostile
    };

    // The honest player says something, the core turns, and everybody hears what it sent. Ten milliseconds, or more

    void Trip( Hears hostiles, int64_t takes = 10 * Millisecond )
    {
        std::string input( 40, 0 );
        const uint32_t number = honestSaid + 1;
        memcpy( input.data(), &number, sizeof( number ) );
        input[39] = char( number );
        honest.now = now_is.steady;
        if ( honest.status == 200 )
        {
            honestSaid++;
        }
        honest.write( [this]( const uint8_t * data, size_t bytes )
                      { Throw( data, bytes, honest ); }, honest.status == 200 ? &input : nullptr );
        GameSpeaks();
        for ( int i = 0; i < 3 || !kernel.network.empty(); i++ )
        {
            FUZZ_CHECK( core.Update( 0 ) );
            FUZZ_CHECK( i < 100 );
        }
        hostile.now = now_is.steady;
        std::vector<FakeSend> sent;
        sent.swap( kernel.sent );
        for ( const FakeSend & one : sent )
        {
            if ( one.channel == PacketIoChannelName_Game )
            {
                ToGame( one );
                continue;
            }
            const size_t segment = one.segment_bytes ? size_t( one.segment_bytes ) : one.bytes.size();
            FUZZ_CHECK( segment && one.bytes.size() <= segment * PACKET_IO_MAX_TRAIN_PACKETS );
            const bool his = one.to.ipv4.sin_addr.s_addr == honest.from.sin_addr.s_addr;
            FUZZ_CHECK( his || one.to.ipv4.sin_addr.s_addr == hostile.from.sin_addr.s_addr );
            hostileGot += his ? 0 : one.bytes.size();
            // nothing reaches him where he was before he moved, or the server would see that he is still there
            const bool reaches = hostiles == Hears::Hostile && !deaf && one.to.ipv4.sin_port == hostile.from.sin_port;
            for ( size_t at = 0; at < one.bytes.size(); at += segment )
            {
                if ( his )
                {
                    honest.receive( one.bytes.data() + at, std::min( segment, one.bytes.size() - at ) );
                }
                else if ( reaches )
                {
                    hostile.receive( one.bytes.data() + at, std::min( segment, one.bytes.size() - at ) );
                }
            }
        }
        now_is.steady += takes;
        now_is.wall += takes;
    }

    // one packet to each player, and that it reads bundles

    void GameSpeaks()
    {
        FakeRun hello;
        hello.socket = config.sockets;
        hello.payload.resize( SERVER_BUNDLE_RECORD_BYTES + SERVER_BUNDLE_HELLO_BYTES );
        ServerBundleHello says;
        says.run = GameRun;
        says.heard = OurRun;
        server_bundle_write_hello( hello.payload.data(), says );
        kernel.game.push_back( hello );
        if ( honestSocket < 0 )
        {
            return;
        }
        gameSaid++;
        FakeRun run;
        run.payload.assign( 1000, uint8_t( gameSaid ) );
        run.payload[0] = 5;                 // a payload's type: he is in the game
        memcpy( run.payload.data() + 1, &gameSaid, sizeof( gameSaid ) );
        run.socket = honestSocket;
        kernel.game.push_back( run );
        if ( hostileSocket >= 0 )
        {
            run.socket = hostileSocket;
            for ( const int size : forHostile )
            {
                run.payload.assign( size_t( size ), 3 );
                if ( size & 1 )
                {
                    run.payload[0] = 5;     // else it is what the game says to a stranger
                }
                kernel.game.push_back( run );
            }
        }
    }

    // whatever has happened: the honest player says something and it comes, and so does the answer

    void HonestPlaysOn()
    {
        const uint32_t said = honestSaid, spoke = gameSaid;
        for ( int i = 0; i < 20 && ( honestLastHeard <= said || gameLastHeard <= spoke ); i++ )
        {
            Trip( Hears::Hostile );
        }
        FUZZ_CHECK( !honest.error && honestLastHeard > said && gameLastHeard > spoke );
        FUZZ_CHECK( core.Counter( GatewayCounter::Playing ) >= 1 && core.Counter( GatewayCounter::BundleLost ) == 0 );
    }
};

// The steps of an input

struct Hostile
{
    World * world;
    Input * in;
    int level = FuzzLevel_Game;
    std::string frames, last;               // the packet being filled, and the last that left
    std::map<int64_t, uint64_t> said;       // on each stream
    std::string hello;                      // his own TLS hello, whole
    int packets = 0;

    void Leave( uint64_t skip = 0, int key = 0, const std::string & token = "" )
    {
        if ( frames.empty() )
        {
            return;
        }
        // a first packet is as long as QUIC wants it
        if ( level == FuzzLevel_Initial && frames.size() < 1180 )
        {
            frames.resize( 1180, 0 );
        }
        uint8_t packet[1500];
        const size_t bytes = fuzz_seal( world->hostile.conn, level, skip, key, reinterpret_cast<const uint8_t *>( token.data() ), std::min<size_t>( token.size(), 200 ),
                                        reinterpret_cast<const uint8_t *>( frames.data() ), frames.size(), packet, sizeof( packet ) );
        last = frames;
        frames.clear();
        if ( bytes && packets++ < 400 )
        {
            world->FromHostile( packet, bytes );
        }
    }

    void Frame( const std::string & frame )
    {
        if ( frames.size() + frame.size() > PacketRoom )
        {
            Leave();
        }
        frames += frame.substr( 0, PacketRoom );
    }

    // in as many packets as it needs, each a frame of the stream

    void Say( int64_t stream, const std::string & text, bool end, int64_t shift = 0 )
    {
        if ( !said.count( stream ) )
        {
            said[stream] = fuzz_stream_sent( world->hostile.conn, stream );
        }
        uint64_t & at = said[stream];
        size_t done = 0;
        do
        {
            const size_t part = std::min<size_t>( text.size() - done, 1000 );
            const bool fin = end && done + part == text.size();
            std::string frame( 1, char( 0x0E | ( fin ? 1 : 0 ) ) );
            put_number( &frame, uint64_t( stream ) );
            put_number( &frame, ( at + uint64_t( shift ) ) & ( ( UINT64_C( 1 ) << 62 ) - 1 ) );
            put_number( &frame, part );
            Frame( frame + text.substr( done, part ) );
            done += part;
            at += part;
        } while ( done < text.size() );
    }

    int64_t Stream()
    {
        static const int64_t usual[] = { 0, 2, 6, 10, 4, 14, 18, 1, 3, 7, 11, 8, 12, 16 };
        const uint8_t which = in->Byte();
        return which < 14 ? usual[which] : int64_t( in->Extreme( 0 ) );
    }

    static std::string Http( uint64_t type, uint64_t length, const std::string & text )
    {
        std::string out;
        put_number( &out, type );
        put_number( &out, length );
        return out + text;
    }

    // a request's fields, each a name and a value written out: QPACK without its tables

    std::string Fields()
    {
        static const char * const names[] = { ":method", ":scheme", ":authority", ":path", ":protocol", "origin", "sec-webtransport-http3-draft02", "content-length", "cookie", "transfer-encoding" };
        static const char * const values[] = { "CONNECT", "https", "10.0.0.1:443", "/game", "webtransport", "https://play.test", "1", "/game?group=00000000000000770000000000000008", "webtransport-h3", "GET" };
        std::string out( 2, 0 );
        const auto text = [&out]( const std::string & t, int prefix, uint8_t bits )
        {
            const size_t most = ( size_t( 1 ) << prefix ) - 1;
            size_t length = t.size();
            out.push_back( char( bits | std::min( length, most ) ) );
            if ( length >= most )
            {
                for ( length -= most;; length >>= 7 )
                {
                    out.push_back( char( ( length & 127 ) | ( length > 127 ? 128 : 0 ) ) );
                    if ( length <= 127 )
                    {
                        break;
                    }
                }
            }
            out += t;
        };
        const int number = in->Byte() % 24;
        for ( int i = 0; i < number; i++ )
        {
            const uint8_t name = in->Byte(), value = in->Byte();
            text( name < 10 ? names[name] : in->Text(), 3, 0x20 );
            text( value < 10 ? values[value] : in->Text(), 7, 0 );
        }
        return out;
    }

    void Control()
    {
        std::string f;
        const uint8_t type = in->Byte() % 0x26;
        put_number( &f, type );
        const auto number = [&]( uint64_t near )
        { put_number( &f, in->Extreme( near ) ); };
        const auto stream = [&]()
        { put_number( &f, uint64_t( Stream() ) & ( ( UINT64_C( 1 ) << 62 ) - 1 ) ); };
        switch ( type )
        {
            case 0x02:
            case 0x03:
            {
                number( 5 );
                number( 0 );
                const uint8_t ranges = in->Byte();
                put_number( &f, ranges );
                number( 0 );
                for ( int i = 0; i < ranges % 100; i++ )
                {
                    number( 0 );
                    number( 0 );
                }
                if ( type == 3 )
                {
                    for ( int i = 0; i < 3; i++ )
                    {
                        number( 0 );
                    }
                }
                break;
            }
            case 0x04:
                stream();
                number( 0 );
                number( said.empty() ? 0 : said.begin()->second );
                break;
            case 0x24:
                stream();
                number( 0 );
                number( 100 );
                number( 0 );
                break;
            case 0x05:
                stream();
                number( 0 );
                break;
            case 0x07:
            {
                const std::string token = in->Text();
                number( token.size() );
                f += token;
                break;
            }
            case 0x10:
            case 0x12:
            case 0x13:
            case 0x14:
            case 0x16:
            case 0x17:
            case 0x19: number( 1 ); break;
            case 0x11:
            case 0x15:
                stream();
                number( 16384 );
                break;
            case 0x18:
            {
                number( 1 );
                number( 0 );
                const uint8_t length = in->Byte();
                f.push_back( char( length ) );
                f.append( size_t( length % 24 ), char( in->Byte() ) );
                f.append( 16, char( in->Byte() ) );
                break;
            }
            case 0x1a:
            case 0x1b: f.append( 8, char( in->Byte() ) ); break;
            case 0x1c:
            case 0x1d:
            {
                number( 0 );
                if ( type == 0x1c )
                {
                    number( 0 );
                }
                const std::string why = in->Text();
                number( why.size() );
                f += why;
                break;
            }
            default: break;
        }
        Frame( f );
    }

    void Step()
    {
        const uint8_t step = in->Byte() % 28;
        switch ( step )
        {
            case 0: Leave(); break;
            case 1: Frame( in->Text() ); break;
            case 2:
            case 3: Control(); break;
            case 4:
            case 5:
            {
                const int64_t stream = Stream();
                const uint8_t how = in->Byte();
                const std::string text = in->Text();
                Say( stream, text, how & 1, how & 2 ? int64_t( in->Extreme( 0 ) ) : 0 );
                break;
            }
            case 6:
            case 7:
            {
                const int64_t stream = Stream();
                const uint8_t how = in->Byte();
                const std::string fields = Fields();
                Say( stream, Http( 1, how & 2 ? in->Extreme( fields.size() ) : fields.size(), fields ), how & 1 );
                break;
            }
            case 8:
            {
                static const uint64_t types[] = { 0, 1, 3, 4, 5, 7, 13, 0x41, 0xF0700, 2, 0x21 };
                const int64_t stream = Stream();
                const uint8_t how = in->Byte(), type = in->Byte();
                const std::string text = in->Text();
                Say( stream, Http( type < 11 ? types[type] : in->Extreme( 0 ), how & 2 ? in->Extreme( text.size() ) : text.size(), text ), how & 1 );
                break;
            }
            case 9:
            case 10:
            {
                // a capsule on the session's stream, whole or cut

                const uint8_t how = in->Byte();
                const std::string text = in->Text();
                const std::string capsule = Http( how & 4 ? in->Extreme( 0x2843 ) : 0x2843, how & 2 ? in->Extreme( text.size() ) : text.size(), text );
                Say( 0, Http( 0, capsule.size(), capsule ), how & 1 );
                break;
            }
            case 11:
            {
                // a stream of one kind, and settings

                static const uint64_t kinds[] = { 0, 2, 3, 1, 0x54, 0x21 };
                const int64_t stream = Stream();
                const uint8_t kind = in->Byte();
                std::string text, settings;
                put_number( &text, kind < 6 ? kinds[kind] : in->Extreme( 0 ) );
                if ( kind == 0 )
                {
                    static const uint64_t names[] = { 1, 6, 7, 8, 0x33, 0x2b603742, 0x2b603743, 0xc671706a, 0x14e9cd29, 2 };
                    const int number = in->Byte() % 20;
                    for ( int i = 0; i < number; i++ )
                    {
                        const uint8_t name = in->Byte();
                        put_number( &settings, name < 10 ? names[name] : in->Extreme( 0 ) );
                        put_number( &settings, in->Extreme( 1 ) );
                    }
                    text += Http( 4, settings.size(), settings );
                }
                Say( stream, text, false );
                break;
            }
            case 12:
            case 13:
            {
                // a datagram: the session's, or somebody's

                const uint8_t how = in->Byte();
                std::string text;
                if ( how & 1 )
                {
                    put_number( &text, in->Extreme( 0 ) );
                }
                else
                {
                    text.push_back( 0 );
                }
                if ( how & 2 )
                {
                    text += how & 4 ? "NP" : "NJ";
                }
                if ( how & 8 )
                {
                    text += HostileHandle;
                }
                text += in->Text().substr( 0, 1100 );
                std::string frame( 1, how & 16 ? 0x30 : 0x31 );
                if ( !( how & 16 ) )
                {
                    put_number( &frame, how & 32 ? in->Extreme( text.size() ) : text.size() );
                }
                Frame( frame + text );
                if ( how & 16 )
                {
                    Leave();                // without a length it ends its packet
                }
                break;
            }
            case 14:
            {
                const std::string text = in->Text();
                world->FromHostile( reinterpret_cast<const uint8_t *>( text.data() ), std::min<size_t>( text.size(), 1500 ) );
                break;
            }
            case 15:
            {
                static const int64_t takes[] = { 1, 4, 10, 30, 60, 150, 300, 500 };
                Leave();
                world->Trip( World::Hears::Hostile, takes[in->Byte() % 8] * Millisecond );
                break;
            }
            case 16:
                Leave();
                world->hostile.moveTo( uint16_t( 2000 + in->Byte() ) );
                break;
            case 17:
                Leave();
                world->HostileWrites();
                break;
            case 18:
            {
                // TLS bytes, at any place

                const uint64_t offset = in->Extreme( hello.size() );
                const std::string text = in->Text().substr( 0, 1100 );
                std::string frame( 1, 0x06 );
                put_number( &frame, offset );
                put_number( &frame, text.size() );
                Frame( frame + text );
                break;
            }
            case 19:
            {
                // his own hello, with some bytes changed, in pieces

                std::string text = hello;
                const int changes = in->Byte() % 16;
                for ( int i = 0; i < changes; i++ )
                {
                    const size_t place = in->Number( 2 );
                    const uint8_t value = in->Byte();
                    if ( place < text.size() )
                    {
                        text[place] = char( value );
                    }
                }
                const size_t piece = 100 + in->Byte() * 4u;
                for ( size_t at = 0; at < text.size(); at += piece )
                {
                    std::string frame( 1, 0x06 );
                    put_number( &frame, at );
                    put_number( &frame, std::min( piece, text.size() - at ) );
                    Frame( frame + text.substr( at, piece ) );
                }
                break;
            }
            case 20:
                Leave();
                level = in->Byte() % 3;
                break;
            case 21:
            {
                const uint8_t how = in->Byte();
                const uint64_t skip = how & 1 ? in->Extreme( 1 ) : 0;
                if ( how & 2 )
                {
                    fuzz_new_key( world->hostile.conn, uint64_t( now_is.steady ) );
                }
                Leave( skip, how & 4, how & 8 ? in->Text() : "" );
                break;
            }
            case 22:
            {
                // the last packet's frames, again and again

                Leave();
                const std::string again = last;
                for ( int i = in->Byte() % 100; i > 0; i-- )
                {
                    frames = again;
                    Leave();
                }
                break;
            }
            case 26:
            case 27:
            {
                // a packet that is not sealed: any header, version, ids and token

                static const uint32_t versions[] = { 0, NGTCP2_PROTO_VER_V1, NGTCP2_PROTO_VER_V2, 0x1a2a3a4a, 0xff00001d };
                static const uint8_t lengths[] = { 0, 1, 7, 8, 9, 20, 21, 255 };
                const uint8_t first = in->Byte(), version = in->Byte();
                std::string packet( 1, char( first ) );
                if ( first & 0x80 )
                {
                    const uint32_t v = version < 5 ? versions[version] : uint32_t( in->Number( 4 ) );
                    for ( int i = 3; i >= 0; i-- )
                    {
                        packet.push_back( char( v >> ( 8 * i ) ) );
                    }
                    for ( int i = 0; i < 2; i++ )
                    {
                        const uint8_t kind = in->Byte();
                        const uint8_t length = kind < 8 ? lengths[kind] : kind;
                        packet.push_back( char( length ) );
                        packet.append( length, char( in->Byte() ) );
                    }
                    if ( !( first & 0x30 ) )
                    {
                        const std::string token = in->Text().substr( 0, 1000 );
                        put_number( &packet, in->Extreme( token.size() ) );
                        packet += token;
                    }
                    put_number( &packet, in->Extreme( 1100 ), 1 );
                }
                packet += in->Text();
                // short, as long as a first packet, or the longest
                static const size_t sizes[] = { 0, 1199, 1200, 1500 };
                packet.resize( std::min<size_t>( std::max( packet.size(), sizes[in->Byte() % 4] ), 1500 ) );
                world->FromHostile( reinterpret_cast<const uint8_t *>( packet.data() ), packet.size() );
                break;
            }
            case 24: world->deaf = !world->deaf; break;         // what is sent to him is lost, and nothing is acknowledged
            case 25:
            {
                // a burst for him, of any sizes, at each trip from now on

                world->forHostile.assign( in->Byte() % 40u, 0 );
                for ( int & size : world->forHostile )
                {
                    size = 1 + in->Byte() * 6 % GATEWAY_MAX_DATAGRAM_BYTES;
                }
                break;
            }
            default:
            {
                // a sealed packet that was changed on the way

                Leave();
                if ( world->kernel.network.empty() )
                {
                    break;
                }
                FakeRun run = world->kernel.network.back();
                if ( run.address != HostileAddress || run.payload.empty() )
                {
                    break;
                }
                for ( int i = in->Byte() % 4; i >= 0; i-- )
                {
                    const size_t place = in->Number( 2 ) % run.payload.size();
                    run.payload[place] = in->Byte();
                }
                world->hostileSent += run.payload.size();
                world->kernel.network.push_back( run );
                break;
            }
        }
    }
};

// Where the hostile client is when the steps begin

enum
{
    Start_First,
    Start_Handshake,
    Start_Connected,
    Start_Session,
    Start_Count
};

extern "C" int LLVMFuzzerTestOneInput( const uint8_t * data, size_t bytes );

// How far the inputs came, all together. A hostile client who is turned away at the door tests nothing behind it

static uint64_t reached[QuicCounter_Count], joined;

extern "C" int LLVMFuzzerTestOneInput( const uint8_t * data, size_t bytes )
{
    Input in = { data, bytes };
    static const bool door = getenv( "FUZZ_DOOR" ) != nullptr;          // only what comes before a connection stands
    const uint8_t start = in.Byte() % ( door ? Start_Connected : Start_Count ), options = in.Byte();
    now_is = { 1000 * Second, 1700000000 * Second };
#if defined( GATEWAY_FUZZ )
    random_state = 1;
#endif // #if defined( GATEWAY_FUZZ )
    more_parameters.clear();
    replaced_parameters.clear();
    World world( options & 32, options & 64, options & 16 );
    QuicTestClient & client = world.hostile;
    client.now = now_is.steady;

    if ( options & 1 )
    {
        for ( int i = in.Byte() % 6; i > 0; i-- )
        {
            const uint8_t id = in.Byte(), how = in.Byte();
            std::string value;
            if ( how & 1 )
            {
                value = in.Text().substr( 0, 300 );
            }
            else
            {
                put_number( &value, in.Extreme( how & 2 ? 1200 : 0 ) );
            }
            replaced_parameters.push_back( char( id & 63 ) );
            put_number( &more_parameters, id & 63 );
            put_number( &more_parameters, how & 4 ? in.Extreme( value.size() ) : value.size() );
            more_parameters += value;
        }
    }
    client.path = "/game?group=" + HostileHandle;
    if ( options & 2 )
    {
        client.path = "/game";
    }
    if ( options & 4 )
    {
        client.path = "/" + in.Text();
    }
    if ( options & 8 )
    {
        client.origin = in.Text().substr( 0, 4000 );
    }
    client.path.resize( std::min<size_t>( client.path.size(), 4000 ) );
    client.asked = start != Start_Session;  // it says nothing on any stream by itself

    Hostile hostile = { &world, &in, FuzzLevel_Game, {}, {}, {}, {}, 0 };
    std::vector<std::string> first;
    client.write( [&first]( const uint8_t * packet, size_t size )
                  { first.emplace_back( reinterpret_cast<const char *>( packet ), size ); } );
    uint8_t hello[8192];
    hostile.hello.assign( reinterpret_cast<const char *>( hello ), fuzz_hello( client.conn, hello, sizeof( hello ) ) );
    if ( start == Start_First )
    {
        hostile.level = FuzzLevel_Initial;
        world.deaf = true;                  // and so its address is never proven
    }
    else
    {
        for ( const std::string & packet : first )
        {
            world.FromHostile( reinterpret_cast<const uint8_t *>( packet.data() ), packet.size() );
        }
        world.Trip( World::Hears::Hostile );
        if ( start == Start_Handshake )
        {
            hostile.level = FuzzLevel_Handshake;
        }
        for ( int i = 0; start != Start_Handshake && i < ( options & 96 ? 40 : start == Start_Session ? 5
                                                                                                      : 2 ) &&
                         !client.status;
              i++ )
        {
            world.HostileWrites();
            world.Trip( World::Hears::Hostile );
        }
    }

    for ( int i = 0; i < 100 && in.left; i++ )
    {
        hostile.Step();
    }
    hostile.Leave();
    world.Trip( World::Hears::Hostile );
    world.HonestPlaysOn();

    // An address that has proven nothing gets no more than three times what it sent: RFC 9000 8.1

    if ( start == Start_First )
    {
        FUZZ_CHECK( world.hostileGot <= 3 * world.hostileSent );
    }

    for ( int i = 0; i < QuicCounter_Count; i++ )
    {
        reached[i] += quic_server_counter( world.quic->Server(), QuicCounter( i ) );
    }
    joined += world.core.Counter( GatewayCounter::Joins ) - 1;

    // he falls silent, and nothing of him is left

    if ( options & 128 )
    {
        world.forHostile.clear();
        for ( int i = 0; i < 80; i++ )
        {
            world.Trip( World::Hears::Nobody, 400 * Millisecond );
        }
        world.HonestPlaysOn();
        FUZZ_CHECK( quic_server_connections( world.quic->Server() ) == 1 && quic_server_sessions( world.quic->Server() ) == 1 );
        FUZZ_CHECK( world.core.Counter( GatewayCounter::Hello ) == 0 && world.core.Counter( GatewayCounter::Playing ) == 1 );
    }
    return 0;
}

// Seeds: what a page does, and what somebody wrote by hand to break it

static std::vector<std::pair<std::string, std::string>> seeds()
{
    const auto make = []( std::initializer_list<int> bytes, const std::string & rest = "" )
    {
        std::string out;
        for ( const int b : bytes )
        {
            out.push_back( char( b ) );
        }
        return out + rest;
    };
    const auto text = []( const std::string & t )
    { return std::string( 1, char( t.size() ) ) + t; };
    // a page's streams, written by hand: control with settings, and a CONNECT for the page
    const std::string settings = make( { 11, 1, 0, 4, 3, 0, 4, 0, 5, 0, 6, 0 } );
    const std::string connect = make( { 6, 0, 0, 7, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6 } );
    const std::string turn = make( { 15, 2 } );
    const auto repeat = []( const std::string & steps, int times )
    {
        std::string out;
        for ( int i = 0; i < times; i++ )
        {
            out += steps;
        }
        return out;
    };
    return {
        { "session", make( { Start_Session, 128 } ) + make( { 12, 0 }, text( "an input" ) ) + turn + make( { 9, 1 }, text( std::string( 4, 0 ) + "goodbye" ) ) + turn },
        { "looks_and_joins", make( { Start_Session, 2 } ) + make( { 12, 6 }, text( " 1234" ) ) + turn + make( { 12, 10 }, text( "" ) ) + turn + make( { 12, 0 }, text( "an input" ) ) + turn },
        { "by_hand", make( { Start_Connected, 128 } ) + settings + connect + turn + turn + make( { 12, 0 }, text( "an input" ) ) + turn },
        { "two_connects", make( { Start_Connected, 0 } ) + settings + connect + make( { 6, 4, 0, 1, 0, 0 } ) + turn },
        { "long_path", make( { Start_Connected, 0 } ) + settings + make( { 6, 0, 0, 2, 0, 0, 3, 10, 255, 0x00, 0x18, 'a' } ) + turn },
        { "capsules", make( { Start_Session, 0 } ) + make( { 9, 2 }, text( "xy" ) ) + make( { 5 + 0 } ) + make( { 9, 4 }, text( "other" ) ) + make( { 9, 1 }, text( std::string( 4, 'c' ) + std::string( 100, 'w' ) ) ) + turn },
        { "own_hello", make( { Start_First, 128 } ) + make( { 19, 0, 200 } ) + turn + turn },
        { "changed_hello", make( { Start_First, 0 } ) + make( { 19, 3, 40, 0, 1, 80, 0, 255, 0, 1, 7, 100 } ) + turn },
        { "parameters", make( { Start_Connected, 1, 3, 3, 2, 0, 1, 0, 5, 14, 0, 4 } ) + settings + connect + turn },
        { "handshake", make( { Start_Handshake, 0 } ) + make( { 18, 0 }, text( "finished?" ) ) + turn },
        { "controls", make( { Start_Session, 0 } ) + make( { 2, 0x18, 0, 0, 8, 1, 2 } ) + make( { 2, 0x19, 0 } ) + make( { 2, 0x1a, 9 } ) + make( { 2, 0x04, 0, 0, 0 } ) + make( { 2, 0x05, 0, 0 } ) + turn },
        { "ids", make( { Start_Session, 16 } ) + make( { 2, 0x18, 1, 0, 8, 1, 2 } ) + make( { 2, 0x18, 9, 0, 8, 3, 4 } ) + turn + make( { 2, 0x18, 17, 9, 8, 5, 6 } ) + make( { 2, 0x19, 0 } ) + turn + make( { 16, 9 } ) + make( { 12, 0 }, text( "an input" ) ) + turn + turn },
        { "moves", make( { Start_Session, 0 } ) + make( { 25, 0 } ) + make( { 16, 9 } ) + repeat( make( { 12, 0 }, text( std::string( 200, 'i' ) ) ) + turn + make( { 17 } ), 12 ) + turn },
        { "changed_on_the_way", make( { Start_Session, 0 } ) + make( { 12, 0 }, text( "an input" ) ) + make( { 23, 1, 3, 0, 9, 30, 0, 7 } ) + turn },
        { "many", make( { Start_Session, 0 } ) + make( { 2, 0x1a, 9 } ) + make( { 22, 99 } ) + turn + make( { 21, 2 } ) + make( { 12, 0 }, text( "new keys" ) ) + turn },
        { "proves", make( { Start_Session, 32 + 128 } ) + make( { 12, 0 }, text( "an input" ) ) + turn },
        { "waits", make( { Start_Session, 64 } ) + make( { 12, 0 }, text( "an input" ) ) + turn },
        { "false_proof", make( { Start_First, 32 } ) + make( { 19, 0, 200 } ) + make( { 21, 8 }, text( std::string( 80, char( 0xb7 ) ) ) ) + turn },
        { "bursts_lost", make( { Start_Session, 128 } ) + make( { 12, 0 }, text( "an input" ) ) + turn + make( { 25, 8, 170, 170, 168, 160, 100, 90, 20, 1, 24 } ) + turn + turn + turn + turn + make( { 24 } ) + turn + make( { 17 } ) + turn },
        { "versions_offered", make( { Start_First, 0 } ) + make( { 26, 0x80, 0, 6, 1, 0, 0, 0, 0, 0, 0, 2 } ) + make( { 26, 0xC0, 0, 7, 1, 7, 1, 0, 0, 0, 0, 2 } ) + turn },
        { "unknown_version", make( { Start_First, 0 } ) + make( { 26, 0xC0, 3, 7, 1, 7, 2, 0, 0, 0, 0, 2 } ) + turn },
        { "first_by_hand", make( { Start_First, 32 } ) + make( { 26, 0xC0, 1, 5, 1, 5, 2, 2, 0xB7, 7, 0, 0, 0, 2 } ) + make( { 26, 0xD0, 1, 3, 1, 3, 2, 0, 0, 2 } ) + make( { 26, 0xF0, 1, 3, 1, 3, 2, 0, 0, 2 } ) + turn },
        { "stateless_reset", make( { Start_Session, 0 } ) + make( { 26, 0x40, 0 }, text( std::string( 60, 'r' ) ) ) + make( { 0 } ) + turn },
        { "nonsense", make( { Start_First, 0 } ) + make( { 14, 255, 0xB0, 0x04, 0xC5 } ) + make( { 14 }, text( "short" ) ) + turn },
    };
}

#if defined( GATEWAY_FUZZ )

extern "C" int LLVMFuzzerInitialize( int * count, char *** arguments );
extern "C" int LLVMFuzzerInitialize( int * count, char *** arguments )
{
    if ( *count == 3 && !strcmp( ( *arguments )[1], "--seeds" ) )
    {
        for ( const auto & one : seeds() )
        {
            std::ofstream( std::string( ( *arguments )[2] ) + "/" + one.first, std::ios::binary ) << one.second;
        }
        exit( 0 );
    }
    return 0;
}

#else // #if defined( GATEWAY_FUZZ )

int main( int count, char ** arguments )
{
    std::vector<std::pair<std::string, std::string>> inputs = seeds();
    std::vector<std::string> names;
    for ( int i = 1; i < count; i++ )
    {
        names.push_back( arguments[i] );
    }
    if ( count == 1 && std::filesystem::is_directory( GATEWAY_FUZZ_INPUTS ) )
    {
        for ( const auto & entry : std::filesystem::directory_iterator( GATEWAY_FUZZ_INPUTS ) )
        {
            names.push_back( entry.path().string() );
        }
    }
    std::sort( names.begin(), names.end() );
    for ( const std::string & name : names )
    {
        std::ifstream file( name, std::ios::binary );
        FUZZ_CHECK( file );
        inputs.emplace_back( name, std::string( std::istreambuf_iterator<char>( file ), std::istreambuf_iterator<char>() ) );
    }
    for ( const auto & one : inputs )
    {
        fprintf( stderr, "%s\n", one.first.c_str() );       // before it runs: the last one named is the one that failed
        LLVMFuzzerTestOneInput( reinterpret_cast<const uint8_t *>( one.second.data() ), one.second.size() );
    }
    FUZZ_CHECK( joined >= 8 );
    for ( const QuicCounter c : { QuicCounter_Accepted, QuicCounter_Retries, QuicCounter_RefusedToken, QuicCounter_Waited, QuicCounter_ReceiveDropInvalid, QuicCounter_ReceiveDropUnknown,
                                  QuicCounter_ClosedByClient, QuicCounter_ClosedError, QuicCounter_Migrations, QuicCounter_LostDatagrams } )
    {
        if ( !reached[c] )
        {
            fprintf( stderr, "quic_fuzz_test: FAILED, no input comes to %s\n", quic_server_counter_name( c ) );
            return 1;
        }
    }
    printf( "quic_fuzz_test: passed, %d inputs\n", int( inputs.size() ) );
    return 0;
}

#endif // #if defined( GATEWAY_FUZZ )
