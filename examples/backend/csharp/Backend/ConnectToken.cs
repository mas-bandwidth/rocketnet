/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

    The connect token a backend mints: the 312 byte connect token v3 of
    standard/TRANSPORT.md t6, byte for byte the one
    sdk/rocketnet_connect_token.cpp writes. It is symmetric: the private
    block is sealed with XChaCha20-Poly1305 under the one server's own
    32 byte server key, with the token's public fields (bytes 0 to 71 of the
    connect data) as associated data. There is no signature and no
    public-key encryption. A server opens it with its own key; that one open
    proves the token came from a holder of the key and that no public field
    was changed.

    Each server's key is derived from the backend's master key and the
    server's id (t6.6 form 1), or registered by the server's host (form 2).

    This is a backend for C game clients and servers: RocketNet has no C#
    client API, and this file is not one.
*/

using System;
using System.Buffers.Binary;
using System.Globalization;
using System.Net;
using System.Net.Sockets;
using System.Security.Cryptography;
using System.Text;
using Sodium;

namespace RocketNet.Backend
{
    // The public fields: everything a server checks before it opens the
    // sealed private block. They are the seal's associated data.

    internal sealed class ConnectData
    {
        public ulong ProtocolId;
        public ulong CreateTimestamp;
        public ulong ExpireTimestamp;
        public int TimeoutSeconds;
        public byte AddressFlags;
        public byte[] Ipv4Address = new byte[6];                        // a,b,c,d octets then the port little-endian
        public byte[] Ipv6Address = new byte[18];                       // 8 uint16 groups little-endian then the port little-endian
    }

    // The fields sealed to the server (t6.1).

    internal sealed class ConnectTokenPrivate
    {
        public ulong ClientId;
        public byte[] ClientToServerKey = new byte[ConnectToken.KeyBytes];
        public byte[] ServerToClientKey = new byte[ConnectToken.KeyBytes];
        public byte[] UserData = new byte[ConnectToken.UserDataBytes];
    }

    // Why a server refuses a token, in the order of t6.4. A token of an
    // earlier version is never interpreted: a connect token v2 (576 bytes) fails the
    // length check, and one of this length with another version fails the
    // version check.

    internal enum TokenRefusal
    {
        None,
        WrongLength,
        WrongVersion,
        BadAddressFlags,
        NonzeroPad,
        WrongServerKeyId,
        CouldNotOpen,
    }

    // seals the private block: XChaCha20-Poly1305 (IETF) under serverKey with
    // the token nonce and the associated data; returns ciphertext then tag

    internal delegate byte[] Sealer( byte[] block, byte[] nonce, byte[] associatedData, byte[] serverKey );

    internal static class ConnectToken
    {
        // the wire format (standard/TRANSPORT.md t3 and t6, sdk/rocketnet_connect_token.h)

        public const uint WireVersion = 0x1737BC9C;
        public const uint WireVersionV2 = 0x065014D9;                  // refused, never written
        public const int ConnectTokenBytes = 312;
        public const int ConnectTokenV2Bytes = 576;
        public const int ConnectTokenStringChars = 416;                 // base64, no padding
        public const int ConnectDataBytes = 248;
        public const int AssociatedDataBytes = 72;
        public const int PrivateBlockBytes = 136;
        public const int SealedBlockBytes = 152;
        public const int TagBytes = 16;
        public const int NonceBytes = 24;
        public const int KeyBytes = 32;
        public const int ServerKeyIdBytes = 8;
        public const int UserDataBytes = 64;
        public const int ServerIdMaxBytes = 64;
        public const byte AddressFlagIpv4 = 1 << 0;
        public const byte AddressFlagIpv6 = 1 << 1;

        public const int OffsetAddressFlags = 32;
        public const int OffsetIpv4 = 33;
        public const int OffsetIpv6 = 39;
        public const int OffsetPad = 57;
        public const int OffsetServerKeyId = 64;
        public const int OffsetNonce = 72;
        public const int OffsetSealedBlock = 96;
        public const int OffsetClientToServerKey = ConnectDataBytes;
        public const int OffsetServerToClientKey = ConnectDataBytes + KeyBytes;

        static readonly byte[] ServerKeyLabel = Encoding.ASCII.GetBytes( "RKTNSKEY" );
        static readonly byte[] ServerKeyIdLabel = Encoding.ASCII.GetBytes( "RKTNKYID" );

        // The published development server key (t19.2). DEVELOPMENT ONLY:
        // anyone can mint a token a server holding it accepts, and open every
        // token sealed under it. A production server (ROCKETNET_DEV=0)
        // refuses it at start.

        public static readonly byte[] DevServerKey =
        {
            0xd7, 0x80, 0x35, 0x84, 0xca, 0x62, 0x86, 0x1b, 0x1f, 0x23, 0x22, 0x1b, 0xc1, 0xc0, 0xac, 0xde,
            0xb0, 0x48, 0x17, 0x51, 0x11, 0xea, 0x1b, 0xda, 0x15, 0x4f, 0x74, 0x8e, 0x65, 0x08, 0x4e, 0x80,
        };

        // t6.6 form 1: BLAKE2b-256 keyed by the master key over "RKTNSKEY" then
        // the server id, 1 to 64 bytes

        public static byte[] DeriveServerKey( byte[] masterKey, byte[] serverId )
        {
            ArgumentNullException.ThrowIfNull( masterKey );
            ArgumentNullException.ThrowIfNull( serverId );
            if ( masterKey.Length != KeyBytes )
            {
                throw new ArgumentException( $"a master key is {KeyBytes} bytes, not {masterKey.Length}" );
            }
            if ( serverId.Length < 1 || serverId.Length > ServerIdMaxBytes )
            {
                throw new ArgumentException( $"a server id is 1 to {ServerIdMaxBytes} bytes, not {serverId.Length}" );
            }
            byte[] message = new byte[ServerKeyLabel.Length + serverId.Length];
            ServerKeyLabel.CopyTo( message, 0 );
            serverId.CopyTo( message, ServerKeyLabel.Length );
            return GenericHash.Hash( message, masterKey, KeyBytes );
        }

        public static byte[] DeriveServerKey( byte[] masterKey, string serverId )
        {
            ArgumentNullException.ThrowIfNull( serverId );
            return DeriveServerKey( masterKey, Encoding.UTF8.GetBytes( serverId ) );
        }

        // t6.6 rule 3: the first 8 bytes of unkeyed BLAKE2b-256 over
        // "RKTNKYID" then the server key

        public static byte[] ServerKeyId( byte[] serverKey )
        {
            ArgumentNullException.ThrowIfNull( serverKey );
            if ( serverKey.Length != KeyBytes )
            {
                throw new ArgumentException( $"a server key is {KeyBytes} bytes, not {serverKey.Length}" );
            }
            byte[] message = new byte[ServerKeyIdLabel.Length + KeyBytes];
            ServerKeyIdLabel.CopyTo( message, 0 );
            serverKey.CopyTo( message, ServerKeyIdLabel.Length );
            byte[] hash = GenericHash.Hash( message, (byte[]?) null, 32 );
            CryptographicOperations.ZeroMemory( message );
            return hash.AsSpan( 0, ServerKeyIdBytes ).ToArray();
        }

        public static byte[] Seal( byte[] block, byte[] nonce, byte[] associatedData, byte[] serverKey )
        {
            return SecretAeadXChaCha20Poly1305.Encrypt( block, nonce, serverKey, associatedData );
        }

        public static byte[] WritePrivate( ConnectTokenPrivate privateFields )
        {
            ArgumentNullException.ThrowIfNull( privateFields );
            byte[] block = new byte[PrivateBlockBytes];
            BinaryPrimitives.WriteUInt64LittleEndian( block.AsSpan( 0 ), privateFields.ClientId );
            privateFields.ClientToServerKey.CopyTo( block, 8 );
            privateFields.ServerToClientKey.CopyTo( block, 8 + KeyBytes );
            privateFields.UserData.CopyTo( block, 8 + KeyBytes * 2 );
            return block;
        }

        // the token from its fields, the server key and the token nonce: the
        // same inputs give the same bytes, so the known answers check it

        public static byte[] Write( ConnectData publicFields, ConnectTokenPrivate privateFields, byte[] serverKey, byte[] nonce, Sealer seal )
        {
            ArgumentNullException.ThrowIfNull( publicFields );
            ArgumentNullException.ThrowIfNull( privateFields );
            ArgumentNullException.ThrowIfNull( serverKey );
            ArgumentNullException.ThrowIfNull( nonce );
            ArgumentNullException.ThrowIfNull( seal );
            if ( serverKey.Length != KeyBytes || nonce.Length != NonceBytes )
            {
                throw new ArgumentException( $"a server key is {KeyBytes} bytes and a token nonce {NonceBytes}" );
            }

            byte[] token = new byte[ConnectTokenBytes];
            BinaryPrimitives.WriteUInt32LittleEndian( token.AsSpan( 0 ), WireVersion );
            BinaryPrimitives.WriteUInt64LittleEndian( token.AsSpan( 4 ), publicFields.ProtocolId );
            BinaryPrimitives.WriteUInt64LittleEndian( token.AsSpan( 12 ), publicFields.CreateTimestamp );
            BinaryPrimitives.WriteUInt64LittleEndian( token.AsSpan( 20 ), publicFields.ExpireTimestamp );
            BinaryPrimitives.WriteInt32LittleEndian( token.AsSpan( 28 ), publicFields.TimeoutSeconds );
            token[OffsetAddressFlags] = publicFields.AddressFlags;
            publicFields.Ipv4Address.CopyTo( token, OffsetIpv4 );
            publicFields.Ipv6Address.CopyTo( token, OffsetIpv6 );
            // bytes 57 to 63 are the zero pad
            ServerKeyId( serverKey ).CopyTo( token, OffsetServerKeyId );
            nonce.CopyTo( token, OffsetNonce );

            byte[] associatedData = token.AsSpan( 0, AssociatedDataBytes ).ToArray();
            byte[] block = WritePrivate( privateFields );
            byte[] sealedBlock;
            try
            {
                sealedBlock = seal( block, nonce, associatedData, serverKey );
            }
            finally
            {
                // the plain private block is wiped whether the seal returns or throws
                CryptographicOperations.ZeroMemory( block );
            }
            if ( sealedBlock.Length != SealedBlockBytes )
            {
                throw new CryptographicException( $"sealed block is {sealedBlock.Length} bytes, not {SealedBlockBytes}" );
            }
            sealedBlock.CopyTo( token, OffsetSealedBlock );
            privateFields.ClientToServerKey.CopyTo( token, OffsetClientToServerKey );
            privateFields.ServerToClientKey.CopyTo( token, OffsetServerToClientKey );
            return token;
        }

        // opens a token the way a server does (t6.4): version, address flags,
        // zero pad, server key id, then the seal. Refuses an earlier version,
        // a connect token v2 included, before reading any other field

        public static TokenRefusal Open( byte[] token, byte[] serverKey, out ConnectTokenPrivate? privateFields )
        {
            ArgumentNullException.ThrowIfNull( token );
            ArgumentNullException.ThrowIfNull( serverKey );
            privateFields = null;
            if ( token.Length != ConnectTokenBytes )
            {
                return TokenRefusal.WrongLength;
            }
            if ( BinaryPrimitives.ReadUInt32LittleEndian( token ) != WireVersion )
            {
                return TokenRefusal.WrongVersion;
            }
            byte flags = token[OffsetAddressFlags];
            if ( flags == 0 || ( flags & ~( AddressFlagIpv4 | AddressFlagIpv6 ) ) != 0 )
            {
                return TokenRefusal.BadAddressFlags;
            }
            if ( token.AsSpan( OffsetPad, OffsetServerKeyId - OffsetPad ).IndexOfAnyExcept( (byte) 0 ) >= 0 )
            {
                return TokenRefusal.NonzeroPad;
            }
            if ( !CryptographicOperations.FixedTimeEquals( token.AsSpan( OffsetServerKeyId, ServerKeyIdBytes ), ServerKeyId( serverKey ) ) )
            {
                return TokenRefusal.WrongServerKeyId;
            }
            byte[] block;
            try
            {
                block = SecretAeadXChaCha20Poly1305.Decrypt( token.AsSpan( OffsetSealedBlock, SealedBlockBytes ).ToArray(),
                                                             token.AsSpan( OffsetNonce, NonceBytes ).ToArray(), serverKey,
                                                             token.AsSpan( 0, AssociatedDataBytes ).ToArray() );
            }
            catch ( CryptographicException )
            {
                return TokenRefusal.CouldNotOpen;
            }
            privateFields = new ConnectTokenPrivate
            {
                ClientId = BinaryPrimitives.ReadUInt64LittleEndian( block ),
                ClientToServerKey = block.AsSpan( 8, KeyBytes ).ToArray(),
                ServerToClientKey = block.AsSpan( 8 + KeyBytes, KeyBytes ).ToArray(),
                UserData = block.AsSpan( 8 + KeyBytes * 2, UserDataBytes ).ToArray(),
            };
            CryptographicOperations.ZeroMemory( block );
            return TokenRefusal.None;
        }

        // the token string a client takes: exactly 416 base64 characters, so a
        // connect token v2 string (768 characters) is refused; null otherwise

        public static byte[]? Parse( string text )
        {
            ArgumentNullException.ThrowIfNull( text );
            if ( text.Length != ConnectTokenStringChars )
            {
                return null;
            }
            byte[] token = new byte[ConnectTokenBytes];
            return Convert.TryFromBase64String( text, token, out int written ) && written == ConnectTokenBytes ? token : null;
        }

        // one server's addresses: at most one IPv4 and one IPv6, as
        // "a.b.c.d:port" and "[ipv6]:port"

        public static void WriteServerAddresses( ConnectData publicFields, string[] addresses )
        {
            ArgumentNullException.ThrowIfNull( publicFields );
            ArgumentNullException.ThrowIfNull( addresses );
            if ( addresses.Length < 1 || addresses.Length > 2 )
            {
                throw new ArgumentException( $"a token names one server by one or two addresses, not {addresses.Length}" );
            }
            foreach ( string text in addresses )
            {
                IPEndPoint address = ParseAddress( text.Trim() ) ?? throw new ArgumentException( $"invalid server address \"{text}\"" );
                ushort port = (ushort) address.Port;
                if ( address.AddressFamily == AddressFamily.InterNetwork )
                {
                    if ( ( publicFields.AddressFlags & AddressFlagIpv4 ) != 0 )
                    {
                        throw new ArgumentException( "more than one IPv4 server address" );
                    }
                    publicFields.AddressFlags |= AddressFlagIpv4;
                    address.Address.GetAddressBytes().CopyTo( publicFields.Ipv4Address, 0 );
                    BinaryPrimitives.WriteUInt16LittleEndian( publicFields.Ipv4Address.AsSpan( 4 ), port );
                }
                else
                {
                    if ( ( publicFields.AddressFlags & AddressFlagIpv6 ) != 0 )
                    {
                        throw new ArgumentException( "more than one IPv6 server address" );
                    }
                    publicFields.AddressFlags |= AddressFlagIpv6;
                    byte[] octets = address.Address.GetAddressBytes();
                    for ( int i = 0; i < 8; i++ )
                    {
                        BinaryPrimitives.WriteUInt16LittleEndian( publicFields.Ipv6Address.AsSpan( i * 2 ), BinaryPrimitives.ReadUInt16BigEndian( octets.AsSpan( i * 2 ) ) );
                    }
                    BinaryPrimitives.WriteUInt16LittleEndian( publicFields.Ipv6Address.AsSpan( 16 ), port );
                }
            }
        }

        // "a.b.c.d:port" or "[ipv6]:port", port 1 to 65535, no scope; null otherwise

        static IPEndPoint? ParseAddress( string text )
        {
            string host;
            string port;
            if ( text.StartsWith( '[' ) )
            {
                int close = text.IndexOf( "]:", StringComparison.Ordinal );
                if ( close < 0 )
                {
                    return null;
                }
                host = text.Substring( 1, close - 1 );
                port = text.Substring( close + 2 );
            }
            else
            {
                int colon = text.LastIndexOf( ':' );
                if ( colon < 0 )
                {
                    return null;
                }
                host = text.Substring( 0, colon );
                port = text.Substring( colon + 1 );
            }
            if ( !ushort.TryParse( port, NumberStyles.None, CultureInfo.InvariantCulture, out ushort portNumber ) || portNumber == 0 )
            {
                return null;
            }
            if ( !IPAddress.TryParse( host, out IPAddress? address ) )
            {
                return null;
            }
            bool bracketed = text.StartsWith( '[' );
            if ( address.AddressFamily == AddressFamily.InterNetwork )
            {
                // IPAddress.TryParse takes "1" as 0.0.0.1; take only a dotted quad
                if ( bracketed || address.ToString() != host )
                {
                    return null;
                }
            }
            else if ( address.AddressFamily != AddressFamily.InterNetworkV6 || !bracketed || address.ScopeId != 0 || host.Contains( '%', StringComparison.Ordinal ) )
            {
                return null;
            }
            return new IPEndPoint( address, portNumber );
        }

        // mints a token for clientId, for one server named by its addresses
        // and its key, created at createTimestamp (unix seconds). random draws
        // the two session keys, then the token nonce, fresh for every token,
        // in the Go backend's order

        public static byte[] Generate( BackendConfig config, string[] serverAddresses, byte[] serverKey, ulong clientId, ulong createTimestamp, Action<byte[]> random, Sealer seal )
        {
            ArgumentNullException.ThrowIfNull( config );
            ArgumentNullException.ThrowIfNull( random );
            ConnectData publicFields = new ConnectData
            {
                ProtocolId = config.ProtocolId,
                CreateTimestamp = createTimestamp,
                ExpireTimestamp = createTimestamp + config.ExpireSeconds,
                TimeoutSeconds = config.TimeoutSeconds,
            };
            WriteServerAddresses( publicFields, serverAddresses );
            byte[] nonce = new byte[NonceBytes];
            ConnectTokenPrivate privateFields = new ConnectTokenPrivate { ClientId = clientId };
            try
            {
                // the session keys travel on in the token; these arrays are
                // wiped on every exit, a random fill that throws included
                random( privateFields.ClientToServerKey );
                random( privateFields.ServerToClientKey );
                random( nonce );
                return Write( publicFields, privateFields, serverKey, nonce, seal );
            }
            finally
            {
                CryptographicOperations.ZeroMemory( privateFields.ClientToServerKey );
                CryptographicOperations.ZeroMemory( privateFields.ServerToClientKey );
            }
        }
    }

    // a host key registered outside development mode: refused, never stored
    // (403 on the route, as the Go backend answers)

    internal sealed class KeyRegistrationRefusedException : ArgumentException
    {
        public KeyRegistrationRefusedException()
            : base( "server_key registration is for development only (" + BackendConfig.DevelopmentSetting + "=1): a host registers its key over TLS 1.3 with X25519MLKEM768 and its own authentication (docs/KEYS.md, flow 2); with a master key, register addresses only and the backend derives the key" )
        {
        }
    }

    internal sealed class BackendConfig
    {
        // the examples' protocol id (examples/dev_keys.h)
        public const ulong ExampleProtocolId = 0x52434b544e455431;

        public const string DevelopmentSetting = "ROCKETNET_BACKEND_DEVELOPMENT";

        public int Port = 8080;

        // loopback unless ROCKETNET_BACKEND_LISTEN_ADDRESS says otherwise:
        // registration and token issuance are unauthenticated
        public const string DefaultListenAddress = "127.0.0.1";
        public string ListenAddress = DefaultListenAddress;
        public bool ListenAddressIsLoopback => System.Net.IPAddress.IsLoopback( System.Net.IPAddress.Parse( ListenAddress ) );

        // with a master key, every server's key is derived from it and the
        // server's id. Development mode is on only when
        // ROCKETNET_BACKEND_DEVELOPMENT=1 asks for it (t19.2 rule 1): then a
        // server may register a key of its own, and with no master key a
        // server that registers none gets the published development server
        // key. With neither, the backend refuses to start
        public byte[]? MasterKey;
        public bool Development;

        public ulong ProtocolId = ExampleProtocolId;
        public ulong ExpireSeconds = 30;
        public int TimeoutSeconds = 10;

        // the server named in the environment, for --mint and as the first
        // registered server
        public string? ServerId;
        public string[] ServerAddresses = Array.Empty<string>();

        internal static byte[]? Base64( string text, int bytes )
        {
            byte[] buffer = new byte[bytes + 3];
            return Convert.TryFromBase64String( text, buffer, out int written ) && written == bytes ? buffer.AsSpan( 0, bytes ).ToArray() : null;
        }

        // a 32 byte key in base64 that is not all zero; null otherwise
        internal static byte[]? Key( string text )
        {
            byte[]? key = Base64( text, ConnectToken.KeyBytes );
            return key != null && key.AsSpan().IndexOfAnyExcept( (byte) 0 ) >= 0 ? key : null;
        }

        // the key of the server serverId: registeredKey when the server's host
        // registered one (development mode only: this example has no
        // authenticated, post-quantum TLS channel to carry it, KEYS.md flow
        // 2), else derived from the master key (flow 1), else, in development
        // mode only, the published development server key. Throws
        // ArgumentException; KeyRegistrationRefusedException for a host key
        // outside development mode

        public byte[] ServerKey( string serverId, string? registeredKey )
        {
            ArgumentNullException.ThrowIfNull( serverId );
            byte[] id = System.Text.Encoding.UTF8.GetBytes( serverId );
            if ( id.Length < 1 || id.Length > ConnectToken.ServerIdMaxBytes )
            {
                throw new ArgumentException( $"a server id is 1 to {ConnectToken.ServerIdMaxBytes} bytes of UTF-8" );
            }
            if ( !string.IsNullOrEmpty( registeredKey ) )
            {
                if ( !Development )
                {
                    throw new KeyRegistrationRefusedException();
                }
                return Key( registeredKey ) ?? throw new ArgumentException( "server_key is not the base64 of a 32 byte key that is not all zero" );
            }
            if ( MasterKey != null )
            {
                return ConnectToken.DeriveServerKey( MasterKey, id );
            }
            if ( Development )
            {
                return ConnectToken.DevServerKey.AsSpan().ToArray();
            }
            throw new ArgumentException( "no master key, and not in development mode" );
        }

        // reads the config from the environment through getenv, so tests pass
        // a dictionary; throws ArgumentException naming the variable

        public static BackendConfig Read( Func<string, string?> getenv, bool requireServer = true )
        {
            ArgumentNullException.ThrowIfNull( getenv );
            BackendConfig config = new BackendConfig();

            // the connect token v2 keys: refused by name, never ignored, so a
            // deployment that still sets them learns why its tokens changed
            foreach ( string retired in new[] { "ROCKETNET_BACKEND_PRIVATE_KEY", "ROCKETNET_BACKEND_SERVER_PUBLIC_KEY" } )
            {
                if ( !string.IsNullOrEmpty( getenv( retired ) ) )
                {
                    throw new ArgumentException( $"{retired} is a connect token v2 key, refused since v1.4.0: set ROCKETNET_BACKEND_MASTER_KEY (--keygen prints one) and give each server the key derived for its id (docs/KEYS.md)" );
                }
            }

            string? text = getenv( "ROCKETNET_BACKEND_PORT" );
            if ( !string.IsNullOrEmpty( text ) )
            {
                if ( !ushort.TryParse( text, NumberStyles.None, CultureInfo.InvariantCulture, out ushort port ) || port == 0 )
                {
                    throw new ArgumentException( $"ROCKETNET_BACKEND_PORT is not 1 to 65535: \"{text}\"" );
                }
                config.Port = port;
            }

            text = getenv( "ROCKETNET_BACKEND_LISTEN_ADDRESS" );
            if ( !string.IsNullOrEmpty( text ) )
            {
                if ( !System.Net.IPAddress.TryParse( text, out System.Net.IPAddress? address ) )
                {
                    throw new ArgumentException( $"ROCKETNET_BACKEND_LISTEN_ADDRESS is not an IP address: \"{text}\"" );
                }
                config.ListenAddress = address.ToString();
            }

            text = getenv( DevelopmentSetting );
            switch ( text )
            {
                case null:
                case "":
                case "0":
                    break;
                case "1":
                    config.Development = true;
                    break;
                default:
                    throw new ArgumentException( $"{DevelopmentSetting} is 0 or 1, not \"{text}\"" );
            }

            text = getenv( "ROCKETNET_BACKEND_MASTER_KEY" );
            if ( !string.IsNullOrEmpty( text ) )
            {
                config.MasterKey = Key( text ) ?? throw new ArgumentException( "ROCKETNET_BACKEND_MASTER_KEY is not the base64 of a 32 byte key that is not all zero (--keygen prints one)" );
            }
            else if ( !config.Development )
            {
                // a backend never falls back to a development credential on its own
                throw new ArgumentException( $"ROCKETNET_BACKEND_MASTER_KEY is not set: set it (--keygen prints one), or set {DevelopmentSetting}=1 to run with the published development server key" );
            }

            text = getenv( "ROCKETNET_BACKEND_PROTOCOL_ID" );
            if ( !string.IsNullOrEmpty( text ) )
            {
                bool hex = text.StartsWith( "0x", StringComparison.OrdinalIgnoreCase );
                if ( !ulong.TryParse( hex ? text.Substring( 2 ) : text, hex ? NumberStyles.AllowHexSpecifier : NumberStyles.None, CultureInfo.InvariantCulture, out ulong protocolId ) || protocolId == 0 )
                {
                    throw new ArgumentException( $"ROCKETNET_BACKEND_PROTOCOL_ID is not a nonzero 64 bit id: \"{text}\"" );
                }
                config.ProtocolId = protocolId;
            }

            // the server the environment names: its id, from which its key
            // comes, and its addresses
            string? serverId = getenv( "ROCKETNET_BACKEND_SERVER_ID" );
            string? addressesText = getenv( "ROCKETNET_BACKEND_SERVER_ADDRESSES" );
            if ( string.IsNullOrEmpty( serverId ) )
            {
                if ( requireServer || !string.IsNullOrEmpty( addressesText ) )
                {
                    throw new ArgumentException( "ROCKETNET_BACKEND_SERVER_ID is not set: the id of the server to mint for, 1 to 64 bytes (example_backend_server prints it)" );
                }
            }
            else
            {
                try
                {
                    config.ServerKey( serverId, null );
                }
                catch ( ArgumentException e )
                {
                    throw new ArgumentException( $"ROCKETNET_BACKEND_SERVER_ID: {e.Message}", e );
                }
                config.ServerId = serverId;
                config.ServerAddresses = string.IsNullOrEmpty( addressesText ) ? new[] { "127.0.0.1:40000" } : addressesText.Split( ',' );
                try
                {
                    ConnectToken.WriteServerAddresses( new ConnectData(), config.ServerAddresses );
                }
                catch ( ArgumentException e )
                {
                    throw new ArgumentException( $"ROCKETNET_BACKEND_SERVER_ADDRESSES: {e.Message}", e );
                }
            }

            text = getenv( "ROCKETNET_BACKEND_TOKEN_EXPIRE_SECONDS" );
            if ( !string.IsNullOrEmpty( text ) )
            {
                if ( !uint.TryParse( text, NumberStyles.None, CultureInfo.InvariantCulture, out uint seconds ) || seconds == 0 )
                {
                    throw new ArgumentException( $"ROCKETNET_BACKEND_TOKEN_EXPIRE_SECONDS is not a positive number of seconds: \"{text}\"" );
                }
                config.ExpireSeconds = seconds;
            }
            text = getenv( "ROCKETNET_BACKEND_TOKEN_TIMEOUT_SECONDS" );
            if ( !string.IsNullOrEmpty( text ) )
            {
                if ( !int.TryParse( text, NumberStyles.None, CultureInfo.InvariantCulture, out int seconds ) || seconds <= 0 )
                {
                    throw new ArgumentException( $"ROCKETNET_BACKEND_TOKEN_TIMEOUT_SECONDS is not a positive number of seconds: \"{text}\"" );
                }
                config.TimeoutSeconds = seconds;
            }

            return config;
        }
    }
}
