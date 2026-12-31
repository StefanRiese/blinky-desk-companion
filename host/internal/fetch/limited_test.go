// Tests for limited requests (devices on the network without a token) and proxy addresses.
package fetch

import (
	"context"
	"errors"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"
)

func TestLimitedCantReachThisComputer(t *testing.T) {
	hits := 0
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		hits++
		w.Write([]byte(`{"a":1}`))
	}))
	defer srv.Close()
	c, err := New(Options{Timeout: 5 * time.Second})
	if err != nil {
		t.Fatal(err)
	}
	var out any
	if err := c.GetJSON(context.Background(), srv.URL, nil, &out); err != nil || hits != 1 {
		t.Fatalf("normal request: %v", err)
	}
	_, port, _ := strings.Cut(strings.TrimPrefix(srv.URL, "http://"), ":")
	for _, u := range []string{srv.URL, "http://localhost:" + port, "http://0.0.0.0:" + port, "http://[::1]:" + port,
		"http://[::ffff:127.0.0.1]:" + port, "http://169.254.169.254/latest"} {
		if err := c.GetJSON(Limited(context.Background()), u, nil, &out); !errors.Is(err, errOwn) {
			t.Errorf("%s: %v, want refused", u, err)
		}
	}
	// Also when only the connection shows where it goes (a redirect, or DNS that changed).
	if _, err := c.limited.Get(srv.URL); !errors.Is(err, errOwn) {
		t.Errorf("connect: %v, want refused", err)
	}
	if hits != 1 {
		t.Errorf("%d requests arrived, want 1", hits)
	}
}

func TestLimitedMayUseLocalProxy(t *testing.T) {
	proxied := ""
	proxy := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		proxied = r.URL.String()
		w.Write([]byte(`{"a":1}`))
	}))
	defer proxy.Close()
	c, err := New(Options{Timeout: 5 * time.Second, ProxyURL: proxy.URL})
	if err != nil {
		t.Fatal(err)
	}
	var out any
	if err := c.GetJSON(Limited(context.Background()), "http://192.0.2.1/x", nil, &out); err != nil || proxied != "http://192.0.2.1/x" {
		t.Errorf("through a local proxy: %v (%q)", err, proxied)
	}
	if err := c.GetJSON(Limited(context.Background()), "http://127.0.0.1:1/x", nil, &out); !errors.Is(err, errOwn) {
		t.Errorf("own address through the proxy: %v, want refused", err)
	}
}

func TestCheckProxy(t *testing.T) {
	for s, ok := range map[string]bool{"http://proxy:3128": true, "socks5://10.0.0.1:1080": true,
		"proxy:3128": false, "ht!tp://x": false, "http://": false, "ftp://x": false} {
		if err := CheckProxy(s); (err == nil) != ok {
			t.Errorf("%s: %v", s, err)
		}
	}
}
