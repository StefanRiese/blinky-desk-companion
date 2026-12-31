// Test for the TCP transport: closed connections leave nothing behind.
package tcp

import (
	"context"
	"net"
	"runtime"
	"testing"
	"time"

	"github.com/StefanRiese/blinky-desk-companion/host/internal/events"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/hub"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/session"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/source"
)

func TestClosedConnectionsLeaveNoGoroutines(t *testing.T) {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	served := make(chan error, 1)
	go func() {
		served <- ServeListener(ctx, ln, session.Options{Registry: source.NewRegistryWith(), Hub: hub.New(events.NewBus())})
	}()
	defer func() { cancel(); <-served }()
	before := runtime.NumGoroutine()
	for range 50 {
		conn, err := net.Dial("tcp", ln.Addr().String())
		if err != nil {
			t.Fatal(err)
		}
		conn.Close()
	}
	n := 0
	for range 50 { // the sessions need a moment to end
		if n = runtime.NumGoroutine(); n <= before+5 {
			return
		}
		time.Sleep(100 * time.Millisecond)
	}
	t.Errorf("%d goroutines after 50 closed connections, %d before", n, before)
}
