//go:build unix

package main

import (
	"errors"
	"os"
	"path/filepath"
	"testing"
)

func TestPrivateListener(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "grant.sock")
	refuse := func(path string) {
		t.Helper()
		if listener, err := listenPrivate(path); err == nil {
			listener.Close()
			t.Fatalf("unexpected listener on %q", path)
		}
	}
	refuse("grant.sock")
	refuse("@grant")
	refuse(dir + "/./grant.sock")
	if err := os.Chmod(dir, 0755); err != nil {
		t.Fatal(err)
	}
	refuse(path)
	if err := os.Chmod(dir, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(dir, filepath.Join(dir, "alias")); err != nil {
		t.Fatal(err)
	}
	refuse(filepath.Join(dir, "alias", "grant.sock"))
	if err := os.WriteFile(path, []byte("existing"), 0600); err != nil {
		t.Fatal(err)
	}
	refuse(path)
	if data, err := os.ReadFile(path); err != nil || string(data) != "existing" {
		t.Fatalf("existing file changed: %v", err)
	}
	if err := os.Remove(path); err != nil {
		t.Fatal(err)
	}
	listener, err := listenPrivate(path)
	if err != nil {
		t.Fatal(err)
	}
	defer listener.Close()
	refuse(path)
	if info, err := os.Lstat(path); err != nil || info.Mode()&os.ModeSocket == 0 || info.Mode().Perm() != 0600 {
		t.Fatalf("expected private socket, got %v, %v", info, err)
	}
	if err := listener.Close(); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Lstat(path); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("socket should disappear on close: %v", err)
	}
}
