// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

//go:build !linux

package door

import (
	"net"
	"syscall"
)

// Production is Linux. Elsewhere only the packets still queued here count.
func rawConn(net.Conn) syscall.RawConn   { return nil }
func unacknowledged(syscall.RawConn) int { return 0 }
