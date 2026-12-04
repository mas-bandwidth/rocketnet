/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

    A very simple backend: it mints a RocketNet connect token for a
    signed-in player and returns it as base64. The C client passes the string to rocketnet_client_connect,
    and the token sends it to the one server it names. ConnectToken.cs
    writes the token.

    Keys and settings come from the environment (see README.md). The token
    is connect token v3: sealed with XChaCha20-Poly1305 under the one server's own
    key, which the backend derives from its master key
    (ROCKETNET_BACKEND_MASTER_KEY) and the server's id. With no master key
    it refuses to start, unless ROCKETNET_BACKEND_DEVELOPMENT=1 asks for
    development mode. Development mode lets a server register a key of its
    own over this unauthenticated HTTP, and with no master key it seals
    for any other server under the published development server key, which
    the standard prints, so ANYONE can mint tokens a server using it
    accepts. It is for local runs only, and a production server (built with
    ROCKETNET_DEV=0) refuses the development key at start.

    The player signs in with an auth provider (here a mock, Users.cs) and
    sends the ticket to POST /match. The backend checks the ticket, refuses
    a banned user, and mints a token whose client id is the user's hash, for
    one server whose whitelist then holds that user.
*/

using System;
using System.Globalization;
using System.IO;
using System.Security.Cryptography;
using System.Text.Json;
using System.Threading.Tasks;
using Microsoft.AspNetCore.Builder;
using Microsoft.AspNetCore.Hosting;
using Microsoft.AspNetCore.Http;
using RocketNet.Backend;

// Key generation needs no server configuration and starts no HTTP listener.
if ( args.Length == 1 && args[0] == "--keygen" )
{
    BackendKeys.Write( Console.Out, buffer => RandomNumberGenerator.Fill( buffer ) );
    return 0;
}
if ( args.Length != 0 && !( args.Length == 2 && args[0] == "--mint" ) )
{
    Console.Error.WriteLine( "usage: rocketnet-backend [--keygen | --mint <client id>]" );
    return 1;
}

BackendConfig config;
try
{
    config = BackendConfig.Read( Environment.GetEnvironmentVariable, requireServer: args.Length == 2 );
}
catch ( ArgumentException e )
{
    Console.Error.WriteLine( $"rocketnet-backend: error: {e.Message}" );
    return 1;
}
if ( config.Development )
{
    Console.Error.WriteLine( $"rocketnet-backend: WARNING: development mode ({BackendConfig.DevelopmentSetting}=1). DEVELOPMENT ONLY: PUT /servers/{{id}} takes a server key from anyone who can reach it. Never deploy it." );
    if ( config.MasterKey == null )
    {
        Console.Error.WriteLine( "rocketnet-backend: WARNING: no ROCKETNET_BACKEND_MASTER_KEY: a server registered without a key is minted for under the published development server key, so anyone can mint tokens it accepts. A production server (ROCKETNET_DEV=0) refuses that key." );
    }
}

// --mint <client id> prints one connect token and exits, instead of serving
if ( args.Length == 2 && args[0] == "--mint" )
{
    if ( !ulong.TryParse( args[1], NumberStyles.None, CultureInfo.InvariantCulture, out ulong clientId ) )
    {
        Console.Error.WriteLine( $"rocketnet-backend: error: --mint takes a decimal client id, not \"{args[1]}\"" );
        return 1;
    }
    byte[] serverKey = config.ServerKey( config.ServerId!, null );
    try
    {
        ulong now = (ulong) DateTimeOffset.UtcNow.ToUnixTimeSeconds();
        Console.WriteLine( Convert.ToBase64String( ConnectToken.Generate( config, config.ServerAddresses, serverKey, clientId, now, buffer => RandomNumberGenerator.Fill( buffer ), ConnectToken.Seal ) ) );
    }
    finally
    {
        CryptographicOperations.ZeroMemory( serverKey );
    }
    return 0;
}

WebApplicationBuilder builder = WebApplication.CreateSlimBuilder();
string listenHost = config.ListenAddress.Contains( ':' ) ? $"[{config.ListenAddress}]" : config.ListenAddress;
builder.WebHost.UseUrls( $"http://{listenHost}:{config.Port}" );
if ( !config.ListenAddressIsLoopback )
{
    Console.Error.WriteLine( $"rocketnet-backend: warning: listening on {config.ListenAddress}, not loopback: server registration and token issuance are unauthenticated here; production needs authenticated registration and player authorization" );
}
WebApplication app = builder.Build();

ServerRegistry registry = new ServerRegistry( config, RandomNumberGenerator.GetInt32 );
if ( config.ServerId != null )
{
    registry.Register( config.ServerId, config.ServerAddresses );
}

const int RegistrationBodyBytes = 4096;
async Task<(byte[] Data, bool TooLarge)> ReadRegistrationBody( Stream body )
{
    byte[] data = new byte[RegistrationBodyBytes + 1];
    int used = 0;
    while ( used < data.Length )
    {
        int count = await body.ReadAsync( data.AsMemory( used, data.Length - used ) );
        if ( count == 0 )
        {
            return ( data.AsSpan( 0, used ).ToArray(), false );
        }
        used += count;
    }
    return ( Array.Empty<byte>(), true );
}

app.MapPut( "/servers/{serverId}", async ( string serverId, HttpRequest request ) =>
{
    ( byte[] data, bool tooLarge ) = await ReadRegistrationBody( request.Body );
    if ( tooLarge )
    {
        return Results.StatusCode( StatusCodes.Status413PayloadTooLarge );
    }
    try
    {
        ServerRegistrationRequest registration = JsonSerializer.Deserialize<ServerRegistrationRequest>( data )
            ?? throw new ArgumentException( "empty server registration" );
        registry.Register( serverId, registration.Addresses, registration.ServerKey, registration.PublicKey );
        return Results.NoContent();
    }
    catch ( JsonException e )
    {
        return Results.BadRequest( $"invalid server registration: {e.Message}" );
    }
    catch ( KeyRegistrationRefusedException e )
    {
        return Results.Text( e.Message, "text/plain; charset=utf-8", statusCode: StatusCodes.Status403Forbidden );
    }
    catch ( ArgumentException e )
    {
        return Results.BadRequest( e.Message );
    }
} );

byte[] mockKey = Users.ReadSecretKey( Environment.GetEnvironmentVariable, "ROCKETNET_BACKEND_MOCK_PROVIDER_KEY", buffer => RandomNumberGenerator.Fill( buffer ), out _ );
byte[] hashKey = Users.ReadSecretKey( Environment.GetEnvironmentVariable, "ROCKETNET_BACKEND_USER_HASH_KEY", buffer => RandomNumberGenerator.Fill( buffer ), out bool hashKeySet );
if ( !hashKeySet )
{
    Console.Error.WriteLine( "rocketnet-backend: warning: ROCKETNET_BACKEND_USER_HASH_KEY is not set, so user hashes (client ids) change when the backend restarts" );
}
MockProvider mock = new MockProvider( mockKey );
UserRoutes routes = new UserRoutes( config, registry, new Users( hashKey ), mock, Users.VerifyWith( mock ),
                                    buffer => RandomNumberGenerator.Fill( buffer ), ConnectToken.Seal );
ulong Now() => (ulong) DateTimeOffset.UtcNow.ToUnixTimeSeconds();

IResult Answer( Reply reply, HttpResponse response )
{
    if ( reply.Status == StatusCodes.Status204NoContent )
    {
        return Results.NoContent();
    }
    if ( reply.Status != StatusCodes.Status200OK )
    {
        return Results.Text( reply.Text, "text/plain; charset=utf-8", statusCode: reply.Status );
    }
    // tickets, tokens and whitelists are never cached
    response.Headers.CacheControl = "no-store";
    return reply.Data != null ? Results.Bytes( reply.Data, "application/octet-stream" ) : Results.Text( reply.Text, "text/plain; charset=utf-8" );
}

app.MapGet( "/servers/{serverId}/whitelist", ( string serverId, HttpResponse response ) => Answer( routes.Whitelist( serverId ), response ) );
app.MapPost( "/mock/ticket/{userId}", ( string userId, HttpResponse response ) => Answer( routes.MockTicket( userId, Now() ), response ) );
app.MapPost( "/match", async ( HttpRequest request, HttpResponse response ) =>
{
    byte[] body = new byte[MockProvider.MaxTicketTextBytes + 3];
    int used = 0;
    int count;
    while ( used < body.Length && ( count = await request.Body.ReadAsync( body.AsMemory( used, body.Length - used ) ) ) > 0 )
    {
        used += count;
    }
    if ( used == body.Length )
    {
        return Results.Text( "the ticket is too long", "text/plain; charset=utf-8", statusCode: StatusCodes.Status400BadRequest );
    }
    return Answer( routes.Match( System.Text.Encoding.UTF8.GetString( body, 0, used ), Now() ), response );
} );
app.MapPut( "/bans/{provider}/{userId}", ( string provider, string userId, HttpResponse response ) => Answer( routes.Ban( provider, userId, true ), response ) );
app.MapDelete( "/bans/{provider}/{userId}", ( string provider, string userId, HttpResponse response ) => Answer( routes.Ban( provider, userId, false ), response ) );

Console.Error.WriteLine( $"rocketnet-backend: started backend on {listenHost}:{config.Port}" );
app.Run();
return 0;
