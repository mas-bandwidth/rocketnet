/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

    Unit tests: no sockets, no real time. The known answers are the C
    library's own, standard/vectors/connect_token_v3.json, written by the
    SDK's connect_token_vectors tool; this backend must derive every server
    key and key id in it, and write every token in it, byte for byte. The
    tokens are also written with a second, independent XChaCha20-Poly1305
    (HChaCha20 here, then .NET's own ChaCha20-Poly1305), so the check does
    not rest on the one library the backend seals with.

    Run from examples/backend/csharp: dotnet run --project Tests. Prints each
    test's name; exits 1 on the first failure.
*/

using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text.Json;
using RocketNet.Backend;

static class Tests
{
    sealed class TestFailure : Exception
    {
        public TestFailure( string message ) : base( message ) {}
    }

    static void Check( bool condition, string what )
    {
        if ( !condition )
        {
            throw new TestFailure( what );
        }
    }

    static byte[] Unhex( JsonElement vector, string field, int bytes )
    {
        byte[] data = Convert.FromHexString( vector.GetProperty( field ).GetString() ?? "" );
        Check( data.Length == bytes, $"{field} is not {bytes} bytes" );
        return data;
    }

    // the vectors' integers are fixed-width big-endian hex
    static ulong UnhexUInt64( JsonElement vector, string field ) => BinaryPrimitives.ReadUInt64BigEndian( Unhex( vector, field, 8 ) );

    static string VectorsPath()
    {
        // walk up from the working directory to the repository's standard/vectors/connect_token_v3.json
        for ( DirectoryInfo? directory = new DirectoryInfo( Directory.GetCurrentDirectory() ); directory != null; directory = directory.Parent )
        {
            string path = Path.Combine( directory.FullName, "standard", "vectors", "connect_token_v3.json" );
            if ( File.Exists( path ) )
            {
                return path;
            }
        }
        throw new TestFailure( "standard/vectors/connect_token_v3.json not found above the working directory" );
    }

    static JsonElement LoadFile()
    {
        using JsonDocument document = JsonDocument.Parse( File.ReadAllText( VectorsPath() ) );
        JsonElement root = document.RootElement.Clone();
        Check( root.GetProperty( "version" ).GetString() == ConnectToken.WireVersion.ToString( "x8", null ), "vectors file version" );
        return root;
    }

    static List<JsonElement> LoadVectors()
    {
        List<JsonElement> vectors = LoadFile().GetProperty( "vectors" ).EnumerateArray().ToList();
        Check( vectors.Count >= 4, "at least four vectors" );
        return vectors;
    }

    static byte[] MasterKey() => Unhex( LoadFile(), "master_key", ConnectToken.KeyBytes );

    // a vector's server key: an empty server_id is the development server key
    static byte[] VectorServerKey( JsonElement v )
    {
        string serverId = v.GetProperty( "server_id" ).GetString() ?? "";
        return serverId.Length == 0 ? ConnectToken.DevServerKey.ToArray() : ConnectToken.DeriveServerKey( MasterKey(), serverId );
    }

    // ---------------------------------------------------------------------
    // XChaCha20-Poly1305 (IETF) built from HChaCha20 and .NET's own
    // ChaCha20-Poly1305: subkey = HChaCha20(key, nonce[0..16]), then
    // ChaCha20-Poly1305 with the nonce 00000000 || nonce[16..24]
    // (draft-irtf-cfrg-xchacha, section 2.3)

    static uint Rotl( uint x, int n ) => ( x << n ) | ( x >> ( 32 - n ) );

    static void QuarterRound( uint[] s, int a, int b, int c, int d )
    {
        s[a] += s[b]; s[d] = Rotl( s[d] ^ s[a], 16 );
        s[c] += s[d]; s[b] = Rotl( s[b] ^ s[c], 12 );
        s[a] += s[b]; s[d] = Rotl( s[d] ^ s[a], 8 );
        s[c] += s[d]; s[b] = Rotl( s[b] ^ s[c], 7 );
    }

    static byte[] HChaCha20( byte[] key, ReadOnlySpan<byte> nonce16 )
    {
        uint[] s = new uint[16];
        s[0] = 0x61707865; s[1] = 0x3320646e; s[2] = 0x79622d32; s[3] = 0x6b206574;
        for ( int i = 0; i < 8; i++ )
        {
            s[4 + i] = BinaryPrimitives.ReadUInt32LittleEndian( key.AsSpan( i * 4 ) );
        }
        for ( int i = 0; i < 4; i++ )
        {
            s[12 + i] = BinaryPrimitives.ReadUInt32LittleEndian( nonce16.Slice( i * 4 ) );
        }
        for ( int round = 0; round < 10; round++ )
        {
            QuarterRound( s, 0, 4, 8, 12 ); QuarterRound( s, 1, 5, 9, 13 ); QuarterRound( s, 2, 6, 10, 14 ); QuarterRound( s, 3, 7, 11, 15 );
            QuarterRound( s, 0, 5, 10, 15 ); QuarterRound( s, 1, 6, 11, 12 ); QuarterRound( s, 2, 7, 8, 13 ); QuarterRound( s, 3, 4, 9, 14 );
        }
        byte[] subkey = new byte[32];
        for ( int i = 0; i < 4; i++ )
        {
            BinaryPrimitives.WriteUInt32LittleEndian( subkey.AsSpan( i * 4 ), s[i] );
            BinaryPrimitives.WriteUInt32LittleEndian( subkey.AsSpan( 16 + i * 4 ), s[12 + i] );
        }
        return subkey;
    }

    static byte[] IndependentSeal( byte[] block, byte[] nonce, byte[] associatedData, byte[] key )
    {
        Check( ChaCha20Poly1305.IsSupported, "this platform has no ChaCha20Poly1305, so the independent seal cannot run" );
        byte[] subkey = HChaCha20( key, nonce.AsSpan( 0, 16 ) );
        byte[] ietfNonce = new byte[12];
        nonce.AsSpan( 16, 8 ).CopyTo( ietfNonce.AsSpan( 4 ) );
        byte[] sealedBlock = new byte[block.Length + ConnectToken.TagBytes];
        using ( ChaCha20Poly1305 aead = new ChaCha20Poly1305( subkey ) )
        {
            aead.Encrypt( ietfNonce, block, sealedBlock.AsSpan( 0, block.Length ), sealedBlock.AsSpan( block.Length ), associatedData );
        }
        return sealedBlock;
    }

    // the independent seal against the draft's own known answers: HChaCha20
    // (section 2.2.1) and the XChaCha20-Poly1305 AEAD (appendix A.3.1)

    static void test_independent_seal_matches_draft()
    {
        byte[] key = Enumerable.Range( 0, 32 ).Select( i => (byte) i ).ToArray();
        Check( HChaCha20( key, Convert.FromHexString( "000000090000004a0000000031415927" ) ).AsSpan()
               .SequenceEqual( Convert.FromHexString( "82413b4227b27bfed30e42508a877d73a0f9e4d58a74a853c12ec41326d3ecdc" ) ), "HChaCha20 test vector" );
        byte[] aeadKey = Enumerable.Range( 0x80, 32 ).Select( i => (byte) i ).ToArray();
        byte[] nonce = Enumerable.Range( 0x40, 24 ).Select( i => (byte) i ).ToArray();
        byte[] message = System.Text.Encoding.ASCII.GetBytes( "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it." );
        byte[] sealedMessage = IndependentSeal( message, nonce, Convert.FromHexString( "50515253c0c1c2c3c4c5c6c7" ), aeadKey );
        string hex = Convert.ToHexString( sealedMessage ).ToLowerInvariant();
        Check( hex.StartsWith( "bd6d179d3e83d43b9576579493c0e939572a1700252bfaccbed2902c21396cbb", StringComparison.Ordinal ) &&
               hex.EndsWith( "c0875924c1c7987947deafd8780acf49", StringComparison.Ordinal ), "XChaCha20-Poly1305 test vector" );
        Check( ConnectToken.Seal( message, nonce, Convert.FromHexString( "50515253c0c1c2c3c4c5c6c7" ), aeadKey ).AsSpan().SequenceEqual( sealedMessage ), "libsodium agrees with the independent seal" );
    }

    // ---------------------------------------------------------------------

    static void test_server_key_derivations()
    {
        JsonElement root = LoadFile();
        byte[] masterKey = Unhex( root, "master_key", ConnectToken.KeyBytes );
        int count = 0;
        foreach ( JsonElement d in root.GetProperty( "derivations" ).EnumerateArray() )
        {
            string serverId = d.GetProperty( "server_id" ).GetString() ?? "";
            byte[] serverKey = ConnectToken.DeriveServerKey( masterKey, serverId );
            Check( serverKey.AsSpan().SequenceEqual( Unhex( d, "server_key", ConnectToken.KeyBytes ) ), $"server key of \"{serverId}\": {Convert.ToHexString( serverKey ).ToLowerInvariant()}" );
            Check( ConnectToken.ServerKeyId( serverKey ).AsSpan().SequenceEqual( Unhex( d, "server_key_id", ConnectToken.ServerKeyIdBytes ) ), $"server key id of \"{serverId}\"" );
            count++;
        }
        Check( count >= 4, "at least four derivations" );
        foreach ( int bytes in new[] { 0, ConnectToken.ServerIdMaxBytes + 1 } )
        {
            bool refused = false;
            try { ConnectToken.DeriveServerKey( masterKey, new byte[bytes] ); }
            catch ( ArgumentException ) { refused = true; }
            Check( refused, $"a server id of {bytes} bytes was accepted" );
        }
    }

    static void test_connect_token_vectors()
    {
        foreach ( JsonElement v in LoadVectors() )
        {
            string name = v.GetProperty( "name" ).GetString() ?? "";
            byte[] serverKey = VectorServerKey( v );
            Check( serverKey.AsSpan().SequenceEqual( Unhex( v, "server_key", ConnectToken.KeyBytes ) ), $"{name}: server key" );
            Check( ConnectToken.ServerKeyId( serverKey ).AsSpan().SequenceEqual( Unhex( v, "server_key_id", ConnectToken.ServerKeyIdBytes ) ), $"{name}: server key id" );
            ConnectData publicFields = new ConnectData
            {
                ProtocolId = UnhexUInt64( v, "protocol_id" ),
                CreateTimestamp = UnhexUInt64( v, "create_timestamp" ),
                ExpireTimestamp = UnhexUInt64( v, "expire_timestamp" ),
                TimeoutSeconds = BinaryPrimitives.ReadInt32BigEndian( Unhex( v, "timeout_seconds", 4 ) ),
                AddressFlags = Unhex( v, "address_flags", 1 )[0],
                Ipv4Address = Unhex( v, "ipv4_address", 6 ),
                Ipv6Address = Unhex( v, "ipv6_address", 18 ),
            };
            ConnectTokenPrivate privateFields = new ConnectTokenPrivate
            {
                ClientId = UnhexUInt64( v, "client_id" ),
                ClientToServerKey = Unhex( v, "client_to_server_key", 32 ),
                ServerToClientKey = Unhex( v, "server_to_client_key", 32 ),
                UserData = Unhex( v, "user_data", 64 ),
            };
            byte[] nonce = Unhex( v, "token_nonce", ConnectToken.NonceBytes );
            byte[] expected = Unhex( v, "token", ConnectToken.ConnectTokenBytes );

            byte[] token = ConnectToken.Write( publicFields, privateFields, serverKey, nonce, ConnectToken.Seal );
            Check( token.AsSpan().SequenceEqual( expected ), $"{name}: token differs from the vector: {Convert.ToHexString( token ).ToLowerInvariant()}" );
            byte[] independent = ConnectToken.Write( publicFields, privateFields, serverKey, nonce, IndependentSeal );
            Check( independent.AsSpan().SequenceEqual( expected ), $"{name}: the independent seal differs from the vector" );

            Check( ConnectToken.Open( expected, serverKey, out ConnectTokenPrivate? opened ) == TokenRefusal.None, $"{name}: the vector opens under its server key" );
            Check( opened!.ClientId == privateFields.ClientId && opened.ClientToServerKey.AsSpan().SequenceEqual( privateFields.ClientToServerKey ) &&
                   opened.ServerToClientKey.AsSpan().SequenceEqual( privateFields.ServerToClientKey ) && opened.UserData.AsSpan().SequenceEqual( privateFields.UserData ), $"{name}: opened fields" );
            Check( ConnectToken.Parse( Convert.ToBase64String( expected ) ) is byte[] parsed && parsed.AsSpan().SequenceEqual( expected ), $"{name}: the 416 character string parses" );
        }
    }

    // the address strings that encode to each vector's address fields

    static void test_server_addresses_match_vectors()
    {
        Dictionary<string, string[]> addresses = new Dictionary<string, string[]>
        {
            ["ipv4_appendix_inputs"] = new[] { "127.0.0.1:40000" },
            ["ipv6_loopback_counting_user_data"] = new[] { "[::1]:50000" },
            ["dual_stack_negative_timeout"] = new[] { "10.0.0.1:1", "[2001:db8::1]:65535" },
            ["extreme_values_text_user_data"] = new[] { "255.255.255.255:65535" },
        };
        foreach ( JsonElement v in LoadVectors() )
        {
            string name = v.GetProperty( "name" ).GetString() ?? "";
            Check( addresses.ContainsKey( name ), $"no address strings for vector {name}" );
            ConnectData publicFields = new ConnectData();
            ConnectToken.WriteServerAddresses( publicFields, addresses[name] );
            Check( publicFields.AddressFlags == Unhex( v, "address_flags", 1 )[0] &&
                   publicFields.Ipv4Address.AsSpan().SequenceEqual( Unhex( v, "ipv4_address", 6 ) ) &&
                   publicFields.Ipv6Address.AsSpan().SequenceEqual( Unhex( v, "ipv6_address", 18 ) ), $"{name}: addresses encode differently" );
        }
    }

    static void test_server_addresses_refused()
    {
        string[][] lists =
        {
            Array.Empty<string>(),
            new[] { "127.0.0.1:1", "[::1]:1", "10.0.0.1:1" },
            new[] { "127.0.0.1:1", "10.0.0.1:1" },
            new[] { "[::1]:1", "[::2]:1" },
            new[] { "127.0.0.1" },
            new[] { "127.0.0.1:0" },
            new[] { "localhost:40000" },
            new[] { "[fe80::1%en0]:40000" },
            new[] { "1:40000" },
            new[] { "::1:40000" },
        };
        foreach ( string[] list in lists )
        {
            bool refused = false;
            try { ConnectToken.WriteServerAddresses( new ConnectData(), list ); }
            catch ( ArgumentException ) { refused = true; }
            Check( refused, $"[{string.Join( ',', list )}] was accepted" );
        }
    }

    // every refusal of t6.4, in its order, and a connect token v2 refused
    // before any field of it is read

    static void test_open_refusals()
    {
        JsonElement v = LoadVectors()[0];
        byte[] serverKey = VectorServerKey( v );
        byte[] token = Unhex( v, "token", ConnectToken.ConnectTokenBytes );
        byte[] otherKey = ConnectToken.DeriveServerKey( MasterKey(), "another server" );

        byte[] v2 = new byte[ConnectToken.ConnectTokenV2Bytes];
        BinaryPrimitives.WriteUInt32LittleEndian( v2, ConnectToken.WireVersionV2 );
        Check( ConnectToken.Open( v2, serverKey, out _ ) == TokenRefusal.WrongLength, "a connect token v2 is refused by its length" );
        Check( ConnectToken.Parse( Convert.ToBase64String( v2 ) ) == null, "a connect token v2 string (768 characters) is refused" );
        Check( ConnectToken.Parse( Convert.ToBase64String( token ) + "=" ) == null && ConnectToken.Parse( new string( '!', ConnectToken.ConnectTokenStringChars ) ) == null, "a bad token string is refused" );

        byte[] changed = token.ToArray();
        BinaryPrimitives.WriteUInt32LittleEndian( changed, ConnectToken.WireVersionV2 );
        Check( ConnectToken.Open( changed, serverKey, out _ ) == TokenRefusal.WrongVersion, "the connect token v2 version at connect token v3 length is refused" );

        foreach ( byte flags in new byte[] { 0x00, 0x05, 0x80 } )
        {
            changed = token.ToArray();
            changed[ConnectToken.OffsetAddressFlags] = flags;
            Check( ConnectToken.Open( changed, serverKey, out _ ) == TokenRefusal.BadAddressFlags, $"address flags {flags:x2} are refused" );
        }
        for ( int i = ConnectToken.OffsetPad; i < ConnectToken.OffsetServerKeyId; i++ )
        {
            changed = token.ToArray();
            changed[i] = 1;
            Check( ConnectToken.Open( changed, serverKey, out _ ) == TokenRefusal.NonzeroPad, $"pad byte {i} is refused" );
        }
        Check( ConnectToken.Open( token, otherKey, out _ ) == TokenRefusal.WrongServerKeyId, "another server's key refuses at the key id" );

        // a public field changed after sealing, and a key id rewritten to
        // the other server's, both fail the open
        changed = token.ToArray();
        BinaryPrimitives.WriteUInt64LittleEndian( changed.AsSpan( 20 ), BinaryPrimitives.ReadUInt64LittleEndian( changed.AsSpan( 20 ) ) + 1 );
        Check( ConnectToken.Open( changed, serverKey, out _ ) == TokenRefusal.CouldNotOpen, "a raised expire timestamp fails the open" );
        changed = token.ToArray();
        ConnectToken.ServerKeyId( otherKey ).CopyTo( changed, ConnectToken.OffsetServerKeyId );
        Check( ConnectToken.Open( changed, otherKey, out _ ) == TokenRefusal.CouldNotOpen, "a rewritten key id fails the open" );

        // every bit of the connect data is covered
        for ( int bit = 0; bit < ConnectToken.ConnectDataBytes * 8; bit++ )
        {
            changed = token.ToArray();
            changed[bit / 8] ^= (byte) ( 1 << ( bit % 8 ) );
            Check( ConnectToken.Open( changed, serverKey, out _ ) != TokenRefusal.None, $"connect data bit {bit} flipped is accepted" );
        }
    }

    static Func<string, string?> Environment( Dictionary<string, string> values ) => name => values.TryGetValue( name, out string? value ) ? value : null;

    static byte[] Counting( int bytes, byte start ) => Enumerable.Range( 0, bytes ).Select( i => (byte) ( start + i ) ).ToArray();

    // a production mint (a random nonce and keys) opens with the server's
    // own key, and with no other

    static void test_generated_token_opens()
    {
        byte[] masterKey = MasterKey();
        foreach ( bool development in new[] { true, false } )
        {
            Dictionary<string, string> values = new Dictionary<string, string>
            {
                ["ROCKETNET_BACKEND_SERVER_ID"] = "server-1",
                ["ROCKETNET_BACKEND_SERVER_ADDRESSES"] = "127.0.0.1:40000,[::1]:40001",
            };
            if ( development )
            {
                values[BackendConfig.DevelopmentSetting] = "1";
            }
            else
            {
                values["ROCKETNET_BACKEND_MASTER_KEY"] = Convert.ToBase64String( masterKey );
            }
            BackendConfig config = BackendConfig.Read( Environment( values ) );
            Check( config.Development == development, "development mode is on only when asked for" );
            byte[] serverKey = config.ServerKey( config.ServerId!, null );
            byte[] expectedKey = development ? ConnectToken.DevServerKey : ConnectToken.DeriveServerKey( masterKey, "server-1" );
            Check( serverKey.AsSpan().SequenceEqual( expectedKey ), "the server key is the development key, or derived from the id" );

            // the two keys, then the nonce
            byte[] draws = Counting( 64 + ConnectToken.NonceBytes, 0x40 );
            int offset = 0;
            byte[] token = ConnectToken.Generate( config, config.ServerAddresses, serverKey, 0x0123456789abcdef, 1000,
                                                  buffer => { Array.Copy( draws, offset, buffer, 0, buffer.Length ); offset += buffer.Length; }, ConnectToken.Seal );
            Check( token.Length == ConnectToken.ConnectTokenBytes && Convert.ToBase64String( token ).Length == ConnectToken.ConnectTokenStringChars, "token size" );
            Check( BinaryPrimitives.ReadUInt32LittleEndian( token.AsSpan( 0 ) ) == ConnectToken.WireVersion &&
                   BinaryPrimitives.ReadUInt64LittleEndian( token.AsSpan( 4 ) ) == BackendConfig.ExampleProtocolId &&
                   BinaryPrimitives.ReadUInt64LittleEndian( token.AsSpan( 12 ) ) == 1000 &&
                   BinaryPrimitives.ReadUInt64LittleEndian( token.AsSpan( 20 ) ) == 1030 &&
                   BinaryPrimitives.ReadInt32LittleEndian( token.AsSpan( 28 ) ) == 10 &&
                   token[32] == ( ConnectToken.AddressFlagIpv4 | ConnectToken.AddressFlagIpv6 ) &&
                   token.AsSpan( ConnectToken.OffsetNonce, ConnectToken.NonceBytes ).SequenceEqual( draws.AsSpan( 64 ) ), "public fields" );
            Check( ConnectToken.Open( token, serverKey, out ConnectTokenPrivate? opened ) == TokenRefusal.None, "the token opens under the server's key" );
            Check( opened!.ClientId == 0x0123456789abcdef &&
                   opened.ClientToServerKey.Concat( opened.ServerToClientKey ).SequenceEqual( draws.Take( 64 ) ) &&
                   token.AsSpan( ConnectToken.OffsetClientToServerKey, 64 ).SequenceEqual( draws.AsSpan( 0, 64 ) ), "private block and clear keys" );
            byte[] otherKey = development ? ConnectToken.DeriveServerKey( masterKey, "server-1" ) : ConnectToken.DevServerKey;
            Check( ConnectToken.Open( token, otherKey, out _ ) == TokenRefusal.WrongServerKeyId, "the token does not open under another key" );
        }
    }

    static void test_config_refused()
    {
        string masterKey = Convert.ToBase64String( MasterKey() );
        Dictionary<string, string>[] cases =
        {
            new(),
            new() { ["ROCKETNET_BACKEND_SERVER_ID"] = "s" },
            new() { ["ROCKETNET_BACKEND_SERVER_ADDRESSES"] = "127.0.0.1:40000", ["ROCKETNET_BACKEND_MASTER_KEY"] = masterKey },
            new() { ["ROCKETNET_BACKEND_SERVER_ID"] = "s", [BackendConfig.DevelopmentSetting] = "2" },
            new() { ["ROCKETNET_BACKEND_SERVER_ID"] = "s", [BackendConfig.DevelopmentSetting] = "1", ["ROCKETNET_BACKEND_PRIVATE_KEY"] = Convert.ToBase64String( new byte[64] ) },
            new() { ["ROCKETNET_BACKEND_SERVER_ID"] = "s", [BackendConfig.DevelopmentSetting] = "1", ["ROCKETNET_BACKEND_SERVER_PUBLIC_KEY"] = Convert.ToBase64String( new byte[32] ) },
            new() { ["ROCKETNET_BACKEND_SERVER_ID"] = "s", ["ROCKETNET_BACKEND_MASTER_KEY"] = "AAAA" },
            new() { ["ROCKETNET_BACKEND_SERVER_ID"] = "s", ["ROCKETNET_BACKEND_MASTER_KEY"] = Convert.ToBase64String( new byte[32] ) },
            new() { ["ROCKETNET_BACKEND_SERVER_ID"] = new string( 'x', 65 ), ["ROCKETNET_BACKEND_MASTER_KEY"] = masterKey },
            new() { ["ROCKETNET_BACKEND_SERVER_ID"] = "s", [BackendConfig.DevelopmentSetting] = "1", ["ROCKETNET_BACKEND_PROTOCOL_ID"] = "0" },
            new() { ["ROCKETNET_BACKEND_SERVER_ID"] = "s", [BackendConfig.DevelopmentSetting] = "1", ["ROCKETNET_BACKEND_SERVER_ADDRESSES"] = "127.0.0.1:1,10.0.0.1:1" },
            new() { ["ROCKETNET_BACKEND_SERVER_ID"] = "s", [BackendConfig.DevelopmentSetting] = "1", ["ROCKETNET_BACKEND_PORT"] = "65536" },
            new() { ["ROCKETNET_BACKEND_SERVER_ID"] = "s", [BackendConfig.DevelopmentSetting] = "1", ["ROCKETNET_BACKEND_TOKEN_EXPIRE_SECONDS"] = "0" },
            new() { ["ROCKETNET_BACKEND_SERVER_ID"] = "s", [BackendConfig.DevelopmentSetting] = "1", ["ROCKETNET_BACKEND_TOKEN_TIMEOUT_SECONDS"] = "-1" },
        };
        foreach ( Dictionary<string, string> values in cases )
        {
            bool refused = false;
            try { BackendConfig.Read( Environment( values ) ); }
            catch ( ArgumentException ) { refused = true; }
            Check( refused, $"{{{string.Join( ", ", values.Select( pair => pair.Key + "=" + pair.Value ) )}}} was accepted" );
        }
    }

    // t19.2 rule 1: development mode only when asked for. With no master key
    // and no ROCKETNET_BACKEND_DEVELOPMENT=1 the backend refuses to start,
    // and never falls back to the development key; a host key is taken
    // only in development mode, with or without a master key

    static void test_development_mode_only_when_asked()
    {
        string masterKey = Convert.ToBase64String( MasterKey() );
        foreach ( string? setting in new[] { null, "", "0" } )
        {
            Dictionary<string, string> values = new Dictionary<string, string>();
            if ( setting != null )
            {
                values[BackendConfig.DevelopmentSetting] = setting;
            }
            foreach ( bool requireServer in new[] { false, true } )
            {
                if ( requireServer )
                {
                    values["ROCKETNET_BACKEND_SERVER_ID"] = "s";
                }
                bool refused = false;
                try { BackendConfig.Read( Environment( values ), requireServer ); }
                catch ( ArgumentException ) { refused = true; }
                Check( refused, $"no master key and {BackendConfig.DevelopmentSetting}={setting ?? "(unset)"} started" );
            }
            values["ROCKETNET_BACKEND_MASTER_KEY"] = masterKey;
            BackendConfig production = BackendConfig.Read( Environment( values ) );
            Check( !production.Development, "a master key alone is not development mode" );
        }

        // a config built by hand with neither still never hands out the development key
        bool neither = false;
        try { new BackendConfig().ServerKey( "s", null ); }
        catch ( ArgumentException ) { neither = true; }
        Check( neither, "a backend with no master key and no development mode gave a server key" );

        string hostKey = Convert.ToBase64String( Counting( ConnectToken.KeyBytes, 0x20 ) );
        BackendConfig both = BackendConfig.Read( Environment( new Dictionary<string, string> { ["ROCKETNET_BACKEND_MASTER_KEY"] = masterKey, [BackendConfig.DevelopmentSetting] = "1" } ), requireServer: false );
        Check( both.Development && both.ServerKey( "s", hostKey ).AsSpan().SequenceEqual( Convert.FromBase64String( hostKey ) ) &&
               both.ServerKey( "s", null ).AsSpan().SequenceEqual( ConnectToken.DeriveServerKey( MasterKey(), "s" ) ), "development mode with a master key: a host key is taken, else the key is derived" );
        BackendConfig production2 = BackendConfig.Read( Environment( new Dictionary<string, string> { ["ROCKETNET_BACKEND_MASTER_KEY"] = masterKey } ), requireServer: false );
        bool refusedHostKey = false;
        try { production2.ServerKey( "s", hostKey ); }
        catch ( KeyRegistrationRefusedException ) { refusedHostKey = true; }
        Check( refusedHostKey, "a host key outside development mode is refused as a key registration (403)" );
    }

    static void test_keygen_prints_one_master_key()
    {
        byte[] key = Counting( ConnectToken.KeyBytes, 0x10 );
        using StringWriter output = new StringWriter();
        BackendKeys.Write( output, buffer => key.CopyTo( buffer, 0 ) );
        string[] lines = output.ToString().Split( '\n', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries );
        Check( lines.Length == 1 && lines[0] == "ROCKETNET_BACKEND_MASTER_KEY=" + Convert.ToBase64String( key ), "keygen emits one master key assignment" );
        BackendConfig config = BackendConfig.Read( Environment( new Dictionary<string, string> { ["ROCKETNET_BACKEND_MASTER_KEY"] = lines[0].Split( '=', 2 )[1] } ), requireServer: false );
        Check( config.MasterKey != null && config.MasterKey.AsSpan().SequenceEqual( key ), "the backend reads the key keygen prints" );
    }

    static readonly string[] PortZero = { "127.0.0.1:0" };

    static void test_server_registry()
    {
        byte[] masterKey = MasterKey();
        BackendConfig production = BackendConfig.Read( Environment( new Dictionary<string, string> { ["ROCKETNET_BACKEND_MASTER_KEY"] = Convert.ToBase64String( masterKey ) } ), requireServer: false );
        BackendConfig development = BackendConfig.Read( Environment( new Dictionary<string, string> { [BackendConfig.DevelopmentSetting] = "1" } ), requireServer: false );
        Check( production.ServerId == null && development.ServerId == null && development.Development && !production.Development, "service starts with an empty registry" );

        ServerRegistry registry = new ServerRegistry( production, count => count - 1 );
        Check( registry.Random() == null, "empty registry" );
        string[] addressA = { "127.0.0.1:40000" };
        string[] addressB = { "127.0.0.1:40001" };
        string[] addressC = { "[::1]:40002" };
        registry.Register( "one", addressA );
        registry.Register( "one", addressB );
        RegisteredServer? server = registry.Random();
        Check( server != null && server.Addresses.SequenceEqual( addressB ) && server.Key.SequenceEqual( ConnectToken.DeriveServerKey( masterKey, "one" ) ), "re-registration replaces; the key is derived from the id" );
        registry.Register( "two", addressC );
        server = registry.Random();
        Check( server != null && server.Addresses.SequenceEqual( addressC ) && server.Key.SequenceEqual( ConnectToken.DeriveServerKey( masterKey, "two" ) ), "selection in id order" );

        string hostKey = Convert.ToBase64String( Counting( ConnectToken.KeyBytes, 0x20 ) );
        (string What, Action Register)[] refusals =
        {
            ( "invalid address", () => registry.Register( "bad", PortZero ) ),
            ( "null address", () => registry.Register( "bad", new string[] { null! } ) ),
            ( "empty id", () => registry.Register( "", addressA ) ),
            ( "65 byte id", () => registry.Register( new string( 'x', 65 ), addressA ) ),
            ( "a host key in production", () => registry.Register( "bad", addressA, hostKey ) ),
            ( "a connect token v2 public key", () => registry.Register( "bad", addressA, null, hostKey ) ),
        };
        foreach ( (string what, Action register) in refusals )
        {
            bool refused = false;
            try { register(); }
            catch ( ArgumentException ) { refused = true; }
            Check( refused, $"{what} was accepted" );
        }
        Check( !registry.Has( "bad" ), "a refused registration registers nothing" );

        // development mode: a key the host registers, else the development key
        ServerRegistry local = new ServerRegistry( development, count => count - 1 );
        local.Register( "host", addressA, hostKey );
        Check( local.Random()!.Key.SequenceEqual( Convert.FromBase64String( hostKey ) ), "a registered host key is used" );
        local.Register( "keyless", addressB );
        Check( local.Random()!.Key.SequenceEqual( ConnectToken.DevServerKey ), "a server that registers no key gets the development key" );
        foreach ( string bad in new[] { "AAAA", Convert.ToBase64String( new byte[32] ) } )
        {
            bool refused = false;
            try { local.Register( "host", addressA, bad ); }
            catch ( ArgumentException ) { refused = true; }
            Check( refused, $"host key {bad} was accepted" );
        }
    }

    static void test_listen_address()
    {
        BackendConfig config = BackendConfig.Read( Environment( new Dictionary<string, string> { [BackendConfig.DevelopmentSetting] = "1" } ), requireServer: false );
        Check( config.ListenAddress == "127.0.0.1" && config.ListenAddressIsLoopback, "default listen address is loopback" );
        config = BackendConfig.Read( Environment( new Dictionary<string, string> { [BackendConfig.DevelopmentSetting] = "1", ["ROCKETNET_BACKEND_LISTEN_ADDRESS"] = "0.0.0.0" } ), requireServer: false );
        Check( config.ListenAddress == "0.0.0.0" && !config.ListenAddressIsLoopback, "explicit listen address is honoured" );
        config = BackendConfig.Read( Environment( new Dictionary<string, string> { [BackendConfig.DevelopmentSetting] = "1", ["ROCKETNET_BACKEND_LISTEN_ADDRESS"] = "::1" } ), requireServer: false );
        Check( config.ListenAddress == "::1" && config.ListenAddressIsLoopback, "::1 is loopback" );
        try
        {
            BackendConfig.Read( Environment( new Dictionary<string, string> { [BackendConfig.DevelopmentSetting] = "1", ["ROCKETNET_BACKEND_LISTEN_ADDRESS"] = "not-an-address" } ), requireServer: false );
            Check( false, "a bad listen address is refused" );
        }
        catch ( ArgumentException )
        {
        }
    }

    // a mint that fails, at any random fill (the two keys, then the nonce)
    // or at the seal, leaves no key byte in the arrays it filled or in the
    // plain private block it sealed

    static void test_failed_mint_wipes_the_keys()
    {
        BackendConfig config = BackendConfig.Read( Environment( new Dictionary<string, string> { ["ROCKETNET_BACKEND_SERVER_ID"] = "s", [BackendConfig.DevelopmentSetting] = "1" } ) );
        for ( int fail = 1; fail <= 4; fail++ )
        {
            List<byte[]> handed = new List<byte[]>();
            byte[]? sealedPlain = null;
            bool threw = false;
            try
            {
                ConnectToken.Generate( config, config.ServerAddresses, ConnectToken.DevServerKey, 1, 1000, buffer =>
                {
                    handed.Add( buffer );
                    if ( handed.Count == fail )
                    {
                        buffer.AsSpan( 0, buffer.Length / 2 ).Fill( 0x5a );
                        throw new CryptographicException( "planted random failure" );
                    }
                    buffer.AsSpan().Fill( 0x5a );
                }, ( block, nonce, associatedData, serverKey ) =>
                {
                    sealedPlain = block;
                    throw new CryptographicException( "planted seal failure" );
                } );
            }
            catch ( CryptographicException )
            {
                threw = true;
            }
            Check( threw, $"failure {fail}: the mint did not fail" );
            Check( handed.Count == Math.Min( fail, 3 ), $"failure {fail}: {handed.Count} random fills" );
            // the first two fills are keys; the third is the nonce, which is public
            foreach ( byte[] key in handed.Take( 2 ) )
            {
                Check( key.Length == ConnectToken.KeyBytes && key.AsSpan().IndexOfAnyExcept( (byte) 0 ) < 0, $"failure {fail}: a key still holds {Convert.ToHexString( key )}" );
            }
            Check( fail <= 3 ? sealedPlain == null : sealedPlain != null && sealedPlain.AsSpan().IndexOfAnyExcept( (byte) 0 ) < 0,
                   $"failure {fail}: the plain private block was not wiped" );
        }
    }

    static int Main()
    {
        (string, Action)[] tests =
        {
            ( nameof( test_independent_seal_matches_draft ), test_independent_seal_matches_draft ),
            ( nameof( test_server_key_derivations ), test_server_key_derivations ),
            ( nameof( test_connect_token_vectors ), test_connect_token_vectors ),
            ( nameof( test_server_addresses_match_vectors ), test_server_addresses_match_vectors ),
            ( nameof( test_server_addresses_refused ), test_server_addresses_refused ),
            ( nameof( test_open_refusals ), test_open_refusals ),
            ( nameof( test_generated_token_opens ), test_generated_token_opens ),
            ( nameof( test_failed_mint_wipes_the_keys ), test_failed_mint_wipes_the_keys ),
            ( nameof( test_config_refused ), test_config_refused ),
            ( nameof( test_development_mode_only_when_asked ), test_development_mode_only_when_asked ),
            ( nameof( test_keygen_prints_one_master_key ), test_keygen_prints_one_master_key ),
            ( nameof( test_server_registry ), test_server_registry ),
            ( nameof( test_listen_address ), test_listen_address ),
            ( nameof( UsersTests.test_mock_ticket ), UsersTests.test_mock_ticket ),
            ( nameof( UsersTests.test_user_hash ), UsersTests.test_user_hash ),
            ( nameof( UsersTests.test_cross_backend_vectors ), UsersTests.test_cross_backend_vectors ),
            ( nameof( UsersTests.test_whitelist ), UsersTests.test_whitelist ),
            ( nameof( UsersTests.test_match_routes ), UsersTests.test_match_routes ),
        };
        foreach ( ( string name, Action test ) in tests )
        {
            Console.WriteLine( name );
            try
            {
                test();
            }
            catch ( TestFailure e )
            {
                Console.WriteLine( $"FAIL: {e.Message}" );
                return 1;
            }
            catch ( UsersTests.TestFailure e )
            {
                Console.WriteLine( $"FAIL: {e.Message}" );
                return 1;
            }
        }
        Console.WriteLine( $"PASS: {tests.Length} tests" );
        return 0;
    }
}
