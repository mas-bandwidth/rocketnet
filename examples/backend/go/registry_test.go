package main

import (
	"bytes"
	"encoding/base64"
	"errors"
	"strings"
	"testing"
)

func testKeys(development bool) serverKeys {
	var master [keyBytes]byte
	copy(master[:], testMasterKey)
	return serverKeys{masterKey: &master, development: development}
}

func TestServerRegistry(t *testing.T) {
	registry := newServerRegistry(func(max int) (int, error) { return max - 1, nil }, testKeys(false))
	if _, found, err := registry.random(); err != nil || found {
		t.Fatal("empty registry selected a server")
	}

	// flow 1: addresses only, the key derived from the id
	if err := registry.register("one", []string{"127.0.0.1:40000"}, ""); err != nil {
		t.Fatal(err)
	}
	if err := registry.register("one", []string{"127.0.0.1:40001"}, ""); err != nil {
		t.Fatal(err)
	}
	server, found, err := registry.random()
	if err != nil || !found || len(server.addresses) != 1 || server.addresses[0] != "127.0.0.1:40001" || server.key != *testServerKey(t, "one") {
		t.Fatal("re-registration did not replace the server, or its key is not the derived one")
	}

	if err := registry.register("two", []string{"[::1]:40002"}, ""); err != nil {
		t.Fatal(err)
	}
	server, found, err = registry.random()
	valid := found && ((server.addresses[0] == "127.0.0.1:40001" && server.key == *testServerKey(t, "one")) ||
		(server.addresses[0] == "[::1]:40002" && server.key == *testServerKey(t, "two")))
	if err != nil || !valid {
		t.Fatal("random selection returned a server outside the registered set")
	}

	if err := registry.register("bad", []string{"127.0.0.1:0"}, ""); err == nil {
		t.Fatal("invalid address was accepted")
	}
	for _, id := range []string{"", strings.Repeat("x", maxServerIDBytes+1)} {
		if err := registry.register(id, []string{"127.0.0.1:40000"}, ""); err == nil {
			t.Fatalf("a server id of %d bytes was accepted", len(id))
		}
	}

	// flow 2 outside development mode: refused, and nothing recorded
	hostKey := base64.StdEncoding.EncodeToString(bytes.Repeat([]byte{0x22}, keyBytes))
	if err := registry.register("host", []string{"127.0.0.1:40003"}, hostKey); !errors.Is(err, errKeyRegistrationRefused) {
		t.Fatalf("key registration outside development mode: %v", err)
	}
	if registry.has("host") {
		t.Fatal("a refused registration was recorded")
	}
}

func TestServerRegistryDevelopment(t *testing.T) {
	// flow 2: a host's own key, in development mode
	registry := newServerRegistry(func(max int) (int, error) { return max - 1, nil }, testKeys(true))
	hostKey := bytes.Repeat([]byte{0x22}, keyBytes)
	if err := registry.register("host", []string{"127.0.0.1:40003"}, base64.StdEncoding.EncodeToString(hostKey)); err != nil {
		t.Fatal(err)
	}
	server, found, err := registry.random()
	if err != nil || !found || !bytes.Equal(server.key[:], hostKey) {
		t.Fatal("the host's key was not recorded")
	}
	for _, text := range []string{"AAAA", base64.StdEncoding.EncodeToString(make([]byte, keyBytes))} {
		if err := registry.register("host2", []string{"127.0.0.1:40004"}, text); err == nil {
			t.Fatalf("server_key %q was accepted", text)
		}
	}
	if err := registry.register(strings.Repeat("x", maxServerIDBytes+1), []string{"127.0.0.1:40004"}, base64.StdEncoding.EncodeToString(hostKey)); err == nil {
		t.Fatal("a long server id was accepted with a key")
	}

	// no master key: a server registered without a key gets the published
	// development server key
	registry = newServerRegistry(func(max int) (int, error) { return max - 1, nil }, serverKeys{development: true})
	if err := registry.register("dev", []string{"127.0.0.1:40000"}, ""); err != nil {
		t.Fatal(err)
	}
	if server, _, _ := registry.random(); server.key != devServerKey {
		t.Fatal("development mode with no master key did not use the development server key")
	}
}

func TestServiceConfigAllowsNoInitialServer(t *testing.T) {
	config, err := readServiceConfig(environment(map[string]string{"ROCKETNET_BACKEND_MASTER_KEY": testMasterKeyText()}))
	if err != nil || config.serverConfigured || len(config.serverAddresses) != 0 {
		t.Fatal("service config did not allow an empty registry")
	}
}
