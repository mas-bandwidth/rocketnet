/*
   RocketNet. Copyright 2026 Más Bandwidth LLC.
   Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

   Unit tests: no sockets, no real time. The known answers are the C
   library's own, standard/vectors/connect_token_v3.json, written by
   tools/connect_token_vectors from rocketnet_write_connect_token_deterministic;
   this backend must reproduce every derivation, key id and token in it byte
   for byte. The file is loaded, never copied from.
*/

package main

import (
	"bytes"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"strings"
	"testing"

	"golang.org/x/crypto/chacha20poly1305"
)

type derivation struct {
	ServerID    string `json:"server_id"`
	ServerKey   string `json:"server_key"`
	ServerKeyID string `json:"server_key_id"`
}

type vector struct {
	Name              string `json:"name"`
	ServerID          string `json:"server_id"`
	ServerKey         string `json:"server_key"`
	ServerKeyID       string `json:"server_key_id"`
	TokenNonce        string `json:"token_nonce"`
	ClientID          string `json:"client_id"`
	ProtocolID        string `json:"protocol_id"`
	CreateTimestamp   string `json:"create_timestamp"`
	ExpireTimestamp   string `json:"expire_timestamp"`
	TimeoutSeconds    string `json:"timeout_seconds"`
	AddressFlags      string `json:"address_flags"`
	IPv4Address       string `json:"ipv4_address"`
	IPv6Address       string `json:"ipv6_address"`
	UserData          string `json:"user_data"`
	ClientToServerKey string `json:"client_to_server_key"`
	ServerToClientKey string `json:"server_to_client_key"`
	Token             string `json:"token"`
}

type vectorFile struct {
	Version     string       `json:"version"`
	MasterKey   string       `json:"master_key"`
	Derivations []derivation `json:"derivations"`
	Vectors     []vector     `json:"vectors"`
}

func loadVectors(t *testing.T) vectorFile {
	t.Helper()
	data, err := os.ReadFile("../../../standard/vectors/connect_token_v3.json")
	if err != nil {
		t.Fatal(err)
	}
	var file vectorFile
	if err := json.Unmarshal(data, &file); err != nil {
		t.Fatal(err)
	}
	if file.Version != fmt.Sprintf("%08x", wireVersion) || len(file.Vectors) < 4 || len(file.Derivations) < 4 {
		t.Fatalf("vectors file version %s with %d vectors and %d derivations", file.Version, len(file.Vectors), len(file.Derivations))
	}
	return file
}

func unhex(t *testing.T, text string, bytes int) []byte {
	t.Helper()
	data, err := hex.DecodeString(text)
	if err != nil || len(data) != bytes {
		t.Fatalf("%q is not %d bytes of hex", text, bytes)
	}
	return data
}

func unhexKey(t *testing.T, text string) *[keyBytes]byte {
	var key [keyBytes]byte
	copy(key[:], unhex(t, text, keyBytes))
	return &key
}

// the vectors' integers are fixed-width big-endian hex

func unhexUint64(t *testing.T, text string) uint64 {
	return binary.BigEndian.Uint64(unhex(t, text, 8))
}

// t6.6: every derivation in the file, and every vector's key: an empty
// server id is the published development server key, any other is derived
// from the file's master key

func TestServerKeyVectors(t *testing.T) {
	file := loadVectors(t)
	masterKey := unhexKey(t, file.MasterKey)
	for _, d := range file.Derivations {
		key, err := deriveServerKey(masterKey, d.ServerID)
		if err != nil {
			t.Fatalf("%q: %v", d.ServerID, err)
		}
		if !bytes.Equal(key[:], unhex(t, d.ServerKey, keyBytes)) {
			t.Fatalf("%q derives %x, not %s", d.ServerID, key, d.ServerKey)
		}
		if id := serverKeyID(&key); !bytes.Equal(id[:], unhex(t, d.ServerKeyID, serverKeyIDBytes)) {
			t.Fatalf("%q key id %x, not %s", d.ServerID, id, d.ServerKeyID)
		}
	}
	for _, v := range file.Vectors {
		var key [keyBytes]byte
		if v.ServerID == "" {
			key = devServerKey
		} else {
			derived, err := deriveServerKey(masterKey, v.ServerID)
			if err != nil {
				t.Fatalf("%s: %v", v.Name, err)
			}
			key = derived
		}
		if !bytes.Equal(key[:], unhex(t, v.ServerKey, keyBytes)) {
			t.Fatalf("%s: server key %x, not %s", v.Name, key, v.ServerKey)
		}
		if id := serverKeyID(&key); !bytes.Equal(id[:], unhex(t, v.ServerKeyID, serverKeyIDBytes)) {
			t.Fatalf("%s: key id %x, not %s", v.Name, id, v.ServerKeyID)
		}
	}
	for _, id := range []string{"", strings.Repeat("x", maxServerIDBytes+1)} {
		if _, err := deriveServerKey(masterKey, id); err == nil {
			t.Fatalf("a server id of %d bytes derived a key", len(id))
		}
	}
}

func TestConnectTokenVectors(t *testing.T) {
	for _, v := range loadVectors(t).Vectors {
		data := connectData{
			ProtocolID:      unhexUint64(t, v.ProtocolID),
			CreateTimestamp: unhexUint64(t, v.CreateTimestamp),
			ExpireTimestamp: unhexUint64(t, v.ExpireTimestamp),
			TimeoutSeconds:  int32(binary.BigEndian.Uint32(unhex(t, v.TimeoutSeconds, 4))),
			AddressFlags:    unhex(t, v.AddressFlags, 1)[0],
		}
		copy(data.IPv4Address[:], unhex(t, v.IPv4Address, 6))
		copy(data.IPv6Address[:], unhex(t, v.IPv6Address, 18))
		private := connectTokenPrivate{ClientID: unhexUint64(t, v.ClientID)}
		copy(private.ClientToServerKey[:], unhex(t, v.ClientToServerKey, keyBytes))
		copy(private.ServerToClientKey[:], unhex(t, v.ServerToClientKey, keyBytes))
		copy(private.UserData[:], unhex(t, v.UserData, userDataBytes))
		var nonce [tokenNonceBytes]byte
		copy(nonce[:], unhex(t, v.TokenNonce, tokenNonceBytes))

		token, err := writeConnectToken(&data, &private, unhexKey(t, v.ServerKey), &nonce, sealXChaCha20Poly1305)
		if err != nil {
			t.Fatalf("%s: %v", v.Name, err)
		}
		if !bytes.Equal(token, unhex(t, v.Token, connectTokenBytes)) {
			t.Fatalf("%s: token differs from the vector\n got %x\nwant %s", v.Name, token, v.Token)
		}
		if len(base64.StdEncoding.EncodeToString(token)) != tokenStringLength {
			t.Fatalf("%s: the token string is not %d characters", v.Name, tokenStringLength)
		}
		// and it opens, under its key only, in the order a server checks it
		block, err := openConnectToken(token, unhexKey(t, v.ServerKey))
		if err != nil || !bytes.Equal(block, writeConnectTokenPrivate(&private)) {
			t.Fatalf("%s: the vector token does not open: %v", v.Name, err)
		}
	}
}

// the address strings that encode to each vector's address fields

func TestServerAddressesMatchVectors(t *testing.T) {
	addresses := map[string][]string{
		"ipv4_appendix_inputs":             {"127.0.0.1:40000"},
		"ipv6_loopback_counting_user_data": {"[::1]:50000"},
		"dual_stack_negative_timeout":      {"10.0.0.1:1", "[2001:db8::1]:65535"},
		"extreme_values_text_user_data":    {"255.255.255.255:65535"},
	}
	for _, v := range loadVectors(t).Vectors {
		list, ok := addresses[v.Name]
		if !ok {
			t.Fatalf("no address strings for vector %s", v.Name)
		}
		var data connectData
		if err := writeServerAddresses(&data, list); err != nil {
			t.Fatalf("%s: %v", v.Name, err)
		}
		if data.AddressFlags != unhex(t, v.AddressFlags, 1)[0] ||
			!bytes.Equal(data.IPv4Address[:], unhex(t, v.IPv4Address, 6)) ||
			!bytes.Equal(data.IPv6Address[:], unhex(t, v.IPv6Address, 18)) {
			t.Fatalf("%s: %v encode to flags %02x ipv4 %x ipv6 %x", v.Name, list, data.AddressFlags, data.IPv4Address, data.IPv6Address)
		}
	}
}

func TestServerAddressesRefused(t *testing.T) {
	for _, list := range [][]string{
		{},
		{"127.0.0.1:1", "[::1]:1", "10.0.0.1:1"},
		{"127.0.0.1:1", "10.0.0.1:1"},
		{"[::1]:1", "[::2]:1"},
		{"127.0.0.1"},
		{"127.0.0.1:0"},
		{"localhost:40000"},
		{"[fe80::1%en0]:40000"},
	} {
		var data connectData
		if writeServerAddresses(&data, list) == nil {
			t.Fatalf("%v was accepted", list)
		}
	}
}

// The checks a server makes on a token (t6.4), in its order, so the tests
// can show where a token is refused. The backend never opens a token; this
// stands in for the server.

var (
	errTokenLength   = errors.New("not a connect token's length")
	errTokenVersion  = errors.New("not the version 3 token")
	errTokenFlags    = errors.New("bad address flags or zero pad")
	errTokenKeyID    = errors.New("sealed to a different server key")
	errTokenNoOpen   = errors.New("the sealed block does not open")
	errTokenMismatch = errors.New("the clear keys differ from the sealed ones")
)

func openConnectToken(token []byte, serverKey *[keyBytes]byte) ([]byte, error) {
	if len(token) != connectTokenBytes {
		return nil, errTokenLength
	}
	if binary.LittleEndian.Uint32(token[0:]) != wireVersion {
		return nil, errTokenVersion
	}
	flags := token[32]
	if flags == 0 || flags&^(addressFlagIPv4|addressFlagIPv6) != 0 || !bytes.Equal(token[offsetZeroPad:offsetServerKeyID], make([]byte, offsetServerKeyID-offsetZeroPad)) {
		return nil, errTokenFlags
	}
	if id := serverKeyID(serverKey); !bytes.Equal(token[offsetServerKeyID:offsetTokenNonce], id[:]) {
		return nil, errTokenKeyID
	}
	aead, err := chacha20poly1305.NewX(serverKey[:])
	if err != nil {
		return nil, err
	}
	block, err := aead.Open(nil, token[offsetTokenNonce:offsetSealedBlock], token[offsetSealedBlock:connectDataBytes], token[:tokenADBytes])
	if err != nil || len(block) != privateBlockBytes {
		return nil, errTokenNoOpen
	}
	if !bytes.Equal(block[8:8+keyBytes*2], token[offsetClientKeys:]) {
		return nil, errTokenMismatch
	}
	return block, nil
}

func environment(values map[string]string) func(string) string {
	return func(name string) string { return values[name] }
}

// a test master key, not the vectors' and never a deployment's
var testMasterKey = bytes.Repeat([]byte{0x6b}, keyBytes)

func testMasterKeyText() string { return base64.StdEncoding.EncodeToString(testMasterKey) }

func testServerKey(t *testing.T, serverID string) *[keyBytes]byte {
	t.Helper()
	var master [keyBytes]byte
	copy(master[:], testMasterKey)
	key, err := deriveServerKey(&master, serverID)
	if err != nil {
		t.Fatal(err)
	}
	return &key
}

// a production mint (fresh keys and nonce) for a server named by its id
// opens under the key derived for that id, and under no other

func TestGeneratedTokenOpens(t *testing.T) {
	config, err := readConfig(environment(map[string]string{
		"ROCKETNET_BACKEND_MASTER_KEY":       testMasterKeyText(),
		"ROCKETNET_BACKEND_SERVER_ID":        "server-a",
		"ROCKETNET_BACKEND_SERVER_ADDRESSES": "127.0.0.1:40000,[::1]:40001",
	}))
	if err != nil {
		t.Fatal(err)
	}
	if config.keys.development {
		t.Fatal("development mode without asking")
	}
	random := append(bytes.Repeat([]byte{0x5a}, keyBytes*2), bytes.Repeat([]byte{0x3c}, tokenNonceBytes)...)
	token, err := generateConnectToken(config, 0x0123456789abcdef, 1000, bytes.NewReader(random), sealXChaCha20Poly1305)
	if err != nil {
		t.Fatal(err)
	}
	if len(token) != connectTokenBytes || len(base64.StdEncoding.EncodeToString(token)) != tokenStringLength {
		t.Fatalf("token is %d bytes", len(token))
	}
	if binary.LittleEndian.Uint32(token[0:]) != wireVersion ||
		binary.LittleEndian.Uint64(token[4:]) != exampleProtocolID ||
		binary.LittleEndian.Uint64(token[12:]) != 1000 ||
		binary.LittleEndian.Uint64(token[20:]) != 1030 ||
		binary.LittleEndian.Uint32(token[28:]) != 10 ||
		token[32] != addressFlagIPv4|addressFlagIPv6 ||
		!bytes.Equal(token[offsetTokenNonce:offsetSealedBlock], random[keyBytes*2:]) {
		t.Fatalf("public fields %x", token[:offsetSealedBlock])
	}
	block, err := openConnectToken(token, testServerKey(t, "server-a"))
	if err != nil {
		t.Fatal(err)
	}
	if binary.LittleEndian.Uint64(block[0:]) != 0x0123456789abcdef ||
		!bytes.Equal(block[8:8+keyBytes*2], random[:keyBytes*2]) ||
		!bytes.Equal(block[8+keyBytes*2:], make([]byte, userDataBytes)) {
		t.Fatalf("private block %x", block)
	}

	// another server's key: refused at the key id, before any crypto
	if _, err := openConnectToken(token, testServerKey(t, "server-b")); err != errTokenKeyID {
		t.Fatalf("another server's key: %v", err)
	}
	// the development key: the same
	if _, err := openConnectToken(token, &devServerKey); err != errTokenKeyID {
		t.Fatalf("the development key: %v", err)
	}
	// a public field changed after sealing, every byte of the associated
	// data in turn: the seal does not open (or a cheap check refuses first)
	for i := 0; i < tokenADBytes; i++ {
		tampered := append([]byte(nil), token...)
		tampered[i] ^= 0x01
		if _, err := openConnectToken(tampered, testServerKey(t, "server-a")); err == nil {
			t.Fatalf("a token with byte %d changed opened", i)
		}
	}
	// the key id rewritten to another server's, with that server's key: the open fails
	rewritten := append([]byte(nil), token...)
	otherID := serverKeyID(testServerKey(t, "server-b"))
	copy(rewritten[offsetServerKeyID:], otherID[:])
	if _, err := openConnectToken(rewritten, testServerKey(t, "server-b")); err != errTokenNoOpen {
		t.Fatalf("a rewritten key id: %v", err)
	}
}

// t6 rule 2: a version 2 token is refused, never interpreted. The v2 token
// was 576 bytes (768 characters), so it fails the length; a token of the v3
// length carrying the v2 version fails the version check. And this backend
// writes only version 3: it has no v2 writer to fall back to.

func TestVersion2TokenRefused(t *testing.T) {
	const version2 = 0x065014D9
	v2 := make([]byte, 576)
	binary.LittleEndian.PutUint32(v2, version2)
	if _, err := openConnectToken(v2, &devServerKey); err != errTokenLength {
		t.Fatalf("a v2 token: %v", err)
	}
	if len(base64.StdEncoding.EncodeToString(v2)) == tokenStringLength {
		t.Fatal("a v2 token string has the v3 length")
	}

	file := loadVectors(t)
	token := unhex(t, file.Vectors[0].Token, connectTokenBytes)
	if _, err := openConnectToken(token, &devServerKey); err != nil {
		t.Fatalf("the v3 vector: %v", err)
	}
	binary.LittleEndian.PutUint32(token, version2)
	if _, err := openConnectToken(token, &devServerKey); err != errTokenVersion {
		t.Fatalf("a v3-length token with the v2 version: %v", err)
	}
	// every other version too
	for _, version := range []uint32{0, 1, 2, 3, wireVersion + 1, 0xffffffff} {
		binary.LittleEndian.PutUint32(token, version)
		if _, err := openConnectToken(token, &devServerKey); err != errTokenVersion {
			t.Fatalf("version %08x: %v", version, err)
		}
	}
}

func TestConfigRefused(t *testing.T) {
	master := testMasterKeyText()
	server := map[string]string{"ROCKETNET_BACKEND_MASTER_KEY": master, "ROCKETNET_BACKEND_SERVER_ID": "one"}
	with := func(extra map[string]string) map[string]string {
		values := map[string]string{}
		for k, v := range server {
			values[k] = v
		}
		for k, v := range extra {
			values[k] = v
		}
		return values
	}
	for _, values := range []map[string]string{
		{},
		{"ROCKETNET_BACKEND_SERVER_ID": "one"},
		{"ROCKETNET_BACKEND_MASTER_KEY": master},
		{"ROCKETNET_BACKEND_MASTER_KEY": master, "ROCKETNET_BACKEND_SERVER_ADDRESSES": "127.0.0.1:40000"},
		with(map[string]string{"ROCKETNET_BACKEND_MASTER_KEY": "AAAA"}),
		with(map[string]string{"ROCKETNET_BACKEND_MASTER_KEY": base64.StdEncoding.EncodeToString(make([]byte, keyBytes))}),
		with(map[string]string{"ROCKETNET_BACKEND_MASTER_KEY": base64.StdEncoding.EncodeToString(testMasterKey[:31])}),
		with(map[string]string{"ROCKETNET_BACKEND_SERVER_ID": strings.Repeat("x", maxServerIDBytes+1)}),
		with(map[string]string{"ROCKETNET_BACKEND_DEVELOPMENT": "yes"}),
		with(map[string]string{"ROCKETNET_BACKEND_PRIVATE_KEY": base64.StdEncoding.EncodeToString(make([]byte, 64))}),
		with(map[string]string{"ROCKETNET_BACKEND_SERVER_PUBLIC_KEY": base64.StdEncoding.EncodeToString(make([]byte, 32))}),
		with(map[string]string{"ROCKETNET_BACKEND_PROTOCOL_ID": "0"}),
		with(map[string]string{"ROCKETNET_BACKEND_SERVER_ADDRESSES": "127.0.0.1:1,10.0.0.1:1"}),
		with(map[string]string{"ROCKETNET_BACKEND_PORT": "65536"}),
		with(map[string]string{"ROCKETNET_BACKEND_TOKEN_EXPIRE_SECONDS": "0"}),
		with(map[string]string{"ROCKETNET_BACKEND_TOKEN_TIMEOUT_SECONDS": "-1"}),
	} {
		if _, err := readConfig(environment(values)); err == nil {
			t.Fatalf("%v was accepted", values)
		}
	}
	// no master key and no development mode: the service refuses to start,
	// rather than fall back to the development server key on its own
	for _, development := range []string{"", "0"} {
		if _, err := readServiceConfig(environment(map[string]string{"ROCKETNET_BACKEND_DEVELOPMENT": development})); err == nil {
			t.Fatalf("development %q with no master key was accepted", development)
		}
	}
	// the version 2 settings are refused by name, in every mode
	for _, name := range version2Settings {
		_, err := readServiceConfig(environment(map[string]string{"ROCKETNET_BACKEND_DEVELOPMENT": "1", name: "x"}))
		if err == nil || !strings.Contains(err.Error(), name) {
			t.Fatalf("%s: %v", name, err)
		}
	}
}

// where a server's key comes from in each mode

func TestServerKeySource(t *testing.T) {
	// a master key: derived from it, development or not
	for _, development := range []string{"", "0", "1"} {
		config, err := readConfig(environment(map[string]string{
			"ROCKETNET_BACKEND_MASTER_KEY":  testMasterKeyText(),
			"ROCKETNET_BACKEND_SERVER_ID":   "one",
			"ROCKETNET_BACKEND_DEVELOPMENT": development,
		}))
		if err != nil {
			t.Fatal(err)
		}
		if config.serverKey != *testServerKey(t, "one") || config.keys.development != (development == "1") {
			t.Fatalf("development %q: not the derived key", development)
		}
	}
	// development mode without a master key: the published development key,
	// only when asked for
	config, err := readConfig(environment(map[string]string{
		"ROCKETNET_BACKEND_DEVELOPMENT": "1",
		"ROCKETNET_BACKEND_SERVER_ID":   "one",
	}))
	if err != nil {
		t.Fatal(err)
	}
	if config.serverKey != devServerKey || config.keys.masterKey != nil {
		t.Fatal("development mode without a master key is not the development server key")
	}
	random := append(bytes.Repeat([]byte{0x5a}, keyBytes*2), bytes.Repeat([]byte{0x3c}, tokenNonceBytes)...)
	token, err := generateConnectToken(config, 7, 1000, bytes.NewReader(random), sealXChaCha20Poly1305)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := openConnectToken(token, &devServerKey); err != nil {
		t.Fatalf("a development token does not open under the development key: %v", err)
	}
}

// the backend listens on loopback unless told otherwise: registration and
// token issuance are unauthenticated

func TestListenAddress(t *testing.T) {
	master := testMasterKeyText()
	config, err := readConfigMode(environment(map[string]string{"ROCKETNET_BACKEND_MASTER_KEY": master}), false)
	if err != nil {
		t.Fatal(err)
	}
	if config.listenAddress != "127.0.0.1" || !listenAddressIsLoopback(config.listenAddress) || listenHostPort(config) != "127.0.0.1:8080" {
		t.Fatalf("default listen address is not loopback: %q", listenHostPort(config))
	}
	config, err = readConfigMode(environment(map[string]string{"ROCKETNET_BACKEND_MASTER_KEY": master, "ROCKETNET_BACKEND_LISTEN_ADDRESS": "0.0.0.0", "ROCKETNET_BACKEND_PORT": "9000"}), false)
	if err != nil {
		t.Fatal(err)
	}
	if listenHostPort(config) != "0.0.0.0:9000" || listenAddressIsLoopback(config.listenAddress) {
		t.Fatalf("explicit listen address not honoured: %q", listenHostPort(config))
	}
	config, err = readConfigMode(environment(map[string]string{"ROCKETNET_BACKEND_MASTER_KEY": master, "ROCKETNET_BACKEND_LISTEN_ADDRESS": "::1"}), false)
	if err != nil || listenHostPort(config) != "[::1]:8080" || !listenAddressIsLoopback(config.listenAddress) {
		t.Fatalf("::1: %v %v", err, config)
	}
	if _, err := readConfigMode(environment(map[string]string{"ROCKETNET_BACKEND_MASTER_KEY": master, "ROCKETNET_BACKEND_LISTEN_ADDRESS": "localhost"}), false); err == nil {
		t.Fatal("a non-IP listen address was accepted")
	}
}

// failingReader writes 0x5a over what it is asked for and keeps each slice it
// was handed; from its fail-th read on it fails, after writing half
type failingReader struct {
	reads  int
	fail   int
	handed [][]byte
}

func (r *failingReader) Read(p []byte) (int, error) {
	r.reads++
	r.handed = append(r.handed, p)
	if r.reads >= r.fail {
		copy(p[:len(p)/2], bytes.Repeat([]byte{0x5a}, len(p)/2))
		return len(p) / 2, errors.New("planted random failure")
	}
	copy(p, bytes.Repeat([]byte{0x5a}, len(p)))
	return len(p), nil
}

// a failed read of either token key, or of the nonce, leaves no key byte in
// the minter's copy
func TestFailedKeyReadWipesTheKeys(t *testing.T) {
	config, err := readConfig(environment(map[string]string{
		"ROCKETNET_BACKEND_MASTER_KEY":       testMasterKeyText(),
		"ROCKETNET_BACKEND_SERVER_ID":        "one",
		"ROCKETNET_BACKEND_SERVER_ADDRESSES": "127.0.0.1:40000",
	}))
	if err != nil {
		t.Fatal(err)
	}
	for _, fail := range []int{1, 2, 3} {
		random := &failingReader{fail: fail}
		if _, err := generateConnectToken(config, 1, 1000, random, sealXChaCha20Poly1305); err == nil {
			t.Fatalf("read %d failed and the mint did not", fail)
		}
		if len(random.handed) != fail {
			t.Fatalf("read %d: the minter made %d reads", fail, len(random.handed))
		}
		for i, p := range random.handed[:min(fail, 2)] {
			if !bytes.Equal(p, make([]byte, len(p))) {
				t.Fatalf("read %d failed: the key read %d still holds %x", fail, i+1, p)
			}
		}
	}
}

// a token is never sealed under an all-zero key
func TestZeroServerKeyRefused(t *testing.T) {
	var zero [keyBytes]byte
	var nonce [tokenNonceBytes]byte
	data := connectData{AddressFlags: addressFlagIPv4}
	if _, err := writeConnectToken(&data, &connectTokenPrivate{}, &zero, &nonce, sealXChaCha20Poly1305); err == nil {
		t.Fatal("a token was sealed under an all-zero key")
	}
}
