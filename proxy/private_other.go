//go:build !unix

package main

import (
	"errors"
	"net"
)

func listenPrivate(string) (net.Listener, error) {
	return nil, errors.New("private grant sockets require Unix")
}
