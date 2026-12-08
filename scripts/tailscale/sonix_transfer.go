package ipnlocal

import (
	"context"
	"crypto/tls"
	"errors"
	"io"
	"log"
	"net"
	"net/http"
	"net/netip"
	"os"
	"strings"
	"sync"
	"syscall"
	"time"

	"tailscale.com/ipn"
	"tailscale.com/ipn/ipnlocal/sonixtransfer"
	"tailscale.com/types/ipproto"
	"tailscale.com/types/views"
	"tailscale.com/wgengine/filter"
	"tailscale.com/wgengine/filter/filtertype"
)

const sonixTransferPort = 443
const sonixTransferMount = "/mnt/sd_0"

// The control plane still determines who can connect. Narrow even a broad
// tailnet grant to the node's own addresses and the one temporary TCP port.
func sonixTransferFilter(matches []filter.Match, addrs views.Slice[netip.Prefix]) []filter.Match {
	var result []filter.Match
	for _, match := range matches {
		if !views.SliceContains(match.IPProto, ipproto.TCP) {
			continue
		}
		var destinations []filtertype.NetPortRange
		for _, address := range addrs.All() {
			for _, dst := range match.Dsts {
				if dst.Net.Contains(address.Addr()) && dst.Ports.Contains(sonixTransferPort) {
					destinations = append(destinations, filtertype.NetPortRange{
						Net:   netip.PrefixFrom(address.Addr(), address.Addr().BitLen()),
						Ports: filtertype.PortRange{First: sonixTransferPort, Last: sonixTransferPort},
					})
					break
				}
			}
		}
		if len(destinations) > 0 {
			match.IPProto = views.SliceOf([]ipproto.Proto{ipproto.TCP})
			match.Dsts = destinations
			match.Caps = nil
			result = append(result, match)
		}
	}
	return result
}

// Feeds incoming netstack connections straight to HTTP. No listener is
// created in the Linux network namespace or on the LAN.
type sonixTransferListener struct {
	connections chan net.Conn
	closed      chan struct{}
	once        sync.Once
}

func (l *sonixTransferListener) Accept() (net.Conn, error) {
	select {
	case conn := <-l.connections:
		return conn, nil
	case <-l.closed:
		return nil, net.ErrClosed
	}
}

func (l *sonixTransferListener) Close() error {
	l.once.Do(func() { close(l.closed) })
	return nil
}

func (l *sonixTransferListener) Addr() net.Addr { return &net.TCPAddr{Port: sonixTransferPort} }

func (l *sonixTransferListener) offer(conn net.Conn) error {
	select {
	case l.connections <- conn:
		return nil
	case <-l.closed:
		return conn.Close()
	case <-time.After(time.Second):
		return conn.Close()
	}
}

type sonixTransfer struct {
	host     string
	listener *sonixTransferListener
	server   *http.Server
	share    *sonixtransfer.Share
}

func (t *sonixTransfer) close() {
	_ = t.listener.Close()
	_ = t.server.Close()
	_ = t.share.Close()
}

func sonixTransferCardMounted() bool {
	var parent, root syscall.Stat_t
	return syscall.Stat("/mnt", &parent) == nil && syscall.Stat(sonixTransferMount, &root) == nil &&
		parent.Dev != root.Dev
}

func (b *LocalBackend) sonixTransferHostLocked() string {
	nm := b.currentNode().NetMap()
	if b.state != ipn.Running || nm == nil || !nm.SelfNode.Valid() {
		return ""
	}
	host := strings.TrimSuffix(nm.SelfNode.Name(), ".")
	if !strings.HasSuffix(host, ".ts.net") {
		return ""
	}
	for _, certHost := range nm.DNS.CertDomains {
		if host == certHost {
			return host
		}
	}
	return ""
}

// SetSonixTransfer is called only over the owner-only LocalAPI socket. Actual
// exposure is ephemeral and independent of the Sonix preference on disk.
func (b *LocalBackend) SetSonixTransfer(on bool) (string, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	if !on {
		b.stopSonixTransferLocked()
		b.updateFilterLocked(b.pm.CurrentPrefs())
		return "", nil
	}
	host := b.sonixTransferHostLocked()
	if host == "" {
		return "", errors.New("transfer needs a connected node with tailnet HTTPS enabled")
	}
	if b.sonixTransfer != nil && b.sonixTransfer.host == host {
		return "https://" + host, nil
	}
	b.stopSonixTransferLocked()
	b.updateFilterLocked(b.pm.CurrentPrefs())
	if !sonixTransferCardMounted() {
		return "", errors.New("transfer needs a mounted microSD card")
	}
	path := sonixTransferMount + "/Sonix Transfer"
	if err := os.Mkdir(path, 0755); err != nil && !errors.Is(err, os.ErrExist) {
		return "", errors.New("could not create the transfer inbox")
	}
	info, err := os.Lstat(path)
	if err != nil || !info.IsDir() {
		return "", errors.New("invalid transfer inbox")
	}
	share, err := sonixtransfer.Open(path, host)
	if err != nil {
		return "", errors.New("could not open the transfer inbox")
	}
	listener := &sonixTransferListener{connections: make(chan net.Conn), closed: make(chan struct{})}
	server := &http.Server{
		Handler: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			if !sonixTransferCardMounted() {
				http.Error(w, "card unavailable", http.StatusServiceUnavailable)
				return
			}
			share.ServeHTTP(w, r)
		}),
		ReadHeaderTimeout: 5 * time.Second,
		ReadTimeout:       15 * time.Minute,
		WriteTimeout:      15 * time.Minute,
		IdleTimeout:       10 * time.Second,
		MaxHeaderBytes:    8192,
		TLSConfig: &tls.Config{MinVersion: tls.VersionTLS12, GetCertificate: func(hello *tls.ClientHelloInfo) (*tls.Certificate, error) {
			if !strings.EqualFold(hello.ServerName, host) {
				return nil, errors.New("invalid transfer hostname")
			}
			ctx, cancel := context.WithTimeout(hello.Context(), 15*time.Second)
			defer cancel()
			pair, err := b.GetCertPEM(ctx, host)
			if err != nil {
				return nil, errors.New("transfer certificate unavailable")
			}
			cert, err := tls.X509KeyPair(pair.CertPEM, pair.KeyPEM)
			return &cert, err
		}},
		ErrorLog: log.New(io.Discard, "", 0),
	}
	b.sonixTransfer = &sonixTransfer{host: host, listener: listener, server: server, share: share}
	b.updateFilterLocked(b.pm.CurrentPrefs())
	go server.ServeTLS(listener, "", "")
	return "https://" + host, nil
}

func (b *LocalBackend) stopSonixTransferLocked() {
	if transfer := b.sonixTransfer; transfer != nil {
		b.sonixTransfer = nil
		transfer.close()
	}
}

func (b *LocalBackend) sonixTransferHandler(port uint16) func(net.Conn) error {
	if port != sonixTransferPort {
		return nil
	}
	b.mu.Lock()
	defer b.mu.Unlock()
	if transfer := b.sonixTransfer; transfer != nil && transfer.host == b.sonixTransferHostLocked() {
		return transfer.listener.offer
	}
	return nil
}
