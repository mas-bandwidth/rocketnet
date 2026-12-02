/*
   RocketNet. Copyright 2026 Más Bandwidth LLC.
   Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

   A very simple backend: it mints a RocketNet connect token for a
   signed-in player and returns it as base64. The client passes the string to
   rocketnet_client_connect, and the token sends it to the one server it names.

   The token is the 312 byte version 3 connect token of standard/TRANSPORT.md
   t6, byte for byte the one the C library writes. It is symmetric: the
   private block is sealed with XChaCha20-Poly1305 under the one server's own
   32 byte server key, with the token's public fields as associated data. No
   signature and no public-key encryption is involved. Earlier token versions
   are never written: this backend writes version 3 only, and refuses the
   settings of the version 2 backend (a signing key, a server public key)
   rather than run without them.

   Server keys (t6.6, docs/KEYS.md). With ROCKETNET_BACKEND_MASTER_KEY set,
   each server's key is derived from the master key and the server's id, so
   a server registers only its addresses. With
   ROCKETNET_BACKEND_DEVELOPMENT=1 the backend also takes a key a host
   registers for its own server (PUT /servers/{id} with server_key), over an
   unauthenticated local route that is for development only, and a server
   registered without a key in development mode with no master key gets the
   published development server key, so ANYONE can mint tokens it accepts;
   a production server (built with ROCKETNET_DEV=0) refuses that key at
   start. With neither set, the backend refuses to start: it never falls
   back to a development credential on its own.

   The player signs in with an auth provider (here a mock, users.go) and
   sends the ticket to POST /match. The backend checks the ticket, refuses a
   banned user, and mints a token whose client id is the user's hash, for
   one server whose whitelist then holds that user.
*/

package main

import (
	"crypto/rand"
	"crypto/subtle"
	"encoding/base64"
	"encoding/binary"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"math/big"
	"net"
	"net/http"
	"net/netip"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"

	"golang.org/x/crypto/blake2b"
	"golang.org/x/crypto/chacha20poly1305"
)

// The version 3 connect token wire format (standard/TRANSPORT.md t3, t6).

const (
	wireVersion        = 0x1737BC9C
	connectTokenBytes  = 312
	connectDataBytes   = 248
	tokenADBytes       = 72 // the token associated data: connect data bytes 0 to 71
	privateBlockBytes  = 136
	sealedBlockBytes   = 152
	keyBytes           = 32 // a master key, a server key and a token key
	serverKeyIDBytes   = 8
	tokenNonceBytes    = 24
	userDataBytes      = 64
	maxServerIDBytes   = 64
	addressFlagIPv4    = 1 << 0
	addressFlagIPv6    = 1 << 1
	offsetZeroPad      = 57
	offsetServerKeyID  = 64
	offsetTokenNonce   = 72
	offsetSealedBlock  = 96
	offsetClientKeys   = connectDataBytes
	serverKeyLabel     = "RKTNSKEY"
	serverKeyIDLabel   = "RKTNKYID"
	tokenStringLength  = 416
	developmentSetting = "ROCKETNET_BACKEND_DEVELOPMENT"
)

// The published development server key (standard/TRANSPORT.md t19.2,
// ROCKETNET_DEV_SERVER_KEY). DEVELOPMENT ONLY: it is printed in the
// standard, so anyone can mint a token a server using it accepts and open
// every token sealed under it.

var devServerKey = [keyBytes]byte{
	0xd7, 0x80, 0x35, 0x84, 0xca, 0x62, 0x86, 0x1b, 0x1f, 0x23, 0x22, 0x1b,
	0xc1, 0xc0, 0xac, 0xde, 0xb0, 0x48, 0x17, 0x51, 0x11, 0xea, 0x1b, 0xda,
	0x15, 0x4f, 0x74, 0x8e, 0x65, 0x08, 0x4e, 0x80,
}

// the examples' protocol id (examples/dev_keys.h)
const exampleProtocolID = 0x52434b544e455431

// deriveServerKey is t6.6 form 1: BLAKE2b with a 32 byte output, keyed by
// the master key, over "RKTNSKEY" || server id, the id 1 to 64 bytes.
func deriveServerKey(masterKey *[keyBytes]byte, serverID string) ([keyBytes]byte, error) {
	var key [keyBytes]byte
	if len(serverID) < 1 || len(serverID) > maxServerIDBytes {
		return key, fmt.Errorf("a server id is 1 to %d bytes, not %d", maxServerIDBytes, len(serverID))
	}
	hash, err := blake2b.New256(masterKey[:])
	if err != nil {
		return key, err
	}
	io.WriteString(hash, serverKeyLabel)
	io.WriteString(hash, serverID)
	copy(key[:], hash.Sum(nil))
	return key, nil
}

// serverKeyID is t6.6 rule 3: the first 8 bytes of unkeyed BLAKE2b-256 over
// "RKTNKYID" || server key. It is public, and reveals nothing of the key.
func serverKeyID(serverKey *[keyBytes]byte) [serverKeyIDBytes]byte {
	hash, _ := blake2b.New256(nil)
	io.WriteString(hash, serverKeyIDLabel)
	hash.Write(serverKey[:])
	var id [serverKeyIDBytes]byte
	copy(id[:], hash.Sum(nil))
	return id
}

func isZeroKey(key *[keyBytes]byte) bool {
	return subtle.ConstantTimeCompare(key[:], make([]byte, keyBytes)) == 1
}

// The public fields of the connect data (t6.2): everything a server reads
// before it opens the sealed block, and the associated data of that seal.

type connectData struct {
	ProtocolID      uint64
	CreateTimestamp uint64
	ExpireTimestamp uint64
	TimeoutSeconds  int32
	AddressFlags    uint8
	IPv4Address     [6]byte  // a,b,c,d octets then the port little-endian
	IPv6Address     [18]byte // 8 uint16 groups little-endian then the port little-endian
}

// The private block (t6.1), sealed under the server key.

type connectTokenPrivate struct {
	ClientID          uint64
	ClientToServerKey [keyBytes]byte
	ServerToClientKey [keyBytes]byte
	UserData          [userDataBytes]byte
}

// seals the private block under the server key: XChaCha20-Poly1305 (IETF),
// libsodium's crypto_aead_xchacha20poly1305_ietf_encrypt, in production; the
// unit tests pass a seal that fails, to check a failed mint changes nothing

type sealFunction func(block []byte, nonce *[tokenNonceBytes]byte, associatedData []byte, serverKey *[keyBytes]byte) ([]byte, error)

func sealXChaCha20Poly1305(block []byte, nonce *[tokenNonceBytes]byte, associatedData []byte, serverKey *[keyBytes]byte) ([]byte, error) {
	aead, err := chacha20poly1305.NewX(serverKey[:])
	if err != nil {
		return nil, err
	}
	return aead.Seal(nil, nonce[:], block, associatedData), nil
}

func writeConnectTokenPrivate(private *connectTokenPrivate) []byte {
	block := make([]byte, privateBlockBytes)
	binary.LittleEndian.PutUint64(block[0:], private.ClientID)
	copy(block[8:], private.ClientToServerKey[:])
	copy(block[8+keyBytes:], private.ServerToClientKey[:])
	copy(block[8+keyBytes*2:], private.UserData[:])
	return block
}

// writeConnectToken writes the 312 byte token of t6.3 with the token nonce
// given: the connect data, the private block sealed under serverKey with
// connect data bytes 0 to 71 as associated data, then the clear token keys
func writeConnectToken(data *connectData, private *connectTokenPrivate, serverKey *[keyBytes]byte, nonce *[tokenNonceBytes]byte, seal sealFunction) ([]byte, error) {
	if isZeroKey(serverKey) {
		return nil, errors.New("the server key is all zero")
	}
	token := make([]byte, connectTokenBytes)
	binary.LittleEndian.PutUint32(token[0:], wireVersion)
	binary.LittleEndian.PutUint64(token[4:], data.ProtocolID)
	binary.LittleEndian.PutUint64(token[12:], data.CreateTimestamp)
	binary.LittleEndian.PutUint64(token[20:], data.ExpireTimestamp)
	binary.LittleEndian.PutUint32(token[28:], uint32(data.TimeoutSeconds))
	token[32] = data.AddressFlags
	copy(token[33:], data.IPv4Address[:])
	copy(token[39:], data.IPv6Address[:])
	// token[57:64] is the zero pad
	keyID := serverKeyID(serverKey)
	copy(token[offsetServerKeyID:], keyID[:])
	copy(token[offsetTokenNonce:], nonce[:])

	block := writeConnectTokenPrivate(private)
	sealed, err := seal(block, nonce, token[:tokenADBytes], serverKey)
	clear(block)
	if err != nil {
		return nil, fmt.Errorf("failed to seal the private block: %w", err)
	}
	if len(sealed) != sealedBlockBytes {
		return nil, fmt.Errorf("sealed block is %d bytes, not %d", len(sealed), sealedBlockBytes)
	}
	copy(token[offsetSealedBlock:], sealed)
	copy(token[offsetClientKeys:], private.ClientToServerKey[:])
	copy(token[offsetClientKeys+keyBytes:], private.ServerToClientKey[:])
	return token, nil
}

// one server's addresses: at most one IPv4 and one IPv6, as "a.b.c.d:port"
// and "[ipv6]:port"

func writeServerAddresses(data *connectData, addresses []string) error {
	if len(addresses) < 1 || len(addresses) > 2 {
		return fmt.Errorf("a token names one server by one or two addresses, not %d", len(addresses))
	}
	for _, text := range addresses {
		address, err := netip.ParseAddrPort(strings.TrimSpace(text))
		if err != nil || address.Port() == 0 || address.Addr().Zone() != "" {
			return fmt.Errorf("invalid server address %q", text)
		}
		ip := address.Addr()
		if ip.Is4() {
			if data.AddressFlags&addressFlagIPv4 != 0 {
				return errors.New("more than one IPv4 server address")
			}
			data.AddressFlags |= addressFlagIPv4
			octets := ip.As4()
			copy(data.IPv4Address[:], octets[:])
			binary.LittleEndian.PutUint16(data.IPv4Address[4:], address.Port())
		} else {
			if data.AddressFlags&addressFlagIPv6 != 0 {
				return errors.New("more than one IPv6 server address")
			}
			data.AddressFlags |= addressFlagIPv6
			octets := ip.As16()
			for i := 0; i < 8; i++ {
				binary.LittleEndian.PutUint16(data.IPv6Address[i*2:], binary.BigEndian.Uint16(octets[i*2:]))
			}
			binary.LittleEndian.PutUint16(data.IPv6Address[16:], address.Port())
		}
	}
	return nil
}

// serverKeys says where a server's key comes from: derived from the master
// key when there is one, else, in development mode only, the published
// development server key

type serverKeys struct {
	masterKey   *[keyBytes]byte
	development bool
}

func (keys serverKeys) keyFor(serverID string) ([keyBytes]byte, error) {
	if len(serverID) < 1 || len(serverID) > maxServerIDBytes {
		return [keyBytes]byte{}, fmt.Errorf("a server id is 1 to %d bytes, not %d", maxServerIDBytes, len(serverID))
	}
	if keys.masterKey != nil {
		return deriveServerKey(keys.masterKey, serverID)
	}
	if keys.development {
		return devServerKey, nil
	}
	return [keyBytes]byte{}, errors.New("no master key, and not in development mode")
}

type config struct {
	port             int
	listenAddress    string // an IP address; loopback unless set explicitly
	keys             serverKeys
	protocolID       uint64
	serverID         string
	serverAddresses  []string
	serverKey        [keyBytes]byte
	expireSeconds    uint64
	timeoutSeconds   int32
	serverConfigured bool
}

type registeredServer struct {
	addresses []string
	key       [keyBytes]byte
}

type serverRegistry struct {
	mutex   sync.Mutex
	servers map[string]registeredServer
	choose  func(int) (int, error)
	keys    serverKeys
}

func newServerRegistry(choose func(int) (int, error), keys serverKeys) *serverRegistry {
	return &serverRegistry{servers: make(map[string]registeredServer), choose: choose, keys: keys}
}

// a key registered over the example's unauthenticated route outside
// development mode: refused, never stored
var errKeyRegistrationRefused = errors.New("server_key registration is for development only (" + developmentSetting + "=1): a host registers its key over TLS 1.3 with X25519MLKEM768 and its own authentication (docs/KEYS.md, flow 2); with a master key, register addresses only and the backend derives the key")

// register records a server's addresses under id. With serverKeyText empty
// the key is the one keys gives for id (derived from the master key, or the
// development server key); otherwise it is the base64 of the host's own key,
// taken in development mode only
func (registry *serverRegistry) register(id string, addresses []string, serverKeyText string) error {
	if err := writeServerAddresses(&connectData{}, addresses); err != nil {
		return err
	}
	server := registeredServer{addresses: append([]string(nil), addresses...)}
	if serverKeyText == "" {
		key, err := registry.keys.keyFor(id)
		if err != nil {
			return err
		}
		server.key = key
	} else {
		if !registry.keys.development {
			return errKeyRegistrationRefused
		}
		if len(id) < 1 || len(id) > maxServerIDBytes {
			return fmt.Errorf("a server id is 1 to %d bytes, not %d", maxServerIDBytes, len(id))
		}
		decoded, err := base64.StdEncoding.DecodeString(serverKeyText)
		if err != nil || len(decoded) != keyBytes {
			return errors.New("server_key is not the base64 of a 32 byte server key")
		}
		copy(server.key[:], decoded)
		clear(decoded)
		if isZeroKey(&server.key) {
			return errors.New("server_key is all zero")
		}
	}
	registry.mutex.Lock()
	registry.servers[id] = server
	registry.mutex.Unlock()
	return nil
}

func (registry *serverRegistry) random() (registeredServer, bool, error) {
	_, server, found, err := registry.pick()
	return server, found, err
}

// mints a token for clientID with fresh token keys and a fresh token nonce,
// created at createTimestamp (unix seconds), for the server config names

func generateConnectToken(config *config, clientID uint64, createTimestamp uint64, random io.Reader, seal sealFunction) ([]byte, error) {
	data := connectData{
		ProtocolID:      config.protocolID,
		CreateTimestamp: createTimestamp,
		ExpireTimestamp: createTimestamp + config.expireSeconds,
		TimeoutSeconds:  config.timeoutSeconds,
	}
	if err := writeServerAddresses(&data, config.serverAddresses); err != nil {
		return nil, err
	}
	private := connectTokenPrivate{ClientID: clientID}
	// the token keys travel on in the token; this copy is wiped on every
	// return, a failed read of either key included
	defer func() {
		clear(private.ClientToServerKey[:])
		clear(private.ServerToClientKey[:])
	}()
	if _, err := io.ReadFull(random, private.ClientToServerKey[:]); err != nil {
		return nil, fmt.Errorf("failed to generate the client to server key: %w", err)
	}
	if _, err := io.ReadFull(random, private.ServerToClientKey[:]); err != nil {
		return nil, fmt.Errorf("failed to generate the server to client key: %w", err)
	}
	var nonce [tokenNonceBytes]byte
	if _, err := io.ReadFull(random, nonce[:]); err != nil {
		return nil, fmt.Errorf("failed to generate the token nonce: %w", err)
	}
	return writeConnectToken(&data, &private, &config.serverKey, &nonce, seal)
}

// the backend listens on loopback unless ROCKETNET_BACKEND_LISTEN_ADDRESS says
// otherwise: registration and token issuance are unauthenticated
const defaultListenAddress = "127.0.0.1"

func listenAddressIsLoopback(address string) bool {
	parsed, err := netip.ParseAddr(address)
	return err == nil && parsed.IsLoopback()
}

func listenHostPort(config *config) string {
	return net.JoinHostPort(config.listenAddress, strconv.Itoa(config.port))
}

// the settings of the version 2 backend: refused by name, so a deployment
// that still sets them stops here instead of running on other keys
var version2Settings = []string{"ROCKETNET_BACKEND_PRIVATE_KEY", "ROCKETNET_BACKEND_SERVER_PUBLIC_KEY"}

// reads the config from the environment through getenv, so tests pass a map

func readConfigMode(getenv func(string) string, requireServer bool) (*config, error) {
	config := &config{
		port:            8080,
		listenAddress:   defaultListenAddress,
		protocolID:      exampleProtocolID,
		serverAddresses: []string{"127.0.0.1:40000"},
		expireSeconds:   30,
		timeoutSeconds:  10,
	}

	for _, name := range version2Settings {
		if getenv(name) != "" {
			return nil, fmt.Errorf("%s is a setting of the version 2 connect token, which this backend no longer writes: unset it, set ROCKETNET_BACKEND_MASTER_KEY (--keygen prints one), and give each server the key derived for its id (docs/KEYS.md)", name)
		}
	}

	if text := getenv("ROCKETNET_BACKEND_PORT"); text != "" {
		port, err := strconv.Atoi(text)
		if err != nil || port < 1 || port > 65535 {
			return nil, fmt.Errorf("ROCKETNET_BACKEND_PORT is not 1 to 65535: %q", text)
		}
		config.port = port
	}

	if text := getenv("ROCKETNET_BACKEND_LISTEN_ADDRESS"); text != "" {
		address, err := netip.ParseAddr(text)
		if err != nil {
			return nil, fmt.Errorf("ROCKETNET_BACKEND_LISTEN_ADDRESS is not an IP address: %q", text)
		}
		config.listenAddress = address.String()
	}

	switch text := getenv(developmentSetting); text {
	case "", "0":
	case "1":
		config.keys.development = true
	default:
		return nil, fmt.Errorf("%s is 0 or 1, not %q", developmentSetting, text)
	}

	if text := getenv("ROCKETNET_BACKEND_MASTER_KEY"); text != "" {
		key, err := base64.StdEncoding.DecodeString(text)
		if err != nil || len(key) != keyBytes {
			return nil, errors.New("ROCKETNET_BACKEND_MASTER_KEY is not the base64 of a 32 byte master key (--keygen prints one)")
		}
		var masterKey [keyBytes]byte
		copy(masterKey[:], key)
		clear(key)
		if isZeroKey(&masterKey) {
			return nil, errors.New("ROCKETNET_BACKEND_MASTER_KEY is all zero")
		}
		config.keys.masterKey = &masterKey
	} else if !config.keys.development {
		return nil, fmt.Errorf("ROCKETNET_BACKEND_MASTER_KEY is not set: set it (--keygen prints one), or set %s=1 to run with the published development server key", developmentSetting)
	}

	if text := getenv("ROCKETNET_BACKEND_PROTOCOL_ID"); text != "" {
		protocolID, err := strconv.ParseUint(text, 0, 64)
		if err != nil || protocolID == 0 {
			return nil, fmt.Errorf("ROCKETNET_BACKEND_PROTOCOL_ID is not a nonzero 64 bit id: %q", text)
		}
		config.protocolID = protocolID
	}

	addressesText := getenv("ROCKETNET_BACKEND_SERVER_ADDRESSES")
	if addressesText != "" {
		config.serverAddresses = strings.Split(addressesText, ",")
	}

	// the initial server: its id, from which its key comes, and its addresses
	config.serverID = getenv("ROCKETNET_BACKEND_SERVER_ID")
	if config.serverID == "" {
		if requireServer || addressesText != "" {
			return nil, fmt.Errorf("ROCKETNET_BACKEND_SERVER_ID is not set: the id of the server to mint for, 1 to %d bytes (example_backend_server prints it)", maxServerIDBytes)
		}
		config.serverAddresses = nil
	} else {
		key, err := config.keys.keyFor(config.serverID)
		if err != nil {
			return nil, fmt.Errorf("ROCKETNET_BACKEND_SERVER_ID: %w", err)
		}
		if err := writeServerAddresses(&connectData{}, config.serverAddresses); err != nil {
			return nil, fmt.Errorf("ROCKETNET_BACKEND_SERVER_ADDRESSES: %w", err)
		}
		config.serverKey = key
		config.serverConfigured = true
	}

	if text := getenv("ROCKETNET_BACKEND_TOKEN_EXPIRE_SECONDS"); text != "" {
		seconds, err := strconv.ParseUint(text, 10, 32)
		if err != nil || seconds == 0 {
			return nil, fmt.Errorf("ROCKETNET_BACKEND_TOKEN_EXPIRE_SECONDS is not a positive number of seconds: %q", text)
		}
		config.expireSeconds = seconds
	}
	if text := getenv("ROCKETNET_BACKEND_TOKEN_TIMEOUT_SECONDS"); text != "" {
		seconds, err := strconv.ParseInt(text, 10, 32)
		if err != nil || seconds <= 0 {
			return nil, fmt.Errorf("ROCKETNET_BACKEND_TOKEN_TIMEOUT_SECONDS is not a positive number of seconds: %q", text)
		}
		config.timeoutSeconds = int32(seconds)
	}

	return config, nil
}

func readConfig(getenv func(string) string) (*config, error) {
	return readConfigMode(getenv, true)
}

func readServiceConfig(getenv func(string) string) (*config, error) {
	return readConfigMode(getenv, false)
}

var stderrLogger = log.New(os.Stderr, "rocketnet-backend: ", log.LstdFlags)

const registrationBodyBytes = 4096

// PUT /servers/{serverID}: {"addresses": [...]} registers a server whose key
// the backend derives from its id; {"addresses": [...], "server_key": "..."}
// registers a host's own key, in development mode only (403 otherwise). A
// version 2 registration, with a public_key, is an unknown field: 400
func registerHandler(registry *serverRegistry) http.HandlerFunc {
	type requestBody struct {
		Addresses []string `json:"addresses"`
		ServerKey string   `json:"server_key"`
	}
	return func(w http.ResponseWriter, r *http.Request) {
		r.Body = http.MaxBytesReader(w, r.Body, registrationBodyBytes)
		decoder := json.NewDecoder(r.Body)
		decoder.DisallowUnknownFields()
		var request requestBody
		if err := decoder.Decode(&request); err != nil {
			http.Error(w, "invalid server registration", http.StatusBadRequest)
			return
		}
		var extra any
		if err := decoder.Decode(&extra); err != io.EOF {
			clear([]byte(request.ServerKey))
			http.Error(w, "invalid server registration", http.StatusBadRequest)
			return
		}
		err := registry.register(r.PathValue("serverID"), request.Addresses, request.ServerKey)
		if errors.Is(err, errKeyRegistrationRefused) {
			http.Error(w, err.Error(), http.StatusForbidden)
			return
		}
		if err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		w.WriteHeader(http.StatusNoContent)
	}
}

// writeBackendKeys emits a fresh master key as the backend's environment,
// one line. The caller supplies entropy so the unit test can use a known key.
func writeBackendKeys(output io.Writer, random io.Reader) error {
	var masterKey [keyBytes]byte
	defer clear(masterKey[:])
	if _, err := io.ReadFull(random, masterKey[:]); err != nil {
		return err
	}
	if isZeroKey(&masterKey) {
		return errors.New("the random source gave an all-zero key")
	}
	_, err := fmt.Fprintf(output, "ROCKETNET_BACKEND_MASTER_KEY=%s\n", base64.StdEncoding.EncodeToString(masterKey[:]))
	return err
}

func main() {
	mint := flag.String("mint", "", "print one connect token for this client id and exit, instead of serving")
	keygen := flag.Bool("keygen", false, "print a fresh master key as an environment assignment and exit")
	flag.Parse()
	mintSet := false
	flag.Visit(func(f *flag.Flag) {
		if f.Name == "mint" {
			mintSet = true
		}
	})
	if flag.NArg() != 0 || (*keygen && mintSet) {
		stderrLogger.Fatal("usage: rocketnet-backend [--keygen | --mint <client id>]")
	}
	if *keygen {
		if err := writeBackendKeys(os.Stdout, rand.Reader); err != nil {
			stderrLogger.Fatalf("key generation failed: %v", err)
		}
		return
	}

	requireServer := mintSet
	config, err := readConfigMode(os.Getenv, requireServer)
	if err != nil {
		stderrLogger.Fatalf("error: %v", err)
	}
	if config.keys.development {
		stderrLogger.Printf("WARNING: development mode (%s=1). DEVELOPMENT ONLY: PUT /servers/{id} takes a server key from anyone who can reach it. Never deploy it.", developmentSetting)
		if config.keys.masterKey == nil {
			stderrLogger.Printf("WARNING: no ROCKETNET_BACKEND_MASTER_KEY: a server registered without a key is minted for under the published development server key, so anyone can mint tokens it accepts. A production server (ROCKETNET_DEV=0) refuses that key.")
		}
	}

	if mintSet {
		clientID, err := strconv.ParseUint(*mint, 10, 64)
		if err != nil {
			stderrLogger.Fatalf("error: --mint takes a decimal client id, not %q", *mint)
		}
		token, err := generateConnectToken(config, clientID, uint64(time.Now().Unix()), rand.Reader, sealXChaCha20Poly1305)
		if err != nil {
			stderrLogger.Fatalf("error: %v", err)
		}
		fmt.Println(base64.StdEncoding.EncodeToString(token))
		return
	}

	router := http.NewServeMux()
	registry := newServerRegistry(func(max int) (int, error) {
		value, err := rand.Int(rand.Reader, big.NewInt(int64(max)))
		if err != nil {
			return 0, err
		}
		return int(value.Int64()), nil
	}, config.keys)
	if config.serverConfigured {
		if err := registry.register(config.serverID, config.serverAddresses, ""); err != nil {
			stderrLogger.Fatalf("error: %v", err)
		}
	}
	mockKey, _, err := readSecretKey(os.Getenv, "ROCKETNET_BACKEND_MOCK_PROVIDER_KEY", rand.Reader)
	if err != nil {
		stderrLogger.Fatalf("error: %v", err)
	}
	hashKey, hashKeySet, err := readSecretKey(os.Getenv, "ROCKETNET_BACKEND_USER_HASH_KEY", rand.Reader)
	if err != nil {
		stderrLogger.Fatalf("error: %v", err)
	}
	if !hashKeySet {
		stderrLogger.Printf("warning: ROCKETNET_BACKEND_USER_HASH_KEY is not set, so user hashes (client ids) change when the backend restarts")
	}
	mock := &mockProvider{key: mockKey}
	users := newUsers(hashKey)
	now := func() uint64 { return uint64(time.Now().Unix()) }
	router.HandleFunc("PUT /servers/{serverID}", registerHandler(registry))
	router.HandleFunc("GET /servers/{serverID}/whitelist", whitelistHandler(registry, users))
	router.HandleFunc("POST /mock/ticket/{userID}", mockTicketHandler(mock, now))
	router.HandleFunc("POST /match", matchTicketHandler(config, registry, users, verifyTicketWith(mock), now, rand.Reader, sealXChaCha20Poly1305))
	router.HandleFunc("PUT /bans/{provider}/{userID}", banHandler(users, true))
	router.HandleFunc("DELETE /bans/{provider}/{userID}", banHandler(users, false))

	if !listenAddressIsLoopback(config.listenAddress) {
		stderrLogger.Printf("warning: listening on %s, not loopback: server registration and token issuance are unauthenticated here; production needs authenticated registration and player authorization", config.listenAddress)
	}
	stderrLogger.Printf("started backend on %s", listenHostPort(config))
	err = http.ListenAndServe(listenHostPort(config), router)
	if err != nil {
		stderrLogger.Fatalf("error: %v", err)
	}
}
