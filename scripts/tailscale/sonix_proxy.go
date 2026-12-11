//go:build !ts_omit_outboundproxy

package main

import (
	"context"
	"errors"
	"flag"
	"log"
	"net"
	"net/netip"
	"time"

	"tailscale.com/net/socks5"
	"tailscale.com/net/tsdial"
	"tailscale.com/types/logger"
)

func init() {
	hookRegisterOutboundProxyFlags.Set(func() {
		flag.StringVar(&args.socksAddr, "socks5-server", "", "optional IPv4 loopback SOCKS5 listener")
	})
	hookOutboundProxyListen.Set(sonixProxyListen)
}

func sonixProxyListen() proxyStartFunc {
	if args.socksAddr == "" {
		return nil
	}
	addr, err := netip.ParseAddrPort(args.socksAddr)
	if err != nil || addr.Addr() != netip.MustParseAddr("127.0.0.1") {
		log.Print("SOCKS5 requires IPv4 loopback")
		return nil
	}
	listener, err := net.Listen("tcp4", addr.String())
	if err != nil {
		log.Print("SOCKS5 loopback listener unavailable")
		return nil
	}
	return func(logf logger.Logf, dialer *tsdial.Dialer) {
		server := &socks5.Server{
			Logf: logger.Discard,
			Dialer: func(ctx context.Context, network, addr string) (net.Conn, error) {
				if network != "tcp" {
					return nil, errors.New("SOCKS5 supports tailnet TCP only")
				}
				ctx, cancel := context.WithTimeout(ctx, 10*time.Second)
				defer cancel()
				return dialer.DialNetstack(ctx, addr)
			},
		}
		go func() {
			_ = server.Serve(listener)
			logf("SOCKS5 loopback listener stopped")
		}()
	}
}
