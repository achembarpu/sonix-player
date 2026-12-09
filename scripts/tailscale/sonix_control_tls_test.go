// SPDX-License-Identifier: BSD-3-Clause

package dnscache

import (
	"context"
	"errors"
	"net"
	"net/http"
	"net/http/httptest"
	"sync"
	"testing"
	"time"
)

type sonixSlowTLSListener struct{ net.Listener }

func (l sonixSlowTLSListener) Accept() (net.Conn, error) {
	conn, err := l.Listener.Accept()
	if err != nil {
		return nil, err
	}
	return &sonixSlowTLSConn{Conn: conn}, nil
}

type sonixSlowTLSConn struct {
	net.Conn
	once sync.Once
}

func (c *sonixSlowTLSConn) Read(p []byte) (int, error) {
	c.once.Do(func() { time.Sleep(5500 * time.Millisecond) })
	return c.Conn.Read(p)
}

func TestSonixSlowControlTLS(t *testing.T) {
	server := httptest.NewUnstartedServer(http.HandlerFunc(func(http.ResponseWriter, *http.Request) {}))
	server.Listener = sonixSlowTLSListener{server.Listener}
	server.StartTLS()
	defer server.Close()

	transport := server.Client().Transport.(*http.Transport)
	dialer := TLSDialer((&net.Dialer{}).DialContext, &Resolver{}, transport.TLSClientConfig)
	address := server.Listener.Addr().String()

	short, cancel := context.WithTimeout(context.Background(), 200*time.Millisecond)
	defer cancel()
	conn, err := dialer(short, "tcp", address)
	if conn != nil {
		conn.Close()
	}
	if !errors.Is(err, context.DeadlineExceeded) {
		t.Fatalf("caller deadline returned %v", err)
	}

	ctx, cancel := context.WithTimeout(context.Background(), 12*time.Second)
	defer cancel()
	conn, err = dialer(ctx, "tcp", address)
	if err != nil {
		t.Fatalf("TLS handshake beyond five seconds failed: %v", err)
	}
	conn.Close()
}
