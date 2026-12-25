/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_GATEWAY_CORE_ADMISSION_H
#define ROCKETNET_GATEWAY_CORE_ADMISSION_H

#include <atomic>
#include <mutex>
#include <stddef.h>
#include <stdint.h>
#include <vector>

/*
    Who may play. The backend installs a grant for each player it sends here: four transport handles,
    one for each way a browser can connect, each good for one attempt before the grant's deadline. A
    connection names its handle, and spends it.

    This is gateway/door/grant.go and admission.go in C++: the same bytes give the
    same answers, but that a player the
    gateway has no place for keeps the grant here (Check). gateway/test/admission_cases.txt is replayed against both. What is not here: the
    development issuer, and what HTTPS itself refuses (the method, the content type, the certificate).

    When the game server restarts, everybody comes back at once, each with a new grant while the old one has
    not expired, and some try more than once. If in doubt, let them play: the table has room for every player
    ADMISSION_WAVES times over. That weakens nothing. Only the backend can add to it, and each grant is still
    good for one attempt before its own deadline.

    There is one for the whole gateway, because a grant arrives before anybody knows which core its player
    will land on. It is behind a lock, held for some microseconds, and used only by grants and joins:
    nothing that relays a packet comes here.
*/

#define ADMISSION_MAX_BODY_BYTES        1024
#define ADMISSION_GRANT_SECONDS         30          // the longest a grant may live
#define ADMISSION_WS_LANES              64
#define ADMISSION_WAVES                 4           // whole gateways of players that may hold a grant at once

struct TransportHandle
{
    uint64_t high, low;
    bool operator==( const TransportHandle & ) const = default;
};

struct GrantHandles
{
    TransportHandle wt, multi, single, http;
    bool operator==( const GrantHandles & ) const = default;
};

struct Grant
{
    GrantHandles handles;
    int64_t expires;                        // Unix seconds
};

enum class Transport : uint8_t
{
    WebTransport,
    WebSocket,
    Http,
};

// 32 lower case hexadecimal digits

bool transport_handle_read( const char * text, size_t length, TransportHandle * handle );

// The query of a WebTransport or HTTP request: exactly group= and a handle

bool transport_handle_from_query( const char * query, size_t length, TransportHandle * handle );

// The body of PUT /grant: one JSON object with wt, multi, single, http, expires and server, each once,
// and nothing else. server must be the one this gateway plays for

bool grant_read( const char * body, size_t bytes, const char * server, Grant * grant );

// What became of a wish for a place among the players

enum class AdmissionPlace : uint8_t
{
    Taken,
    Full,                                   // the gateway is
    Address,                                // this address has all that one may have
};

#define ADMISSION_WISHES                64          // addresses that wait at once for a neighbour to give way
#define ADMISSION_WISH_TIME             200000000ll // two sweeps of a core

class Admission
{
public:

    Admission( int players, const char * server );
    ~Admission();
    Admission( const Admission & ) = delete;
    Admission & operator=( const Admission & ) = delete;

    // PUT /grant. now is CLOCK_REALTIME in nanoseconds. Returns the HTTP status: 204 installed, or already
    // was; 400 for a bad body or deadline; 409 for a handle in use; 503 when full

    int Install( const char * body, size_t bytes, int64_t now );
    int Install( const GrantHandles & handles, int lanes, int64_t now, int64_t expires );

    // spends one attempt. false: unknown, spent, late or not for this transport

    // Check is the same question and spends nothing

    bool Check( const TransportHandle & handle, Transport transport, int count, int lane, int64_t now );
    bool Admit( const TransportHandle & handle, Transport transport, int count, int lane, int64_t now );

    // A group is a player on WebSockets or HTTP, whose lanes and polls find each other by handle. While it is
    // open its handles cannot be granted again, and an HTTP group's handle admits its next polls

    bool OpenGroup( const TransportHandle & handle, int lanes );
    void CloseGroup( const TransportHandle & handle );

    // The players this gateway carries, over all cores, and those of one address, whom a core counts whether or not they
    // say anything: who could be silent and not counted would have as many places as he likes. room: the core has a seat

    AdmissionPlace TakePlace( uint64_t address, int most, bool room );
    void GivePlace( uint64_t address );
    int Players();

    // An address's connections that have not joined, over all cores

    bool TakeHello( uint64_t address, int most );
    void GiveHello( uint64_t address );
    int Hellos( uint64_t address );

    // Somebody waits for a place, said each tenth of a second while he does. A silent player on any core may give
    // way: a core that has some says how many, and is told how many are wanted. now is the steady clock's

    void WantPlace( int64_t now );
    int WantedPlaces( int64_t now, int available );

    // Somebody waits at an address that has all its places. One of its own silent players may give way to him, on any core,
    // and nobody else. NeighboursWanted: the addresses, at most ADMISSION_WISHES. MeetNeighbour: true for the one core that
    // now has to end one

    void WantNeighbour( uint64_t address, int64_t now );
    int NeighboursWanted( uint64_t * addresses, int64_t now );
    bool MeetNeighbour( uint64_t address );

    // How many on all cores have had time to be taken by the game and were not. A core says by how much its own number changed

    int Strangers( int change );

private:

    void WantPeriod( int64_t now );

    struct Entry
    {
        GrantHandles bundle;
        uint64_t remaining;                 // a bit for each lane not yet used
        int count;
        Transport transport;
    };

    struct Neighbours                       // all who come from one address
    {
        uint64_t address;
        int players;
        int hellos;
    };

    struct Wish
    {
        uint64_t address;
        int64_t at;                         // 0: none
    };

    struct Group
    {
        TransportHandle handle;
        int lanes;
    };

    bool Ask( const TransportHandle & handle, Transport transport, int count, int lane, int64_t now, bool spend );
    Neighbours * From( uint64_t address );
    void Forget( Neighbours * from );
    int Place( const TransportHandle & handle ) const;
    int Find( const TransportHandle & handle ) const;
    int FindGroup( const TransportHandle & handle ) const;
    void Remove( int index );
    void Add( const TransportHandle & handle, const GrantHandles & bundle, int64_t expires, Transport transport, int count );

    std::mutex m_mutex;
    int m_limit;                            // entries
    int m_players;
    int m_places = 0;                       // taken
    int m_strangers = 0;
    int64_t m_wantPeriod = 0;               // the tenth of a second it is
    int m_wants = 0, m_wantsBefore = 0;     // in it, and in the one before
    std::vector<Neighbours> m_from;         // no more than there are connections
    Wish m_wishes[ADMISSION_WISHES] = {};
    std::atomic<int64_t> m_wished = 0;      // when somebody last wished, so that a sweep need not ask
    int m_count = 0;
    int m_numGroups = 0;
    int64_t m_sweep = INT64_MIN;            // when to look for expired entries again
    int64_t m_earliest = INT64_MIN;         // the first deadline of those there. INT64_MIN: none
    TransportHandle * m_handles;            // apart from the entries, so that a look at all of them reads little
    int64_t * m_expires;
    int * m_index;                          // open addressing over the handles, at most a quarter full: an entry, or -1
    int m_indexMask;
    Entry * m_entries;
    Group * m_groups;
    char m_server[64];
};

#endif // ROCKETNET_GATEWAY_CORE_ADMISSION_H
