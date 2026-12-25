/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The models of this: proofs/tla/GatewaySessions.tla, proofs/tla/GatewayPlaces.tla and proofs/tla/BundleHello.tla

#include "gateway_core.h"

#include <algorithm>
#include <errno.h>
#include <string.h>

const char * gateway_counter_name( GatewayCounter counter )
{
    static const char * const names[] = {
#define GATEWAY_COUNTER_NAME( name, text ) text,
        GATEWAY_COUNTERS( GATEWAY_COUNTER_NAME )
#undef GATEWAY_COUNTER_NAME
    };
    return names[(int) counter];
}

// What is limited by address: an IPv4 address, plain or in an IPv6 socket's form, or the network half
// of an IPv6 one, because one client has all of the other half

static uint64_t address_key( const PacketIoAddress & address )
{
    const uint64_t ipv4 = 0xFFFF00000000ull;
    if ( address.ipv4.sin_family == AF_INET )
    {
        return ipv4 | ntohl( address.ipv4.sin_addr.s_addr );
    }
    const uint8_t * bytes = address.ipv6.sin6_addr.s6_addr;
    const bool mapped = IN6_IS_ADDR_V4MAPPED( &address.ipv6.sin6_addr );
    uint64_t key = 0;
    for ( int i = mapped ? 12 : 0; i < ( mapped ? 16 : 8 ); i++ )
    {
        key = key << 8 | bytes[i];
    }
    return mapped ? ipv4 | key : key;
}

GatewayCore::GatewayCore( const GatewayConfig & config, PacketIoCore * io, Admission * admission, Clock * clock )
    : m_config( config ), m_io( io ), m_admission( admission ), m_clock( clock ), m_numSlots( config.players + config.hellos )
{
    m_sessions = new Session[(size_t) m_numSlots]();
    m_freeSlots = new int[(size_t) m_numSlots];
    m_freeSeats = new int[(size_t) config.players];
    m_socketSlot = new int[(size_t) config.sockets];
    m_resting = new Resting[(size_t) config.sockets]();

    if ( config.spread )
    {
        m_lines = new Line[(size_t) config.players];
        m_inLine = new InLine[(size_t) config.players * GATEWAY_LINE]();
        m_listed = new int[(size_t) config.players];
        m_seatSlot = new int[(size_t) config.players]();
    }

    m_numFreeSlots = m_numSlots;
    for ( int i = 0; i < m_numSlots; i++ )
    {
        m_freeSlots[i] = m_numSlots - 1 - i;
        m_sessions[i].generation = 1;
    }
    m_numFreeSeats = config.players;
    for ( int i = 0; i < config.players; i++ )
    {
        m_freeSeats[i] = config.players - 1 - i;
    }
    m_numResting = config.sockets;
    for ( int i = 0; i < config.sockets; i++ )
    {
        m_socketSlot[i] = -1;
        m_resting[i] = { i, 0 };
    }
    Tell();
}

GatewayCore::~GatewayCore()
{
    delete[] m_sessions;
    delete[] m_freeSlots;
    delete[] m_freeSeats;
    delete[] m_socketSlot;
    delete[] m_resting;
    delete[] m_lines;
    delete[] m_inLine;
    delete[] m_listed;
    delete[] m_seatSlot;
}

void GatewayCore::Count( GatewayCounter counter, uint64_t amount )
{
    std::atomic<uint64_t> & value = m_counters[(int) counter];
    value.store( value.load( std::memory_order_relaxed ) + amount, std::memory_order_relaxed );
}

void GatewayCore::Tell()
{
    const GatewayTime time = m_clock();
    m_now = time.steady;
    m_wallAhead = time.wall - time.steady;
}

// ------------------------------------------------------------------------------------------------
// sessions

GatewayCore::Session * GatewayCore::Find( uint64_t session )
{
    const uint32_t slot = (uint32_t) session;
    if ( slot >= (uint32_t) m_numSlots )
    {
        return nullptr;
    }
    Session * s = &m_sessions[slot];
    return s->state != SessionState::Free && s->generation == (uint32_t) ( session >> 32 ) ? s : nullptr;
}

int GatewayCore::Seat( uint64_t session ) const
{
    const Session * s = Find( session );
    return s && s->state == SessionState::Playing ? s->seat : PACKET_IO_NO_OWNER;
}

int GatewayCore::Welcome() const
{
    if ( m_draining )
    {
        return 100;                         // to be told so at once
    }
    if ( m_hellos == m_config.hellos || m_numFreeSlots == 0 )
    {
        return 0;
    }
    return m_now < m_busyUntil ? GATEWAY_BUSY_WELCOME : 100;
}

bool GatewayCore::AskProof( const PacketIoAddress & from ) const
{
    return Crowded() || m_admission->Hellos( address_key( from ) ) >= GATEWAY_UNPROVEN_HELLOS;
}

uint64_t GatewayCore::Hello( int connection, const PacketIoAddress & from )
{
    if ( m_draining )
    {
        Count( GatewayCounter::HelloRefusedDrain );
        return GATEWAY_NO_SESSION;
    }
    if ( m_hellos == m_config.hellos || m_numFreeSlots == 0 )
    {
        Count( GatewayCounter::HelloRefusedFull );
        return GATEWAY_NO_SESSION;
    }

    const uint64_t address = address_key( from );
    if ( !m_admission->TakeHello( address, Crowded() ? std::max( m_config.hellos_per_address / 4, 1 ) : m_config.hellos_per_address ) )
    {
        Count( GatewayCounter::HelloRefusedAddress );
        return GATEWAY_NO_SESSION;
    }

    const int slot = m_freeSlots[--m_numFreeSlots];
    Session * s = &m_sessions[slot];
    s->state = SessionState::Hello;
    s->connection = connection;
    s->seat = -1;
    s->socket = -1;
    s->address = address;
    s->deadline = m_now + GATEWAY_HELLO_TIME;
    m_hellos++;
    Count( GatewayCounter::Hellos );
    return (uint64_t) s->generation << 32 | (uint32_t) slot;
}

// Whom the game has never taken gives way first, whatever he says: the one who joined first. Then the quietest of the
// game's own players, whose phone may only stand still. A tab that was closed is not always heard of. strangers_first: not
// him while another core has a stranger, who goes at its next sweep. from: only one of this address

bool GatewayCore::EndOne( bool strangers_first, const uint64_t * from )
{
    int one = -1;
    for ( int i = 0; i < m_numSlots; i++ )
    {
        const Session & s = m_sessions[i];
        if ( s.state != SessionState::Playing || !GivesWay( s ) || ( from && s.address != *from ) )
        {
            continue;
        }
        const Session * other = one < 0 ? nullptr : &m_sessions[one];
        if ( !other || ( s.taken == other->taken ? ( s.taken ? s.deadline < other->deadline : s.kept < other->kept ) : !s.taken ) )
        {
            one = i;
        }
    }
    if ( one < 0 || ( strangers_first && m_sessions[one].taken && m_admission->Strangers( 0 ) > m_strangers ) )
    {
        return false;
    }
    Close( one, m_sessions[one].taken ? GatewayCounter::EndedQuiet : GatewayCounter::EndedStranger, 0 );
    return true;
}

// A seat here, a rested socket, and a place among all cores' players and among those of his address. An address that has all
// it may have makes room by itself: a school whose network failed comes back at once, and nobody else goes for it

AdmissionPlace GatewayCore::TakePlace( uint64_t address )
{
    const AdmissionPlace place = m_admission->TakePlace( address, m_config.players_per_address, Room() );
    if ( place == AdmissionPlace::Taken || !( place == AdmissionPlace::Address ? EndOne( false, &address ) : EndOne( Room() ) ) )
    {
        return place;
    }
    return m_admission->TakePlace( address, m_config.players_per_address, Room() );
}

int GatewayCore::Join( uint64_t session, const char * query, size_t length, bool origin_allowed )
{
    Session * s = Find( session );
    if ( !s || s->state != SessionState::Hello )
    {
        Count( GatewayCounter::JoinRefused );
        return 403;
    }

    // before the grant is looked at, so that it is not spent

    if ( m_draining )
    {
        Count( GatewayCounter::JoinRefusedDrain );
        return 503;
    }
    const int64_t wall = m_now + m_wallAhead;
    TransportHandle handle;
    if ( !origin_allowed || !transport_handle_from_query( query, length, &handle ) || !m_admission->Check( handle, Transport::WebTransport, 1, 0, wall ) )
    {
        Count( GatewayCounter::JoinRefused );
        return 403;
    }
    if ( const AdmissionPlace place = TakePlace( s->address ); place != AdmissionPlace::Taken )
    {
        const bool neighbours = place == AdmissionPlace::Address;
        if ( m_now < s->deadline - GATEWAY_HELLO_TIME + GATEWAY_PLACE_TIME )
        {
            neighbours ? m_admission->WantNeighbour( s->address, m_now ) : m_admission->WantPlace( m_now );
            return 0;
        }
        Count( neighbours ? GatewayCounter::JoinRefusedAddress : GatewayCounter::JoinRefusedFull );
        return 503;
    }

    // spent now, and only now. Another core may have been quicker with the same grant

    if ( !m_admission->Admit( handle, Transport::WebTransport, 1, 0, wall ) )
    {
        m_admission->GivePlace( s->address );
        Count( GatewayCounter::JoinRefused );
        return 403;
    }

    s->state = SessionState::Playing;
    s->seat = m_freeSeats[--m_numFreeSeats];
    s->socket = m_resting[m_firstResting].socket;
    s->deadline = m_now + GATEWAY_FIRST_WORD + GATEWAY_IDLE_TIME;
    s->kept = m_now + m_config.first_answer;
    s->taken = false;
    s->up_last = m_now;
    s->up_saved = GATEWAY_UP_AT_ONCE;
    s->up_requests = GATEWAY_REQUEST_AT_ONCE;
    m_admission->GiveHello( s->address );
    m_firstResting = ( m_firstResting + 1 ) % m_config.sockets;
    m_numResting--;
    m_socketSlot[s->socket] = (int) ( s - m_sessions );
    m_hellos--;
    m_playing++;
    Count( GatewayCounter::Joins );
    return 200;
}

void GatewayCore::End( int slot, GatewayCounter why )
{
    Session * s = &m_sessions[slot];

    if ( m_upSlot == slot )
    {
        SendUp();
    }

    if ( s->state == SessionState::Playing )
    {
        m_freeSeats[m_numFreeSeats++] = s->seat;
        m_socketSlot[s->socket] = -1;
        if ( m_config.spread )
        {
            m_lines[s->seat].count = 0;
        }
#if defined( GATEWAY_MUTATE_NO_REST )
        const int64_t rest = 0;             // wrong on purpose: only gateway/test/trace_gateway_sessions.sh builds this
#else // #if defined( GATEWAY_MUTATE_NO_REST )
        const int64_t rest = m_config.socket_rest;
#endif // #if defined( GATEWAY_MUTATE_NO_REST )
        m_resting[( m_firstResting + m_numResting ) % m_config.sockets] = { s->socket, m_now + rest };
        m_numResting++;
        m_playing--;
        m_admission->GivePlace( s->address );
    }
    else
    {
        m_admission->GiveHello( s->address );
        m_hellos--;
    }

    s->state = SessionState::Free;
    s->generation++;
    m_freeSlots[m_numFreeSlots++] = slot;
    Count( why );
}

void GatewayCore::Close( int slot, GatewayCounter why, int code )
{
    const int connection = m_sessions[slot].connection;
    End( slot, why );
    m_quic->Close( connection, code, gateway_counter_name( why ) );
}

void GatewayCore::Gone( uint64_t session )
{
    const Session * s = Find( session );
    if ( s )
    {
        End( (int) ( s - m_sessions ), GatewayCounter::EndedByPlayer );
    }
}

void GatewayCore::Drain( int64_t deadline )
{
    m_draining = true;
    m_drainDeadline = deadline;
}

// Every slot is looked at ten times a second, whoever is in it

void GatewayCore::Sweep()
{
    int strangers = 0;
    int quiet = 0;
    uint64_t wanted_from[ADMISSION_WISHES];
    const int wishes = m_admission->NeighboursWanted( wanted_from, m_now );
    for ( int i = 0; i < m_numSlots; i++ )
    {
        const Session & s = m_sessions[i];
        if ( s.state == SessionState::Free )
        {
            continue;
        }
        if ( m_draining && m_now >= m_drainDeadline )
        {
            Close( i, GatewayCounter::EndedDrain, 0 );
        }
        else if ( m_now >= s.deadline )
        {
            Close( i, s.state == SessionState::Hello ? GatewayCounter::EndedHelloTime : GatewayCounter::EndedIdle, 0 );
        }
        else if ( s.state == SessionState::Playing && m_now >= s.kept )
        {
            Close( i, GatewayCounter::EndedUnanswered, 0 );
        }
        else if ( s.state == SessionState::Playing && GivesWay( s ) )
        {
            const bool wanted = std::find( wanted_from, wanted_from + wishes, s.address ) != wanted_from + wishes;
            if ( wanted && m_admission->MeetNeighbour( s.address ) )
            {
                Close( i, s.taken ? GatewayCounter::EndedQuiet : GatewayCounter::EndedStranger, 0 );
                continue;
            }
            ( s.taken ? quiet : strangers )++;
        }
    }
    if ( m_confirmed )
    {
        SayGone();
    }
    const int elsewhere = m_admission->Strangers( strangers - m_strangers ) - strangers;
    m_strangers = strangers;
    const int give_way = strangers + ( elsewhere ? 0 : quiet );
    for ( int wanted = give_way ? m_admission->WantedPlaces( m_now, give_way ) : 0; wanted > 0; wanted-- )
    {
        EndOne( true );
    }

    const uint64_t lost = packet_io_counter( m_io, PacketIoChannelName_Public, PacketIoCounter_ReceiveDropSocket ) +
                          packet_io_counter( m_io, PacketIoChannelName_Game, PacketIoCounter_ReceiveDropSocket ) +
                          packet_io_counter( m_io, PacketIoChannelName_Public, PacketIoCounter_SendDropOld );
    if ( lost != m_lost )
    {
        Suffered();
    }
    m_lost = lost;
}

// ------------------------------------------------------------------------------------------------
// the relay

void GatewayCore::FromPlayer( uint64_t session, const uint8_t * data, int bytes, int64_t arrived )
{
    Session * s = Find( session );
    if ( !s || s->state != SessionState::Playing )
    {
        Count( GatewayCounter::UpDropNotPlaying );
        return;
    }
    const int slot = (int) ( s - m_sessions );
    if ( bytes < 1 || bytes > GATEWAY_MAX_DATAGRAM_BYTES )
    {
        Close( slot, GatewayCounter::EndedSize, 1 );
        return;
    }
    arrived = Arrived( arrived );
    if ( m_now - arrived > GATEWAY_MAX_AGE )
    {
        Count( GatewayCounter::UpDropOld );
        return;
    }

    if ( !MaySend( s, data[0] == 0 ) )
    {
        return;
    }
    if ( m_confirmed )
    {
        Bundle( slot, data, bytes, arrived );
        return;
    }

    // with the last one's train if it is the same player's and the kernel can cut it: all of one size but the last

    const bool joins = m_upSlot == slot && m_upBytes == m_upPackets * m_upSegment && bytes <= m_upSegment && m_upBytes + bytes <= m_up.capacity &&
                       m_upPackets < PACKET_IO_MAX_TRAIN_PACKETS;
    if ( !joins )
    {
        SendUp();
        if ( !packet_io_begin( m_io, PacketIoChannelName_Game, m_config.bundles ? PACKET_IO_NO_OWNER : s->seat, &m_up ) )
        {
            Count( GatewayCounter::UpDropShare );
            return;
        }
        m_upSlot = slot;
        m_upBytes = 0;
        m_upPackets = 0;
        m_upSegment = bytes;
        m_upArrived = arrived;
    }

    memcpy( m_up.data + m_upBytes, data, (size_t) bytes );
    m_upBytes += bytes;
    m_upPackets++;
    s->deadline = m_now + GATEWAY_IDLE_TIME;
    Count( GatewayCounter::UpDatagrams );
    Count( GatewayCounter::UpBytes, (uint64_t) bytes );
}

// The trains to the server and the server's time are everybody's, so a player has a share of each update and of each second

bool GatewayCore::MaySend( Session * s, bool request )
{
    if ( s->inputs_update != m_updates )
    {
        s->inputs_update = m_updates;
        s->inputs = 0;
    }
    if ( s->inputs == m_config.player_inputs )
    {
        Count( GatewayCounter::UpDropShare );
        return false;
    }
    s->up_saved = std::min<int64_t>( s->up_saved + m_now - s->up_last, GATEWAY_UP_AT_ONCE );
    s->up_requests = std::min<int64_t>( s->up_requests + m_now - s->up_last, GATEWAY_REQUEST_AT_ONCE );
    s->up_last = m_now;
    if ( s->up_saved < GATEWAY_UP_TURN || ( request && s->up_requests < GATEWAY_REQUEST_TURN ) )
    {
        Count( GatewayCounter::UpDropRate );
        return false;
    }
    s->up_saved -= GATEWAY_UP_TURN;
    s->up_requests -= request ? GATEWAY_REQUEST_TURN : 0;
    s->inputs++;
    return true;
}

// into the bundle this update is filling. It leaves when the update has given all it has

void GatewayCore::Bundle( int slot, const uint8_t * data, int bytes, int64_t arrived )
{
    Session * s = &m_sessions[slot];
    if ( m_bundleOpen && m_upBytes + SERVER_BUNDLE_RECORD_BYTES + bytes > m_up.capacity )
    {
        SendUp();
    }
    if ( !m_bundleOpen && !packet_io_begin( m_io, PacketIoChannelName_Game, PACKET_IO_NO_OWNER, &m_up ) )
    {
        Count( GatewayCounter::UpDropShare );
        return;
    }
    if ( !m_bundleOpen )
    {
        m_bundleOpen = true;
        m_upBytes = 0;
        m_upArrived = arrived;
    }
    server_bundle_write_record( m_up.data + m_upBytes, s->socket, bytes );
    memcpy( m_up.data + m_upBytes + SERVER_BUNDLE_RECORD_BYTES, data, (size_t) bytes );
    m_upBytes += SERVER_BUNDLE_RECORD_BYTES + bytes;
    s->deadline = m_now + GATEWAY_IDLE_TIME;
    Count( GatewayCounter::UpDatagrams );
    Count( GatewayCounter::UpBytes, (uint64_t) bytes );
}

// The game server hears who is gone, or it would send to them for ten seconds more: a session that ended, and a player
// who has said nothing for GATEWAY_QUIET. That one keeps his session, and his next packet has the server go on. A sweep
// names all of the last GATEWAY_SAY_GONE, so each is named about three times: one may be lost, or overtake the player's
// last inputs in another of the server's queues

void GatewayCore::SayGone()
{
    for ( int i = m_numResting - 1; i >= 0; i-- )
    {
        const Resting & r = m_resting[( m_firstResting + i ) % m_config.sockets];
        if ( r.until - m_config.socket_rest <= m_now - GATEWAY_SAY_GONE )
        {
            break;
        }
        SayGone( r.socket );
    }
    for ( int i = 0; i < m_numSlots; i++ )
    {
        const Session & s = m_sessions[i];
        if ( s.state == SessionState::Playing && Quiet( s ) && s.deadline - GATEWAY_IDLE_TIME > m_now - GATEWAY_QUIET - GATEWAY_SAY_GONE )
        {
            SayGone( s.socket );
        }
    }
    SendUp();
}

void GatewayCore::SayGone( int socket )
{
    if ( m_bundleOpen && m_upBytes + SERVER_BUNDLE_RECORD_BYTES > m_up.capacity )
    {
        SendUp();
    }
    if ( !m_bundleOpen )
    {
        if ( !packet_io_begin( m_io, PacketIoChannelName_Game, PACKET_IO_NO_OWNER, &m_up ) )
        {
            return;                                             // the next sweep says it
        }
        m_bundleOpen = true;
        m_upBytes = 0;
        m_upArrived = m_now;
    }
    server_bundle_write_record( m_up.data + m_upBytes, socket, 0 );
    m_upBytes += SERVER_BUNDLE_RECORD_BYTES;
    Count( GatewayCounter::UpGone );
}

void GatewayCore::SendUp()
{
    if ( m_bundleOpen )
    {
        // from each bundle socket in turn, so that they spread over the server's receive queues

        const int socket = m_config.sockets + m_bundleSocket;
        m_bundleSocket = ( m_bundleSocket + 1 ) % SERVER_BUNDLE_SOCKETS;
        packet_io_commit_game( m_io, &m_up, socket, m_upBytes, m_upBytes, m_upArrived );
        m_bundleOpen = false;
        return;
    }
    if ( m_upSlot < 0 )
    {
        return;
    }
    packet_io_commit_game( m_io, &m_up, m_sessions[m_upSlot].socket, m_upBytes, m_upSegment, m_upArrived );
    m_upSlot = -1;
}

// The gateway speaks first, on each core's first bundle socket, and the server answers

#define HELLO_ASK           ( INT64_C( 1000000000 ) / 4 )
#define HELLO_CONFIRMED     INT64_C( 1000000000 )

void GatewayCore::SayHello()
{
#if !defined( GATEWAY_MUTATE_NEVER_LOST )           // gateway/test/trace_bundle_hello.sh
    if ( m_confirmed && m_now - m_serverHeard >= SERVER_BUNDLE_LOST_SECONDS * INT64_C( 1000000000 ) )
    {
        LoseServer();
    }
#endif // #if !defined( GATEWAY_MUTATE_NEVER_LOST )
    if ( m_now < m_helloDue )
    {
        return;
    }
    m_helloDue = m_now + ( m_confirmed ? HELLO_CONFIRMED : HELLO_ASK );
    PacketIoTrain train;
    if ( !packet_io_begin( m_io, PacketIoChannelName_Game, PACKET_IO_NO_OWNER, &train ) )
    {
        return;
    }
    ServerBundleHello hello;
    hello.run = m_config.bundles;
    hello.heard = m_serverRun;
    const int bytes = server_bundle_write_hello( train.data, hello );
    packet_io_commit_game( m_io, &train, m_config.sockets, bytes, bytes, m_now );
}

void GatewayCore::HeardHello( const ServerBundleHello & hello )
{
    Count( GatewayCounter::BundleHellos );
    m_serverRun = hello.run;
    if ( !server_bundle_confirms( hello, m_config.bundles ) )
    {
        LoseServer();
        return;
    }
    m_serverHeard = m_now;
    if ( m_confirmed )
    {
        return;
    }
    m_confirmed = true;
    m_helloDue = m_now + HELLO_CONFIRMED;
    Count( GatewayCounter::BundleConfirmed );
}

// Nobody is dropped for it. If the server is gone each player's own socket will say so at the next input

void GatewayCore::LoseServer()
{
    if ( !m_confirmed )
    {
        return;
    }
    m_confirmed = false;
    m_helloDue = m_now;
    Count( GatewayCounter::BundleLost );
}

static int datagrams_in( const PacketIoRun & run )
{
    return run.bytes > 0 ? ( run.bytes + run.segment_bytes - 1 ) / run.segment_bytes : 1;
}

// A train is packets of one size and one shorter at its end, so they go largest first: sizes that are alike
// meet. Within a tick the order means nothing to the game, whose packets are numbered and may overtake
// each other on any path

static void largest_first( PlayerDatagram * datagrams, int count )
{
    for ( int i = 1; i < count; i++ )
    {
        const PlayerDatagram one = datagrams[i];
        int j = i;
        for ( ; j > 0 && datagrams[j - 1].bytes < one.bytes; j-- )
        {
            datagrams[j] = datagrams[j - 1];
        }
        datagrams[j] = one;
    }
}

// what came together for one player leaves in as few trains as its sizes allow

void GatewayCore::SendDown( int slot, PlayerDatagram * datagrams, int count, int64_t arrived )
{
    const Session & s = m_sessions[slot];
    largest_first( datagrams, count );

    int sent = 0;
    while ( sent < count )
    {
        PacketIoTrain train;
        if ( !packet_io_begin( m_io, PacketIoChannelName_Public, s.seat, &train ) )
        {
            Count( GatewayCounter::DownDropShare, (uint64_t) ( count - sent ) );
            Suffered();
            break;
        }
        QuicPackets packets;
        const int taken = m_quic->Seal( s.connection, datagrams + sent, count - sent, train.data, train.capacity, &packets );
        if ( taken <= 0 )
        {
            // this one cannot go: too large for the client's path, perhaps. Those behind it may

            packet_io_abort( m_io, &train );
            Count( GatewayCounter::DownDropQuic );
            sent++;
            continue;
        }
        uint64_t bytes = 0;
        for ( int i = 0; i < taken; i++ )
        {
            bytes += (uint64_t) datagrams[sent + i].bytes;
        }
        sent += taken;
        if ( !packet_io_commit( m_io, &train, packets.to, packets.bytes, packets.segment_bytes, arrived ) )
        {
            Count( GatewayCounter::DownDropQuic, (uint64_t) taken );
            continue;
        }
        Count( GatewayCounter::DownTrains );
        Count( GatewayCounter::DownDatagrams, (uint64_t) taken );
        Count( GatewayCounter::DownBytes, bytes );
    }
}

// for one player, as it came from the game

void GatewayCore::Down( int slot, PlayerDatagram * datagrams, int count, int64_t arrived )
{
    for ( int i = 0; i < count; i++ )
    {
        if ( !gateway_for_player( datagrams[i].data, datagrams[i].bytes ) )
        {
            continue;
        }
        m_sessions[slot].kept = m_now + GATEWAY_LAST_ANSWER;
        m_sessions[slot].taken = true;
    }
    if ( !m_config.spread )
    {
        SendDown( slot, datagrams, count, arrived );
        return;
    }
    if ( !count )
    {
        return;
    }
    const int seat = m_sessions[slot].seat;
    Line * line = &m_lines[seat];
    m_seatSlot[seat] = slot;

    int now = 0;
    if ( line->count == 0 )
    {
        now = std::min( count, m_config.spread );
        SendDown( slot, datagrams, now, arrived );
    }
    InLine * places = m_inLine + (size_t) seat * GATEWAY_LINE;
    for ( int i = now; i < count; i++ )
    {
        if ( line->count == GATEWAY_LINE )
        {
            Count( GatewayCounter::DownDropLine, (uint64_t) ( count - i ) );
            Suffered();
            break;
        }
        InLine * place = &places[( line->first + line->count++ ) % GATEWAY_LINE];
        place->arrived = arrived;
        place->bytes = datagrams[i].bytes;
        memcpy( place->data, datagrams[i].data, (size_t) datagrams[i].bytes );
    }
    if ( line->count && !line->listed )
    {
        line->listed = true;
        m_listed[m_numListed++] = seat;
        if ( m_spreadDue == INT64_MAX )
        {
            m_spreadDue = m_now + m_config.round;
        }
    }
}

// Each round, a few for each player in turn. Late, it goes round as often as it missed

void GatewayCore::Spread()
{
    for ( ; m_now >= m_spreadDue; m_spreadDue += m_config.round )
    {
        for ( int i = m_numListed - 1; i >= 0; i-- )
        {
            const int seat = m_listed[i];
            Line * line = &m_lines[seat];
            PlayerDatagram datagrams[PACKET_IO_MAX_TRAIN_PACKETS];
            int64_t arrived = 0;
            int count = 0;
            const int places = std::min( line->count, m_config.spread );
            for ( int j = 0; j < places; j++ )
            {
                const InLine & place = m_inLine[(size_t) seat * GATEWAY_LINE + (size_t) ( ( line->first + j ) % GATEWAY_LINE )];
                if ( !Fresh( place.arrived, 1 ) )
                {
                    continue;
                }
                if ( !count )
                {
                    arrived = place.arrived;
                }
                datagrams[count++] = { place.data, place.bytes };
            }
            if ( count )
            {
                SendDown( m_seatSlot[seat], datagrams, count, arrived );
            }
            line->first = ( line->first + places ) % GATEWAY_LINE;
            line->count -= places;
            if ( line->count == 0 )
            {
                line->listed = false;
                m_listed[i] = m_listed[--m_numListed];
            }
        }
        if ( m_numListed == 0 )
        {
            m_spreadDue = INT64_MAX;
            break;
        }
    }
}

bool GatewayCore::Fresh( int64_t arrived, int datagrams )
{
    if ( m_now - arrived <= GATEWAY_MAX_AGE )
    {
        return true;
    }
    Count( GatewayCounter::DownDropOld, (uint64_t) datagrams );
    Suffered();
    return false;
}

// all that this update has from one player's own socket

void GatewayCore::FromGame( const PacketIoRun * runs, int count )
{
    const int slot = m_socketSlot[runs[0].socket];
    PlayerDatagram datagrams[PACKET_IO_MAX_TRAIN_PACKETS];
    int waiting = 0;
    int64_t oldest = 0;

    for ( int i = 0; i < count; i++ )
    {
        const PacketIoRun & run = runs[i];
        const int64_t arrived = Arrived( run.arrived );
        if ( slot < 0 || m_socketSlot[run.socket] < 0 )
        {
            Count( GatewayCounter::DownDropNotPlaying, (uint64_t) datagrams_in( run ) );
            continue;
        }
        if ( run.bytes <= 0 || run.segment_bytes > GATEWAY_MAX_DATAGRAM_BYTES )
        {
            Down( slot, datagrams, waiting, oldest );
            waiting = 0;
            Close( slot, run.bytes < 0 ? GatewayCounter::EndedGame : GatewayCounter::EndedSize, 1 );
            continue;
        }
        if ( !Fresh( arrived, datagrams_in( run ) ) )
        {
            continue;
        }

        Count( GatewayCounter::DownRuns );
        for ( int at = 0; at < run.bytes; at += run.segment_bytes )
        {
            if ( waiting == PACKET_IO_MAX_TRAIN_PACKETS )
            {
                Down( slot, datagrams, waiting, oldest );
                waiting = 0;
            }
            if ( waiting == 0 )
            {
                oldest = arrived;
            }
            datagrams[waiting++] = { run.data + at, std::min( run.segment_bytes, run.bytes - at ) };
        }
    }
    if ( waiting )
    {
        Down( slot, datagrams, waiting, oldest );
    }
}

// one datagram with packets for several players

void GatewayCore::FromBundle( const PacketIoRun & run )
{
    if ( run.bytes <= 0 )
    {
        // Nobody at the game server's port, or somebody without bundles. Plain packets from now on, and if nobody
        // is there each player's own socket hears it at his next input: they learn it now, and come back

        if ( run.bytes == -ECONNREFUSED )
        {
            LoseServer();
        }
        return;
    }

    ServerBundleHello hello;
    if ( server_bundle_read_hello( run.data, run.bytes, &hello ) )
    {
        HeardHello( hello );
        return;
    }

    int at = 0;
    int next;
    const uint8_t * packet;
    int bytes;

    const int64_t arrived = Arrived( run.arrived );
    if ( m_now - arrived > GATEWAY_MAX_AGE )
    {
        int packets = 0;
        while ( server_bundle_read( run.data, run.bytes, &at, &next, &packet, &bytes ) )
        {
            packets++;
        }
        Fresh( arrived, packets );
        return;
    }
    Count( GatewayCounter::DownRuns );

    PlayerDatagram datagrams[PACKET_IO_MAX_TRAIN_PACKETS];
    int waiting = 0;
    int player = -1;
    const auto send = [&]()
    {
        const int slot = player >= 0 && player < m_config.sockets ? m_socketSlot[player] : -1;
        if ( slot < 0 )
        {
            Count( GatewayCounter::DownDropNotPlaying, (uint64_t) waiting );
        }
        else
        {
            Down( slot, datagrams, waiting, arrived );
        }
        waiting = 0;
    };

    while ( server_bundle_read( run.data, run.bytes, &at, &next, &packet, &bytes ) )
    {
        if ( waiting && ( next != player || waiting == PACKET_IO_MAX_TRAIN_PACKETS ) )
        {
            send();
        }
        player = next;
        if ( bytes < 1 || bytes > GATEWAY_MAX_DATAGRAM_BYTES )
        {
            Count( GatewayCounter::DownDropBundle );
            continue;
        }
        datagrams[waiting++] = { packet, bytes };
    }
    if ( waiting )
    {
        send();
    }
    if ( at != run.bytes )
    {
        Count( GatewayCounter::DownDropBundle );
    }
}

bool GatewayCore::Update( int64_t max_wait )
{
    const int64_t due = std::min( { m_quicDue, m_sweepDue, m_spreadDue } );
    Tell();

    PacketIoBatch batch;
    const bool ok = packet_io_update( m_io, std::clamp<int64_t>( due - m_now, 0, max_wait ), m_now - GATEWAY_MAX_AGE, &batch );
    Tell();

    m_updates++;
    if ( batch.num_datagrams )
    {
        m_quic->Receive( batch.datagrams, batch.num_datagrams, m_now );
    }
    SendUp();

    for ( int i = 0; i < batch.num_runs; )
    {
        const int first = i;
        if ( batch.runs[i].socket >= m_config.sockets )
        {
            FromBundle( batch.runs[i++] );
            continue;
        }
        while ( i < batch.num_runs && batch.runs[i].socket == batch.runs[first].socket )
        {
            i++;
        }
        FromGame( batch.runs + first, i - first );
    }

    Spread();
    if ( m_config.bundles )
    {
        SayHello();
    }
    if ( m_now >= m_sweepDue )
    {
        Sweep();
        m_sweepDue = m_now + GATEWAY_SWEEP;
    }
    m_quicDue = m_now + m_quic->Update( m_now );

    m_counters[(int) GatewayCounter::Hello].store( (uint64_t) m_hellos, std::memory_order_relaxed );
    m_counters[(int) GatewayCounter::Playing].store( (uint64_t) m_playing, std::memory_order_relaxed );
    return ok;
}
