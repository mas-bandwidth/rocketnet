//go:build rnfixture

package main

/*
#cgo CFLAGS: -I${SRCDIR}/../sdk
#include "rocketnet.h"

static int issue_fixture_token(uint64_t id, uint64_t now, char *out) {
    return rocketnet_create_dev_connect_token("127.0.0.1:40100", NULL, 30, 5,
        id, 0x524E4543484F0001ULL, now, NULL, out) == ROCKETNET_STATUS_OK;
}
*/
import "C"

import (
	"crypto/rand"
	"encoding/binary"
	"errors"
	"time"
	"unsafe"
)

// Development only. The ordinary gateway has no token signing capability.
// This build hosts a stand-in for the backend on the same loopback origin.
func init() {
	devIssuer = func(now time.Time) ([]byte, error) {
		var bytes [8]byte
		var id uint64
		for id == 0 {
			rand.Read(bytes[:])
			id = binary.LittleEndian.Uint64(bytes[:])
		}
		out := make([]byte, C.ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES)
		if C.issue_fixture_token(C.uint64_t(id), C.uint64_t(now.Unix()), (*C.char)(unsafe.Pointer(&out[0]))) == 0 {
			clear(out)
			return nil, errors.New("development token issuance failed")
		}
		return out[:len(out)-1], nil
	}
}
