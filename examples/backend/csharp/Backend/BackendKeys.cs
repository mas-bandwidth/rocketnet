/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

using System;
using System.IO;
using System.Security.Cryptography;

namespace RocketNet.Backend
{
    internal static class BackendKeys
    {
        // --keygen: one fresh 32 byte master key, as the one environment
        // assignment the backend reads. Every server key is derived from it
        // (docs/KEYS.md, flow 1). The entropy callback lets the unit fixture
        // supply a known key.
        public static void Write( TextWriter output, Action<byte[]> random )
        {
            byte[] masterKey = new byte[ConnectToken.KeyBytes];
            try
            {
                random( masterKey );
                output.WriteLine( $"ROCKETNET_BACKEND_MASTER_KEY={Convert.ToBase64String( masterKey )}" );
            }
            finally
            {
                CryptographicOperations.ZeroMemory( masterKey );
            }
        }
    }
}
