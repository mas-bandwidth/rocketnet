/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

using System;
using System.Collections.Generic;
using System.Linq;
using System.Text.Json.Serialization;

namespace RocketNet.Backend
{
    internal sealed class ServerRegistrationRequest
    {
        [JsonPropertyName( "addresses" )]
        public string[] Addresses { get; set; } = Array.Empty<string>();

        // a key the server's host drew itself (docs/KEYS.md flow 2);
        // development mode only. Omitted, the backend derives the key from
        // the server's id
        [JsonPropertyName( "server_key" )]
        public string? ServerKey { get; set; }

        // the connect token v2 registration's X25519 public key: refused, never ignored
        [JsonPropertyName( "public_key" )]
        public string? PublicKey { get; set; }
    }

    internal sealed class RegisteredServer
    {
        public string[] Addresses { get; }
        public byte[] Key { get; }

        public RegisteredServer( string[] addresses, byte[] key )
        {
            Addresses = addresses;
            Key = key;
        }
    }

    internal sealed class ServerRegistry
    {
        readonly object mutex = new object();
        readonly Dictionary<string, RegisteredServer> servers = new Dictionary<string, RegisteredServer>();
        readonly BackendConfig config;
        readonly Func<int, int> choose;

        public ServerRegistry( BackendConfig config, Func<int, int> choose )
        {
            this.config = config;
            this.choose = choose;
        }

        // registers server id at its addresses, with its key from
        // config.ServerKey: derived from the id, or the key its host
        // registered. Throws ArgumentException
        public void Register( string id, string[] addresses, string? serverKeyText = null, string? publicKeyText = null )
        {
            if ( !string.IsNullOrEmpty( publicKeyText ) )
            {
                throw new ArgumentException( "public_key is the connect token v2 registration, refused since v1.4.0: a server holds a symmetric server key, derived by the backend from the server id" );
            }
            if ( addresses == null )
            {
                throw new ArgumentException( "addresses is required" );
            }
            foreach ( string? address in addresses )
            {
                if ( string.IsNullOrWhiteSpace( address ) )
                {
                    throw new ArgumentException( "addresses contains an empty address" );
                }
            }
            ConnectToken.WriteServerAddresses( new ConnectData(), addresses );
            byte[] key = config.ServerKey( id ?? "", serverKeyText );
            RegisteredServer server = new RegisteredServer( addresses.ToArray(), key );
            lock ( mutex )
            {
                servers[id!] = server;
            }
        }

        public RegisteredServer? Random() => Pick()?.Server;

        // selects a registered server with choose, in id order so a choice
        // of index always names the same server, and returns its id with it
        public ( string Id, RegisteredServer Server )? Pick()
        {
            lock ( mutex )
            {
                if ( servers.Count == 0 )
                {
                    return null;
                }
                int index = choose( servers.Count );
                if ( index < 0 || index >= servers.Count )
                {
                    throw new InvalidOperationException( "failed to select a registered server" );
                }
                string id = servers.Keys.Order( StringComparer.Ordinal ).ElementAt( index );
                RegisteredServer server = servers[id];
                return ( id, new RegisteredServer( server.Addresses.ToArray(), server.Key.ToArray() ) );
            }
        }

        public bool Has( string id )
        {
            lock ( mutex )
            {
                return servers.ContainsKey( id );
            }
        }
    }
}
