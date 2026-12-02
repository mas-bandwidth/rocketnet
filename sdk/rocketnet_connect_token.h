/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_SDK_ROCKETNET_CONNECT_TOKEN_H
#define ROCKETNET_SDK_ROCKETNET_CONNECT_TOKEN_H

#include <stdint.h>
#include "rocketnet_internal.h"
#include "rocketnet_wire.h"
#include "rocketnet_test_seams.h"

// the SDK's C tools use these internal token helpers as well as its C++ code
#ifdef __cplusplus
extern "C"
{
#endif // #ifdef __cplusplus

// The connect token, per TRANSPORT.md t6. All layouts are packed little-endian at
// the exact offsets the standard states; the byte sizes here are the wire
// format and never change independently of it.
//
// The token is symmetric (t6): the private block is sealed with
// XChaCha20-Poly1305 (IETF) under the server key of the one server the token
// names, with connect data bytes 0 to 71 (every public field, the zero pad and
// the server key id) as associated data. The model is
// proofs/tla/RNConnectToken.tla: rocketnet_write_connect_token is its Mint and
// rocketnet_open_connect_token, after the server's version, flags, pad and key
// id checks, is its Admit.

/** @brief Connect-token wire-format version stored in the connect data (token version 3). */
#define ROCKETNET_WIRE_VERSION                  0x1737BC9C

/** @brief Byte size of the private block before sealing. */
#define ROCKETNET_PRIVATE_BLOCK_BYTES           136
/** @brief Byte size of the XChaCha20-Poly1305 tag. */
#define ROCKETNET_TOKEN_TAG_BYTES               16
/** @brief Byte size of the private block after sealing: the ciphertext and its tag. */
#define ROCKETNET_SEALED_BLOCK_BYTES            152
/** @brief Byte size of the connect data the token and every connection request carry. */
#define ROCKETNET_CONNECT_DATA_BYTES            248
/** @brief Byte size of the token associated data: connect data bytes 0 to 71. */
#define ROCKETNET_TOKEN_AD_BYTES                72
/** @brief Byte size of a complete connect token. */
#define ROCKETNET_CONNECT_TOKEN_BYTES           312
/** @brief Byte capacity for application data inside the sealed private block.
 * User data is for small items: an index or key into the backend's own
 * records (a session key, a user hash), not the data itself. The game server
 * uses that key to fetch whatever else it needs from the backend after
 * connect, so 64 bytes is enough. */
#define ROCKETNET_USER_DATA_BYTES               64
/** @brief Byte size of each directional session key. */
#define ROCKETNET_KEY_BYTES                     32
/** @brief Byte size of a server key (t6.6). */
#define ROCKETNET_TOKEN_SERVER_KEY_BYTES        32
/** @brief Byte size of a master key (t6.6). */
#define ROCKETNET_TOKEN_MASTER_KEY_BYTES        32
/** @brief Byte size of a server key id (t6.6 rule 3). */
#define ROCKETNET_SERVER_KEY_ID_BYTES           8
/** @brief Byte size of the token nonce. */
#define ROCKETNET_TOKEN_NONCE_BYTES             24
/** @brief t6.6 server key derivation label: 8 ASCII bytes, hashed without a terminator. */
#define ROCKETNET_SERVER_KEY_DERIVATION_LABEL   "RKTNSKEY"
/** @brief t6.6 server key id label: 8 ASCII bytes, hashed without a terminator. */
#define ROCKETNET_SERVER_KEY_ID_LABEL           "RKTNKYID"
/** @brief Byte size of each t6.6 label. */
#define ROCKETNET_SERVER_KEY_LABEL_BYTES        8
/** @brief Most bytes of a server id the derivation takes (t6.6 form 1). */
#define ROCKETNET_SERVER_ID_MAX_BYTES           64
/** @brief Byte size of the unkeyed token identifier. */
#define ROCKETNET_TOKEN_IDENTIFIER_BYTES        16

/** @brief Bit marking the IPv4 address field as present. */
#define ROCKETNET_ADDRESS_FLAG_IPV4             (1<<0)
/** @brief Bit marking the IPv6 address field as present. */
#define ROCKETNET_ADDRESS_FLAG_IPV6             (1<<1)

// offsets inside the connect data, from the standard (t6.2)
/** @brief Byte offset of the format version in the connect data. */
#define ROCKETNET_CONNECT_DATA_OFFSET_VERSION         0
/** @brief Byte offset of the protocol identifier in the connect data. */
#define ROCKETNET_CONNECT_DATA_OFFSET_PROTOCOL_ID     4
/** @brief Byte offset of the creation timestamp in the connect data. */
#define ROCKETNET_CONNECT_DATA_OFFSET_CREATE          12
/** @brief Byte offset of the expiry timestamp in the connect data. */
#define ROCKETNET_CONNECT_DATA_OFFSET_EXPIRE          20
/** @brief Byte offset of the connection timeout in the connect data. */
#define ROCKETNET_CONNECT_DATA_OFFSET_TIMEOUT         28
/** @brief Byte offset of address-presence flags in the connect data. */
#define ROCKETNET_CONNECT_DATA_OFFSET_ADDRESS_FLAGS   32
/** @brief Byte offset of the IPv4 endpoint bytes in the connect data. */
#define ROCKETNET_CONNECT_DATA_OFFSET_IPV4            33
/** @brief Byte offset of the IPv6 endpoint bytes in the connect data. */
#define ROCKETNET_CONNECT_DATA_OFFSET_IPV6            39
/** @brief Byte offset of the 7-byte zero pad in the connect data. */
#define ROCKETNET_CONNECT_DATA_OFFSET_PAD             57
/** @brief Byte size of the zero pad in the connect data. */
#define ROCKETNET_CONNECT_DATA_PAD_BYTES              7
/** @brief Byte offset of the server key id in the connect data. */
#define ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID   64
/** @brief Byte offset of the token nonce in the connect data. */
#define ROCKETNET_CONNECT_DATA_OFFSET_NONCE           72
/** @brief Byte offset of the sealed private block in the connect data. */
#define ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK    96

// the private connect token data: what the backend seals for the server

/** Data sealed for the server inside a connect token. Keys and user data are sensitive. */
struct rocketnet_connect_token_private_t
{
    /** @brief Application-assigned client identifier. */
    uint64_t client_id;
    /** @brief Private client-to-server session key. */
    uint8_t client_to_server_key[ROCKETNET_KEY_BYTES];
    /** @brief Private server-to-client session key. */
    uint8_t server_to_client_key[ROCKETNET_KEY_BYTES];
    /** @brief Opaque bytes owned by the application; this API does not interpret them. */
    uint8_t user_data[ROCKETNET_USER_DATA_BYTES];
};

/** @brief Serialize private fields into the fixed-size private block.
 * @param input [in] Non-NULL fields to serialize.
 * @param buffer [out] Non-NULL output with room for ROCKETNET_PRIVATE_BLOCK_BYTES.
 * @return Nothing; integer fields are written little-endian.
 */
void rocketnet_write_connect_token_private( const struct rocketnet_connect_token_private_t * input, uint8_t * buffer );

/** @brief Read private fields from a serialized private block.
 * @param output [out] Non-NULL destination structure.
 * @param buffer [in] Non-NULL block containing at least ROCKETNET_PRIVATE_BLOCK_BYTES.
 * @return Nothing.
 */
void rocketnet_read_connect_token_private( struct rocketnet_connect_token_private_t * output, const uint8_t * buffer );

// The connect data: what the token carries and every connection request
// carries verbatim (t6.2).

/** The connect data the client carries verbatim in each connect request. */
struct rocketnet_connect_data_t
{
    /** @brief Token format version. */
    uint32_t version;
    /** @brief Protocol identifier shared by client and server. */
    uint64_t protocol_id;
    /** @brief Unix creation time in seconds. */
    uint64_t create_timestamp;
    /** @brief Unix expiry time in seconds. */
    uint64_t expire_timestamp;
    /** @brief Connection timeout in seconds. */
    int32_t timeout_seconds;
    /** @brief Bitmask of ROCKETNET_ADDRESS_FLAG_IPV4 and ROCKETNET_ADDRESS_FLAG_IPV6. */
    uint8_t address_flags;
    /** @brief Four IPv4 octets and a little-endian port. */
    uint8_t ipv4_address[6];                        // a,b,c,d octets + port little-endian
    /** @brief Eight little-endian IPv6 groups and a little-endian port. */
    uint8_t ipv6_address[18];                       // 8 x uint16 groups little-endian + port little-endian
    /** @brief Id of the server key the private block is sealed under. */
    uint8_t server_key_id[ROCKETNET_SERVER_KEY_ID_BYTES];
    /** @brief XChaCha20-Poly1305 nonce of the seal. */
    uint8_t token_nonce[ROCKETNET_TOKEN_NONCE_BYTES];
    /** @brief Sealed private block for this server. */
    uint8_t sealed_private_block[ROCKETNET_SEALED_BLOCK_BYTES];
};

/** @brief Serialize fields into the fixed-size connect data.
 * @param input [in] Non-NULL fields to serialize.
 * @param buffer [out] Non-NULL output with room for ROCKETNET_CONNECT_DATA_BYTES.
 * @return Nothing; integer fields are little-endian and the pad is zero-filled.
 */
void rocketnet_write_connect_data( const struct rocketnet_connect_data_t * input, uint8_t * buffer );

/** @brief Read fields from serialized connect data. The zero pad is not read; the server and client check it.
 * @param output [out] Non-NULL destination structure.
 * @param buffer [in] Non-NULL region containing at least ROCKETNET_CONNECT_DATA_BYTES.
 * @return Nothing.
 */
void rocketnet_read_connect_data( struct rocketnet_connect_data_t * output, const uint8_t * buffer );

/** @brief Whether the zero pad of serialized connect data is all zero (t6.2).
 * @param connect_data [in] Non-NULL ROCKETNET_CONNECT_DATA_BYTES region.
 * @return True when bytes 57 to 63 are zero.
 */
bool rocketnet_connect_data_pad_is_zero( const uint8_t * connect_data );

/** @brief Whether serialized connect data is of this wire version (t6.4 check 1).
 * @param connect_data [in] Non-NULL ROCKETNET_CONNECT_DATA_BYTES region.
 * @return True when bytes 0 to 3 are ROCKETNET_WIRE_VERSION, little-endian.
 */
bool rocketnet_connect_data_version_is_current( const uint8_t * connect_data );

/** @brief Whether serialized connect data names this server key id (t6.4 check 3).
 * @param connect_data [in] Non-NULL ROCKETNET_CONNECT_DATA_BYTES region.
 * @param server_key_id [in] Non-NULL ROCKETNET_SERVER_KEY_ID_BYTES id of this server's key.
 * @return True when bytes 64 to 71 equal server_key_id.
 */
bool rocketnet_connect_data_names_server_key( const uint8_t * connect_data, const uint8_t * server_key_id );

/** @brief Whether any address the connect data flags names port 0.
 * @param fields [in] Non-NULL fields read from a connect token.
 * @return True when the flagged IPv4 or IPv6 server address has port 0, where
 *         no server can be reached; the client refuses such a token.
 */
bool rocketnet_connect_data_names_port_zero( const struct rocketnet_connect_data_t * fields );

/** @brief The server key id of a server key (t6.6 rule 3): the first 8 bytes of
 * unkeyed BLAKE2b-256 over "RKTNKYID" then the key.
 * @param server_key_id [out] Non-NULL ROCKETNET_SERVER_KEY_ID_BYTES.
 * @param server_key [in] Non-NULL ROCKETNET_TOKEN_SERVER_KEY_BYTES.
 */
void rocketnet_server_key_id( uint8_t * server_key_id, const uint8_t * server_key );

// Minting, the backend's job. Fills the server key id from the server key,
// draws a fresh token nonce, writes the connect data, seals the private block
// under the server key with bytes 0 to 71 as associated data, and appends the
// clear token keys. The caller's version, public fields and addresses are
// written as given. Returns 1 on success, 0 on a crypto failure.

/** @brief Mint a complete token with a fresh token nonce.
 * @param fields [in] Non-NULL public fields; server_key_id, token_nonce and sealed_private_block are ignored and filled.
 * @param private_fields [in] Non-NULL client id, keys, and user data.
 * @param server_key [in] Non-NULL ROCKETNET_TOKEN_SERVER_KEY_BYTES key of the server the token names.
 * @param token [out] Non-NULL output buffer of at least ROCKETNET_CONNECT_TOKEN_BYTES.
 * @return 1 on success; 0 when a cryptographic operation fails.
 */
int rocketnet_write_connect_token( const struct rocketnet_connect_data_t * fields,
                                   const struct rocketnet_connect_token_private_t * private_fields,
                                   const uint8_t * server_key,
                                   uint8_t * token );

#if ROCKETNET_DEV

// TEST-ONLY. Exists for the known-answer vectors in
// standard/vectors/connect_token_v3.json, which another implementation of the
// backend's minting is checked against byte for byte; nothing ships calling
// it. The same token as rocketnet_write_connect_token, except the token nonce
// is the caller's instead of a fresh draw. A reused nonce under one key
// breaks the AEAD, so it is never exported (kept out of tools/exports.txt)
// and never used to mint a real token.

/** @brief Mint a deterministic token for known-answer tests only.
 * @param fields [in] Non-NULL public fields.
 * @param private_fields [in] Non-NULL private fields and session keys.
 * @param server_key [in] Non-NULL ROCKETNET_TOKEN_SERVER_KEY_BYTES.
 * @param token_nonce [in] Non-NULL ROCKETNET_TOKEN_NONCE_BYTES; reusing it under one key breaks the seal.
 * @param token [out] Non-NULL output buffer of at least ROCKETNET_CONNECT_TOKEN_BYTES.
 * @return 1 on success; 0 on a crypto failure or when token_nonce is NULL.
 */
int rocketnet_write_connect_token_deterministic( const struct rocketnet_connect_data_t * fields,
                                                 const struct rocketnet_connect_token_private_t * private_fields,
                                                 const uint8_t * server_key,
                                                 const uint8_t * token_nonce,
                                                 uint8_t * token );

#endif // #if ROCKETNET_DEV

// client-side split of a token into its parts. Pure layout

/** The regions of a complete connect token, split without validation. */
struct rocketnet_connect_token_t
{
    /** @brief The connect data. */
    uint8_t connect_data[ROCKETNET_CONNECT_DATA_BYTES];
    /** @brief Clear client-to-server session key. */
    uint8_t client_to_server_key[ROCKETNET_KEY_BYTES];
    /** @brief Clear server-to-client session key. */
    uint8_t server_to_client_key[ROCKETNET_KEY_BYTES];
};

/** @brief Split a fixed-size token into its three byte regions.
 * @param output [out] Non-NULL destination structure.
 * @param token [in] Non-NULL input buffer of at least ROCKETNET_CONNECT_TOKEN_BYTES.
 * @return Nothing; this layout operation checks nothing.
 */
void rocketnet_read_connect_token( struct rocketnet_connect_token_t * output, const uint8_t * token );

// Server-side processing, t6.4 check 4: open the sealed block under the
// server's own key with the token nonce and bytes 0 to 71 as associated data.
// The open is the authorization: it proves the token was minted by a holder
// of this server key and that no public field changed. The caller runs
// checks 1 to 3 (version, flags and pad, key id) first; they cost nothing.

/** @brief Open the sealed private block of the connect data.
 * @param output [out] Non-NULL destination; written only after a successful open.
 * @param connect_data [in] Non-NULL ROCKETNET_CONNECT_DATA_BYTES region.
 * @param server_key [in] Non-NULL ROCKETNET_TOKEN_SERVER_KEY_BYTES server key.
 * @return 1 when the sealed block opens; 0 when it does not.
 */
int rocketnet_open_connect_token( struct rocketnet_connect_token_private_t * output,
                                  const uint8_t * connect_data,
                                  const uint8_t * server_key );

// The token identifier: the 16-byte unkeyed generichash of the connect data.
// Content-determined; the connect data holds the token's random nonce, so two
// tokens never share it.

/** @brief Hash connect data into its 16-byte content identifier.
 * @param identifier [out] Non-NULL buffer with room for ROCKETNET_TOKEN_IDENTIFIER_BYTES.
 * @param connect_data [in] Non-NULL ROCKETNET_CONNECT_DATA_BYTES region.
 * @return Nothing.
 */
void rocketnet_connect_token_identifier( uint8_t * identifier, const uint8_t * connect_data );

// The published development server key (t19.2), compiled into a development
// build only, and used only when a deployment configures it explicitly. THE
// SECURITY OF A DEPLOYMENT THAT SHIPS WITH IT IS ZERO: it is printed in the
// standard, so anyone can mint tokens a server using it accepts and open every
// token sealed under it. Its key id is in every build, so a production server
// refuses the key at start and a production client refuses a token sealed
// under it at connect, without the key itself being in the binary.

/** @brief Server key id of the published development server key, in every build. */
extern const uint8_t rocketnet_dev_server_key_id[ROCKETNET_SERVER_KEY_ID_BYTES];
#if ROCKETNET_DEV
/** @brief The published development server key, in development builds only. */
extern const uint8_t rocketnet_dev_server_key[ROCKETNET_TOKEN_SERVER_KEY_BYTES];
#endif // #if ROCKETNET_DEV

/** @brief Whether a server key id is the development server key's id. */
bool rocketnet_server_key_id_is_dev( const uint8_t * server_key_id );

/** @brief Protocol identifier used by development tokens. */
#define ROCKETNET_DEV_PROTOCOL_ID 0x1122334455667788ULL

// A development token lives 30 seconds from its create timestamp, a short
// default lifetime: a connect token is meant to be used
// once, soon after it is minted, and the short expiry is what bounds reuse
// of a token whose connection has closed (TRANSPORT.md t12 rule 5 and t17
// rule 5). A production backend sets its own expiry; 30 seconds is the
// recommended value.

/** @brief Lifetime in seconds of a development token. */
#define ROCKETNET_DEV_CONNECT_TOKEN_EXPIRE_SECONDS 30

// the connection timeout the development token carries, in seconds
/** @brief Connection timeout in seconds carried by a development token. */
#define ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS 10

// The connect data, which the connection request carries whole, fits inside
// the request, and the request inside one IPv6 datagram (sdk/rocketnet_wire.h).
ROCKETNET_STATIC_ASSERT( ROCKETNET_CONNECT_DATA_BYTES < ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES, "the connect data fits the connection request" );
ROCKETNET_STATIC_ASSERT( ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES <= ROCKETNET_MAX_PACKET_BYTES, "the connection request fits one IPv6 datagram" );

// The layout sums, from the standard's t6 tables, so a change to one size
// that is not carried through the others fails to compile.
ROCKETNET_STATIC_ASSERT( ROCKETNET_PRIVATE_BLOCK_BYTES == 8 + 2 * ROCKETNET_KEY_BYTES + ROCKETNET_USER_DATA_BYTES, "the private block is its fields, with no pad" );
ROCKETNET_STATIC_ASSERT( ROCKETNET_SEALED_BLOCK_BYTES == ROCKETNET_PRIVATE_BLOCK_BYTES + ROCKETNET_TOKEN_TAG_BYTES, "the sealed block is the private block plus the 16-byte tag" );
ROCKETNET_STATIC_ASSERT( ROCKETNET_CONNECT_DATA_OFFSET_PAD + ROCKETNET_CONNECT_DATA_PAD_BYTES == ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID, "the zero pad ends at the server key id" );
ROCKETNET_STATIC_ASSERT( ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID + ROCKETNET_SERVER_KEY_ID_BYTES == ROCKETNET_TOKEN_AD_BYTES, "the associated data is bytes 0 to 71, through the server key id" );
ROCKETNET_STATIC_ASSERT( ROCKETNET_TOKEN_AD_BYTES == ROCKETNET_CONNECT_DATA_OFFSET_NONCE, "the token nonce follows the associated data" );
ROCKETNET_STATIC_ASSERT( ROCKETNET_CONNECT_DATA_OFFSET_NONCE + ROCKETNET_TOKEN_NONCE_BYTES == ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK, "the sealed block follows the token nonce" );
ROCKETNET_STATIC_ASSERT( ROCKETNET_CONNECT_DATA_BYTES == ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK + ROCKETNET_SEALED_BLOCK_BYTES, "the connect data ends with the sealed block" );
ROCKETNET_STATIC_ASSERT( ROCKETNET_CONNECT_TOKEN_BYTES == ROCKETNET_CONNECT_DATA_BYTES + 2 * ROCKETNET_KEY_BYTES, "the token is the connect data then the clear keys" );
ROCKETNET_STATIC_ASSERT( ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES == 6 + 24 + 8 + 32 + ROCKETNET_CONNECT_DATA_BYTES, "the connection request is prefilter, cookie, salt, ephemeral key and connect data" );

ROCKETNET_STATIC_ASSERT( ( ( ROCKETNET_CONNECT_TOKEN_BYTES + 2 ) / 3 ) * 4 + 1 == ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES, "ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES is the base64 of the token" );
ROCKETNET_STATIC_ASSERT( ROCKETNET_TOKEN_SERVER_KEY_BYTES == ROCKETNET_SERVER_KEY_BYTES, "the public server key size is the token's" );
ROCKETNET_STATIC_ASSERT( ROCKETNET_TOKEN_MASTER_KEY_BYTES == ROCKETNET_MASTER_KEY_BYTES, "the public master key size is the token's" );

// The binary token writer under rocketnet_create_connect_token. Not exported.
enum rocketnet_status_t rocketnet_write_production_connect_token( const uint8_t * server_key,
                                                                  uint64_t protocol_id,
                                                                  const char * const * server_address_strings,
                                                                  int server_address_count,
                                                                  uint64_t client_id,
                                                                  uint64_t create_timestamp,
                                                                  uint64_t expire_timestamp,
                                                                  int32_t timeout_seconds,
                                                                  const uint8_t * user_data,
                                                                  uint8_t * connect_token,
                                                                  size_t connect_token_bytes );

#if ROCKETNET_DEV

// The layer tests' binary token for one address, sealed under the published
// development server key that the internal transport dev config carries.
// Public programs use rocketnet_create_dev_connect_token.
enum rocketnet_status_t rocketnet_write_test_connect_token( const char * server_address_string, uint64_t client_id, uint64_t current_timestamp, uint8_t * connect_token, size_t connect_token_bytes );
#endif // #if ROCKETNET_DEV

#ifdef __cplusplus
}
#endif // #ifdef __cplusplus

#endif // ROCKETNET_SDK_ROCKETNET_CONNECT_TOKEN_H
