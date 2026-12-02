package main

import (
	"bytes"
	"encoding/base64"
	"io"
	"strings"
	"testing"
)

// --keygen prints exactly one line, the master key as the backend's
// environment, which tools/run_backend_examples.py reads
func TestKeygenEnvironment(t *testing.T) {
	var output bytes.Buffer
	if err := writeBackendKeys(&output, bytes.NewReader(testMasterKey)); err != nil {
		t.Fatal(err)
	}
	expected := "ROCKETNET_BACKEND_MASTER_KEY=" + base64.StdEncoding.EncodeToString(testMasterKey) + "\n"
	if output.String() != expected {
		t.Fatalf("keygen printed %q", output.String())
	}
	output.Reset()
	if err := writeBackendKeys(&output, strings.NewReader("")); err != io.EOF || output.Len() != 0 {
		t.Fatal("entropy failure must refuse generation without emitting keys")
	}
	if err := writeBackendKeys(&output, bytes.NewReader(make([]byte, keyBytes))); err == nil || output.Len() != 0 {
		t.Fatal("an all-zero key was emitted")
	}
}
