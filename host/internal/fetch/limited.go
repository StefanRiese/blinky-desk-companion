// Limited requests: a device on the network that sent no token may still name any URL for
// its http source. Requests for it must not reach services that only this computer can see
// (localhost, link-local addresses, its own addresses behind a firewall).
package fetch

import (
	"context"
	"errors"
	"net"
	"net/http"
	"net/netip"
	"net/url"
	"sync"
	"syscall"
	"time"
)

var errOwn = errors.New("this address is on the Buddy Link computer itself; devices on the network need a token (tcp.token) for that")

type limitedKey struct{}

// Limited returns a context whose requests can't reach this computer's own services.
func Limited(ctx context.Context) context.Context {
	return context.WithValue(ctx, limitedKey{}, true)
}

// IsLimited reports whether ctx comes from Limited.
func IsLimited(ctx context.Context) bool { return ctx.Value(limitedKey{}) != nil }

// IsOwn reports whether addr ("host:port" with an IP address) is this computer.
func IsOwn(addr string) bool {
	ap, err := netip.ParseAddrPort(addr)
	return err == nil && own(ap.Addr())
}

func own(ip netip.Addr) bool {
	ip = ip.Unmap().WithZone("")
	if ip.IsLoopback() || ip.IsUnspecified() || ip.IsLinkLocalUnicast() || ip.IsLinkLocalMulticast() {
		return true
	}
	addrs, _ := net.InterfaceAddrs()
	for _, a := range addrs {
		if n, ok := a.(*net.IPNet); ok {
			if mine, ok := netip.AddrFromSlice(n.IP); ok && mine.Unmap() == ip {
				return true
			}
		}
	}
	return false
}

// checkOwn refuses a URL whose host is this computer. A name that can't be resolved here is
// left to the connection (or to the proxy).
func checkOwn(ctx context.Context, u *url.URL) error {
	ips, err := net.DefaultResolver.LookupNetIP(ctx, "ip", u.Hostname())
	if err != nil {
		return nil
	}
	for _, ip := range ips {
		if own(ip) {
			return errOwn
		}
	}
	return nil
}

// limitedHTTP is a client like the one with transport tr that refuses this computer's own
// addresses: before each request and redirect, and again when it connects (the name could
// resolve to another address by then). Only the proxy itself may be local.
func limitedHTTP(tr *http.Transport, timeout time.Duration) *http.Client {
	tr = tr.Clone()
	var proxies sync.Map // "host:port" of the proxies in use
	if proxy := tr.Proxy; proxy != nil {
		tr.Proxy = func(r *http.Request) (*url.URL, error) {
			u, err := proxy(r)
			if u != nil {
				proxies.Store(hostPort(u), true)
			}
			return u, err
		}
	}
	plain := &net.Dialer{Timeout: 30 * time.Second, KeepAlive: 30 * time.Second}
	checked := *plain
	checked.Control = func(_, address string, _ syscall.RawConn) error {
		if IsOwn(address) {
			return errOwn
		}
		return nil
	}
	tr.DialContext = func(ctx context.Context, network, addr string) (net.Conn, error) {
		if _, ok := proxies.Load(addr); ok {
			return plain.DialContext(ctx, network, addr)
		}
		return checked.DialContext(ctx, network, addr)
	}
	return &http.Client{Transport: tr, Timeout: timeout, CheckRedirect: func(r *http.Request, via []*http.Request) error {
		if len(via) >= 10 {
			return errors.New("stopped after 10 redirects")
		}
		return checkOwn(r.Context(), r.URL)
	}}
}

// hostPort is the address the transport dials for a proxy URL.
func hostPort(u *url.URL) string {
	port := u.Port()
	if port == "" {
		port = map[string]string{"http": "80", "https": "443", "socks5": "1080", "socks5h": "1080"}[u.Scheme]
	}
	return net.JoinHostPort(u.Hostname(), port)
}
