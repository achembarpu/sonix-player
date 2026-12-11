package ipnlocal

import (
	"net/netip"
	"testing"

	"tailscale.com/types/ipproto"
	"tailscale.com/types/views"
	"tailscale.com/wgengine/filter"
	"tailscale.com/wgengine/filter/filtertype"
)

func TestSonixTransferFilter(t *testing.T) {
	node4 := netip.MustParsePrefix("100.106.42.21/32")
	node6 := netip.MustParsePrefix("fd7a:115c:a1e0::21/128")
	other := netip.MustParsePrefix("100.106.42.22/32")
	sources := []netip.Prefix{netip.MustParsePrefix("100.106.42.10/32")}
	match := func(proto ipproto.Proto, ip netip.Prefix, lo, hi uint16) filter.Match {
		return filter.Match{
			IPProto: views.SliceOf([]ipproto.Proto{proto}),
			Srcs:    sources,
			Dsts:    []filtertype.NetPortRange{{Net: ip, Ports: filtertype.PortRange{First: lo, Last: hi}}},
		}
	}
	in := []filter.Match{
		match(ipproto.TCP, netip.MustParsePrefix("100.64.0.0/10"), 1, 65535),
		match(ipproto.TCP, node6, 443, 443),
		match(ipproto.TCP, node4, 444, 65535),
		match(ipproto.UDP, node4, 443, 443),
		match(ipproto.TCP, other, 443, 443),
	}
	out := sonixTransferFilter(in, views.SliceOf([]netip.Prefix{node4, node6}))
	if len(out) != 2 {
		t.Fatalf("got %d rules, want two", len(out))
	}
	for i, ip := range []netip.Prefix{node4, node6} {
		rule := out[i]
		if !views.SliceContains(rule.IPProto, ipproto.TCP) || len(rule.Srcs) != 1 || rule.Srcs[0] != sources[0] {
			t.Fatalf("rule %d changed the permitted source or protocol: %+v", i, rule)
		}
		want := filtertype.NetPortRange{Net: ip, Ports: filtertype.PortRange{First: 443, Last: 443}}
		if len(rule.Dsts) != 1 || rule.Dsts[0] != want {
			t.Fatalf("rule %d destination %v, want %v", i, rule.Dsts, want)
		}
	}
	if in[0].Dsts[0].Ports.First != 1 {
		t.Fatal("filter modified the original control-plane rule")
	}
}
