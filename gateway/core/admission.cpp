/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The places of an address, and who makes room there: proofs/tla/GatewayPlaces.tla

#include "admission.h"

#include <algorithm>
#include <stdio.h>
#include <string.h>

static const int64_t Second = 1000000000;

static int hex_digit( char c )
{
    if ( c >= '0' && c <= '9' )
    {
        return c - '0';
    }
    if ( c >= 'a' && c <= 'f' )
    {
        return c - 'a' + 10;
    }
    return -1;
}

bool transport_handle_read( const char * text, size_t length, TransportHandle * handle )
{
    if ( length != 32 )
    {
        return false;
    }
    uint64_t half[2] = {};
    for ( size_t i = 0; i < 32; i++ )
    {
        const int digit = hex_digit( text[i] );
        if ( digit < 0 )
        {
            return false;
        }
        half[i / 16] = half[i / 16] << 4 | (uint64_t) digit;
    }
    *handle = { half[0], half[1] };
    return true;
}

bool transport_handle_from_query( const char * query, size_t length, TransportHandle * handle )
{
    return length == 38 && memcmp( query, "group=", 6 ) == 0 && transport_handle_read( query + 6, 32, handle );
}

// ------------------------------------------------------------------------------------------------
// the grant's JSON, as Go's encoding/json reads it into the grant's types

namespace
{

    struct Reader
    {
        const char * at;
        const char * end;

        void Space()
        {
            while ( at != end && ( *at == ' ' || *at == '\t' || *at == '\r' || *at == '\n' ) )
            {
                at++;
            }
        }

        bool Take( char c )
        {
            Space();
            if ( at == end || *at != c )
            {
                return false;
            }
            at++;
            return true;
        }

        bool Hex4( unsigned * value )
        {
            if ( end - at < 4 )
            {
                return false;
            }
            *value = 0;
            for ( int i = 0; i < 4; i++, at++ )
            {
                const char c = *at >= 'A' && *at <= 'F' ? (char) ( *at + 32 ) : *at;
                const int digit = hex_digit( c );
                if ( digit < 0 )
                {
                    return false;
                }
                *value = *value << 4 | (unsigned) digit;
            }
            return true;
        }

    // Every string of a good grant is ASCII and short. Anything else in one, however well formed, cannot
    // match what it is compared with, so it is refused here

        bool String( char * text, size_t capacity, size_t * length )
        {
            if ( !Take( '"' ) )
            {
                return false;
            }
            size_t n = 0;
            while ( at != end && *at != '"' )
            {
                unsigned c = (unsigned char) *at++;
                if ( c < 0x20 )
                {
                    return false;
                }
                if ( c == '\\' )
                {
                    if ( at == end )
                    {
                        return false;
                    }
                    switch ( *at++ )
                    {
                        case '"':  c = '"'; break;
                        case '\\': c = '\\'; break;
                        case '/':  c = '/'; break;
                        case 'b':  c = '\b'; break;
                        case 'f':  c = '\f'; break;
                        case 'n':  c = '\n'; break;
                        case 'r':  c = '\r'; break;
                        case 't':  c = '\t'; break;
                        case 'u':
                            if ( !Hex4( &c ) )
                            {
                                return false;
                            }
                            break;
                        default: return false;
                    }
                }
                if ( c >= 0x80 || n == capacity )
                {
                    return false;
                }
                text[n++] = (char) c;
            }
            *length = n;
            return Take( '"' );
        }

    // a whole number. A fraction or an exponent is not one, whatever its value

        bool Integer( int64_t * value )
        {
            Space();
            const bool negative = at != end && *at == '-';
            if ( negative )
            {
                at++;
            }
            if ( at == end || *at < '0' || *at > '9' )
            {
                return false;
            }
            if ( *at == '0' && end - at > 1 && at[1] >= '0' && at[1] <= '9' )
            {
                return false;
            }
            int64_t result = 0;
            for ( ; at != end && *at >= '0' && *at <= '9'; at++ )
            {
                if ( result > ( INT64_MAX - ( *at - '0' ) ) / 10 )
                {
                    return false;
                }
                result = result * 10 + ( *at - '0' );
            }
            if ( at != end && ( *at == '.' || *at == 'e' || *at == 'E' ) )
            {
                return false;
            }
            *value = negative ? -result : result;
            return true;
        }
    };

} // namespace

bool grant_read( const char * body, size_t bytes, const char * server, Grant * grant )
{
    static const char * const names[] = { "wt", "multi", "single", "http", "expires", "server" };
    TransportHandle * const handles[] = { &grant->handles.wt, &grant->handles.multi, &grant->handles.single, &grant->handles.http };

    if ( bytes > ADMISSION_MAX_BODY_BYTES )
    {
        return false;
    }

    Reader reader = { body, body + bytes };
    unsigned seen = 0;

    if ( !reader.Take( '{' ) )
    {
        return false;
    }
    do
    {
        char text[64];
        size_t length;
        if ( !reader.String( text, sizeof( text ), &length ) || !reader.Take( ':' ) )
        {
            return false;
        }
        int field = 0;
        while ( field < 6 && !( strlen( names[field] ) == length && memcmp( names[field], text, length ) == 0 ) )
        {
            field++;
        }
        if ( field == 6 || ( seen & 1u << field ) )
        {
            return false;
        }
        seen |= 1u << field;

        if ( field == 4 )
        {
            if ( !reader.Integer( &grant->expires ) )
            {
                return false;
            }
            continue;
        }
        if ( !reader.String( text, sizeof( text ), &length ) )
        {
            return false;
        }
        if ( field < 4 ? !transport_handle_read( text, length, handles[field] ) : length != strlen( server ) || memcmp( text, server, length ) != 0 )
        {
            return false;
        }
    } while ( reader.Take( ',' ) );

    if ( !reader.Take( '}' ) || seen != 0x3F )
    {
        return false;
    }
    reader.Space();
    if ( reader.at != reader.end )
    {
        return false;
    }

    for ( int i = 0; i < 4; i++ )
    {
        for ( int j = 0; j < i; j++ )
        {
            if ( *handles[i] == *handles[j] )
            {
                return false;
            }
        }
    }
    return true;
}

// ------------------------------------------------------------------------------------------------

Admission::Admission( int players, const char * server ) : m_limit( 4 * ADMISSION_WAVES * players ), m_players( players )
{
    m_handles = new TransportHandle[(size_t) m_limit];
    m_expires = new int64_t[(size_t) m_limit];
    m_entries = new Entry[(size_t) m_limit];
    m_groups = new Group[(size_t) players];
    int places = 1;
    while ( places < 4 * m_limit )
    {
        places *= 2;
    }
    m_index = new int[(size_t) places];
    m_indexMask = places - 1;
    std::fill( m_index, m_index + places, -1 );
    snprintf( m_server, sizeof( m_server ), "%s", server );
}

Admission::~Admission()
{
    delete[] m_handles;
    delete[] m_expires;
    delete[] m_entries;
    delete[] m_groups;
    delete[] m_index;
}

// Handles are hashes that only the backend can add, so their own bits spread them

int Admission::Place( const TransportHandle & handle ) const
{
    return (int) ( ( ( handle.high ^ handle.low ) * 0x9E3779B97F4A7C15ull ) >> 32 ) & m_indexMask;
}

int Admission::Find( const TransportHandle & handle ) const
{
    for ( int place = Place( handle ); m_index[place] >= 0; place = ( place + 1 ) & m_indexMask )
    {
        if ( m_handles[m_index[place]] == handle )
        {
            return m_index[place];
        }
    }
    return -1;
}

int Admission::FindGroup( const TransportHandle & handle ) const
{
    for ( int i = 0; i < m_numGroups; i++ )
    {
        if ( m_groups[i].handle == handle )
        {
            return i;
        }
    }
    return -1;
}

void Admission::Remove( int index )
{
    int hole = Place( m_handles[index] );
    while ( m_index[hole] != index )
    {
        hole = ( hole + 1 ) & m_indexMask;
    }

    // what stands behind the hole moves up into it, if that is no further from its place

    for ( int place = ( hole + 1 ) & m_indexMask; m_index[place] >= 0; place = ( place + 1 ) & m_indexMask )
    {
        const int home = Place( m_handles[m_index[place]] );
        if ( ( ( place - home ) & m_indexMask ) >= ( ( place - hole ) & m_indexMask ) )
        {
            m_index[hole] = m_index[place];
            hole = place;
        }
    }
    m_index[hole] = -1;

    // and the last entry takes this one's

    const int last = --m_count;
    if ( last == index )
    {
        return;
    }
    int place = Place( m_handles[last] );
    while ( m_index[place] != last )
    {
        place = ( place + 1 ) & m_indexMask;
    }
    m_index[place] = index;
    m_handles[index] = m_handles[last];
    m_expires[index] = m_expires[last];
    m_entries[index] = m_entries[last];
}

void Admission::Add( const TransportHandle & handle, const GrantHandles & bundle, int64_t expires, Transport transport, int count )
{
    const uint64_t lanes = count == 64 ? ~0ull : ( 1ull << count ) - 1;
    m_handles[m_count] = handle;
    m_expires[m_count] = expires;
    m_entries[m_count] = { bundle, lanes, count, transport };
    int place = Place( handle );
    while ( m_index[place] >= 0 )
    {
        place = ( place + 1 ) & m_indexMask;
    }
    m_index[place] = m_count++;
}

int Admission::Install( const char * body, size_t bytes, int64_t now )
{
    Grant grant;
    if ( m_server[0] == 0 || !grant_read( body, bytes, m_server, &grant ) )
    {
        return 400;
    }
    const int64_t seconds = now / Second;
    if ( grant.expires <= seconds || grant.expires > seconds + ADMISSION_GRANT_SECONDS )
    {
        return 400;
    }
    return Install( grant.handles, ADMISSION_WS_LANES, now, grant.expires * Second );
}

int Admission::Install( const GrantHandles & handles, int lanes, int64_t now, int64_t expires )
{
    const std::lock_guard<std::mutex> lock( m_mutex );

    // Expired entries go in batches. A full table only needs another look once a deadline passes. Admit
    // always checks the one deadline

    if ( now >= m_sweep || ( m_count + 4 > m_limit && now >= m_earliest ) )
    {
        m_earliest = INT64_MIN;
        for ( int i = 0; i < m_count; )
        {
            const int64_t deadline = m_expires[i];
            if ( now >= deadline && FindGroup( m_handles[i] ) < 0 )
            {
                Remove( i );
                continue;
            }
            if ( now < deadline && ( m_earliest == INT64_MIN || deadline < m_earliest ) )
            {
                m_earliest = deadline;
            }
            i++;
        }
        m_sweep = now + Second;
    }

    // a handle may be used again between sweeps, but only after its own deadline

    const TransportHandle ids[] = { handles.wt, handles.multi, handles.single, handles.http };
    for ( const TransportHandle & id : ids )
    {
        const int index = Find( id );
        if ( index >= 0 && now >= m_expires[index] )
        {
            Remove( index );
        }
    }

    // A retry is told the grant is in, without changing its deadline or what has been spent of it

    const int prior = Find( handles.wt );
    if ( prior >= 0 && m_entries[prior].bundle == handles && m_expires[prior] == expires )
    {
        return 204;
    }

    for ( const TransportHandle & id : ids )
    {
        if ( Find( id ) >= 0 || FindGroup( id ) >= 0 )
        {
            return 409;
        }
    }

    const int entries = lanes == 1 ? 3 : 4;         // with one lane, both WebSocket choices are one handle
    if ( m_count + entries > m_limit )
    {
        return 503;
    }

    if ( m_earliest == INT64_MIN || expires < m_earliest )
    {
        m_earliest = expires;
    }

    Add( handles.wt, handles, expires, Transport::WebTransport, 1 );
    Add( handles.multi, handles, expires, Transport::WebSocket, lanes );
    if ( lanes > 1 )
    {
        Add( handles.single, handles, expires, Transport::WebSocket, 1 );
    }
    Add( handles.http, handles, expires, Transport::Http, 1 );
    return 204;
}

bool Admission::Admit( const TransportHandle & handle, Transport transport, int count, int lane, int64_t now )
{
    return Ask( handle, transport, count, lane, now, true );
}

bool Admission::Check( const TransportHandle & handle, Transport transport, int count, int lane, int64_t now )
{
    return Ask( handle, transport, count, lane, now, false );
}

bool Admission::Ask( const TransportHandle & handle, Transport transport, int count, int lane, int64_t now, bool spend )
{
    const std::lock_guard<std::mutex> lock( m_mutex );

    const int index = Find( handle );
    if ( index < 0 )
    {
        return false;
    }
    Entry * entry = &m_entries[index];
    if ( entry->transport != transport || count != entry->count || lane < 0 || lane >= count )
    {
        return false;
    }
    // A browser opens its lanes a few at a time, and on a long path the last come after the deadline. The
    // first lane met it for the whole group

    if ( FindGroup( handle ) < 0 && now >= m_expires[index] )
    {
        Remove( index );
        return false;
    }
    const uint64_t bit = 1ull << lane;
    if ( ( entry->remaining & bit ) == 0 )
    {
        return false;
    }
    if ( spend )
    {
        entry->remaining &= ~bit;
    }
    return true;
}

bool Admission::OpenGroup( const TransportHandle & handle, int lanes )
{
    const std::lock_guard<std::mutex> lock( m_mutex );
    if ( m_numGroups == m_players || FindGroup( handle ) >= 0 )
    {
        return false;
    }
    m_groups[m_numGroups++] = { handle, lanes };
    return true;
}

// a closed group also spends any lanes that never connected

void Admission::CloseGroup( const TransportHandle & handle )
{
    const std::lock_guard<std::mutex> lock( m_mutex );
    const int group = FindGroup( handle );
    if ( group >= 0 )
    {
        m_groups[group] = m_groups[--m_numGroups];
    }
    const int index = Find( handle );
    if ( index >= 0 )
    {
        m_entries[index].remaining = 0;
    }
}

Admission::Neighbours * Admission::From( uint64_t address )
{
    for ( Neighbours & from : m_from )
    {
        if ( from.address == address )
        {
            return &from;
        }
    }
    m_from.push_back( { address, 0, 0 } );
    return &m_from.back();
}

void Admission::Forget( Neighbours * from )
{
    if ( from->players == 0 && from->hellos == 0 )
    {
        *from = m_from.back();
        m_from.pop_back();
    }
}

AdmissionPlace Admission::TakePlace( uint64_t address, int most, bool room )
{
    const std::lock_guard<std::mutex> lock( m_mutex );
    Neighbours * from = From( address );
    const AdmissionPlace place = from->players >= most            ? AdmissionPlace::Address
                                 : !room || m_places == m_players ? AdmissionPlace::Full
                                                                  : AdmissionPlace::Taken;
    if ( place == AdmissionPlace::Taken )
    {
        from->players++;
        m_places++;
    }
    Forget( from );
    return place;
}

void Admission::GivePlace( uint64_t address )
{
    const std::lock_guard<std::mutex> lock( m_mutex );
    Neighbours * from = From( address );
    from->players--;
    m_places--;
    Forget( from );
}

bool Admission::TakeHello( uint64_t address, int most )
{
    const std::lock_guard<std::mutex> lock( m_mutex );
    Neighbours * from = From( address );
    const bool may = from->hellos < most;
    from->hellos += may;
    Forget( from );
    return may;
}

void Admission::GiveHello( uint64_t address )
{
    const std::lock_guard<std::mutex> lock( m_mutex );
    Neighbours * from = From( address );
    from->hellos--;
    Forget( from );
}

int Admission::Hellos( uint64_t address )
{
    const std::lock_guard<std::mutex> lock( m_mutex );
    for ( const Neighbours & from : m_from )
    {
        if ( from.address == address )
        {
            return from.hellos;
        }
    }
    return 0;
}

void Admission::WantNeighbour( uint64_t address, int64_t now )
{
    const std::lock_guard<std::mutex> lock( m_mutex );
    Wish * place = nullptr;
    for ( Wish & wish : m_wishes )
    {
        if ( wish.at && wish.address == address )
        {
            place = &wish;
            break;
        }
        if ( !place && ( !wish.at || now - wish.at > ADMISSION_WISH_TIME ) )
        {
            place = &wish;
        }
    }
    if ( place )                            // or he asks again shortly
    {
        *place = { address, now };
        m_wished = now;
    }
}

int Admission::NeighboursWanted( uint64_t * addresses, int64_t now )
{
    if ( const int64_t wished = m_wished; !wished || now - wished > ADMISSION_WISH_TIME )
    {
        return 0;
    }
    const std::lock_guard<std::mutex> lock( m_mutex );
    int count = 0;
    for ( const Wish & wish : m_wishes )
    {
        if ( wish.at && now - wish.at <= ADMISSION_WISH_TIME )
        {
            addresses[count++] = wish.address;
        }
    }
    return count;
}

bool Admission::MeetNeighbour( uint64_t address )
{
    const std::lock_guard<std::mutex> lock( m_mutex );
    for ( Wish & wish : m_wishes )
    {
        if ( wish.at && wish.address == address )
        {
            wish.at = 0;
            return true;
        }
    }
    return false;
}

void Admission::WantPeriod( int64_t now )
{
    const int64_t period = now / 100000000;
    if ( period == m_wantPeriod )
    {
        return;
    }
    m_wantsBefore = period == m_wantPeriod + 1 ? m_wants : 0;
    m_wants = 0;
    m_wantPeriod = period;
}

void Admission::WantPlace( int64_t now )
{
    const std::lock_guard<std::mutex> lock( m_mutex );
    WantPeriod( now );
    m_wants++;
}

int Admission::WantedPlaces( int64_t now, int available )
{
    const std::lock_guard<std::mutex> lock( m_mutex );
    WantPeriod( now );
    const int wanted = m_wants > m_wantsBefore ? m_wants : m_wantsBefore;
    const int given = wanted < available ? wanted : available;
    m_wants = m_wants > given ? m_wants - given : 0;
    m_wantsBefore = m_wantsBefore > given ? m_wantsBefore - given : 0;
    return given;
}

int Admission::Strangers( int change )
{
    const std::lock_guard<std::mutex> lock( m_mutex );
    m_strangers += change;
    return m_strangers;
}

int Admission::Players()
{
    const std::lock_guard<std::mutex> lock( m_mutex );
    return m_places;
}
