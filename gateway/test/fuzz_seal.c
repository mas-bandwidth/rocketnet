/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "fuzz_seal.h"

#include "ngtcp2_conn.h"
#include "ngtcp2_ppe.h"

#include <string.h>

size_t fuzz_seal( ngtcp2_conn * conn, int level, uint64_t skip, int other_key, const uint8_t * token, size_t token_bytes,
                  const uint8_t * payload, size_t payload_bytes, uint8_t * out, size_t capacity )
{
    ngtcp2_pktns * space = level == FuzzLevel_Initial ? conn->in_pktns : level == FuzzLevel_Handshake ? conn->hs_pktns
                                                                                                      : &conn->pktns;
    if ( !space || !space->crypto.tx.ckm )
    {
        return 0;
    }
    if ( skip > (uint64_t) ( NGTCP2_MAX_PKT_NUM - 1000000 - space->tx.last_pkt_num ) )
    {
        skip = 0;
    }

    ngtcp2_crypto_cc cc;
    memset( &cc, 0, sizeof( cc ) );
    cc.aead = space->crypto.ctx.aead;
    cc.hp = space->crypto.ctx.hp;
    cc.ckm = space->crypto.tx.ckm;
    cc.hp_ctx = space->crypto.tx.hp_ctx;
    cc.encrypt = conn->callbacks.encrypt;
    cc.hp_mask = conn->callbacks.hp_mask;

    ngtcp2_pkt_hd header;
    memset( &header, 0, sizeof( header ) );
    header.dcid = conn->dcid.current.cid;
    header.pkt_num = space->tx.last_pkt_num + 1 + (int64_t) skip;
    header.pkt_numlen = 4;
    header.type = level == FuzzLevel_Initial ? NGTCP2_PKT_INITIAL : level == FuzzLevel_Handshake ? NGTCP2_PKT_HANDSHAKE
                                                                                                 : NGTCP2_PKT_1RTT;
    if ( level != FuzzLevel_Game )
    {
        header.flags = NGTCP2_PKT_FLAG_LONG_FORM;
        header.scid = conn->oscid;
        header.version = conn->client_chosen_version;
        header.token = token;
        header.tokenlen = level == FuzzLevel_Initial ? token_bytes : 0;
    }
    else if ( ( ( cc.ckm->flags & NGTCP2_CRYPTO_KM_FLAG_KEY_PHASE_ONE ) != 0 ) != ( other_key != 0 ) )
    {
        header.flags = NGTCP2_PKT_FLAG_KEY_PHASE;
    }

    ngtcp2_ppe packet;
    ngtcp2_ppe_init( &packet, out, capacity, 0, &cc );
    if ( ngtcp2_ppe_encode_hd( &packet, &header ) != 0 || ngtcp2_ppe_left( &packet ) < payload_bytes )
    {
        return 0;
    }
    memcpy( packet.buf.last, payload, payload_bytes );
    packet.buf.last += payload_bytes;
    const ngtcp2_ssize bytes = ngtcp2_ppe_final( &packet, NULL );
    if ( bytes <= 0 )
    {
        return 0;
    }
    space->tx.last_pkt_num = header.pkt_num;
    return (size_t) bytes;
}

void fuzz_new_key( ngtcp2_conn * conn, uint64_t now )
{
    if ( conn->state == NGTCP2_CS_POST_HANDSHAKE )
    {
        ngtcp2_conn_initiate_key_update( conn, now );
    }
}

uint64_t fuzz_stream_sent( ngtcp2_conn * conn, int64_t stream )
{
    const ngtcp2_strm * found = ngtcp2_conn_find_stream( conn, stream );
    return found ? found->tx.offset : 0;
}

size_t fuzz_hello( ngtcp2_conn * conn, uint8_t * out, size_t capacity )
{
    size_t bytes = 0;
    for ( const ngtcp2_buf_chain * part = conn->in_pktns ? conn->in_pktns->crypto.tx.data : NULL; part; part = part->next )
    {
        const size_t more = ngtcp2_buf_len( &part->buf );
        if ( more > capacity - bytes )
        {
            break;
        }
        memcpy( out + bytes, part->buf.pos, more );
        bytes += more;
    }
    return bytes;
}
