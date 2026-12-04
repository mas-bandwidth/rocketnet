/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

    The examples' protocol id. The development server key the examples set
    into the server config comes from rocketnet.h itself,
    ROCKETNET_DEV_SERVER_KEY (development builds): it is published, so anyone
    can mint a token under it, and a production library (ROCKETNET_DEV=0)
    refuses it at server start, so a production server never accepts the
    development tokens rocketnet_create_dev_connect_token makes. A Release
    build is still a development build unless it sets ROCKETNET_DEV=0. A
    real server takes its own server key from its backend, recommended
    through ROCKETNET_SERVER_SERVER_KEY, or set in code.
*/

#pragma once

#ifndef ROCKETNET_EXAMPLES_DEV_KEYS_H
#define ROCKETNET_EXAMPLES_DEV_KEYS_H

/// The examples' protocol id: any nonzero id the client's tokens and the
/// server's config share.
#define EXAMPLE_PROTOCOL_ID 0x52434b544e455431ULL

// The backend examples' non-secret title filter, distinct from the SDK's
// development filter. It must match at both endpoints in either build mode.
#define EXAMPLE_BACKEND_PACKET_FILTER { 0x52, 0x4e, 0x42, 0x45 }

#endif // ROCKETNET_EXAMPLES_DEV_KEYS_H
