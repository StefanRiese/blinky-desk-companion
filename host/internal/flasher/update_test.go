package flasher

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"errors"
	"fmt"
	"testing"

	"github.com/StefanRiese/blinky-desk-companion/host/internal/hub"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/jobs"
)

// otaDevice takes "ota" messages like the firmware: blocks in order, then the SHA-256.
type otaDevice struct {
	got     []byte
	sha     string
	next    int
	failAt  int
	aborted bool

	loseBlock map[int]int // seq → how many times the block is lost on its way in
	loseAck   map[int]int // seq → how many times its ack is lost
	loseEnd   int         // how many times the ack of end is lost
	ended     bool        // the image is in
	oldEnd    bool        // firmware up to 0.4.0: refuses a second end
	old       bool        // firmware up to 0.3.1: refuses a block it already has
}

// errLost is what a request returns when no reply came in time (without the wait).
var errLost = fmt.Errorf("no reply from device: %w", context.DeadlineExceeded)

// lose reports whether to lose this message, and counts it.
func lose(m map[int]int, seq int) bool {
	if m[seq] == 0 {
		return false
	}
	m[seq]--
	return true
}

func (d *otaDevice) ID() string       { return "desk" }
func (d *otaDevice) Info() hub.Info   { return hub.Info{Dev: "desk", Board: "ws146"} }
func (d *otaDevice) Send(v any) error { d.aborted = true; return nil }
func (d *otaDevice) Request(_ context.Context, m map[string]any) (map[string]any, error) {
	switch {
	case m["begin"] != nil:
		d.sha = m["begin"].(map[string]any)["sha256"].(string)
	case m["data"] != nil:
		seq := m["seq"].(int)
		if lose(d.loseBlock, seq) {
			return nil, errLost
		}
		if seq == d.failAt {
			return map[string]any{"t": "err", "msg": "bad block"}, nil
		}
		if !d.old && d.next > 0 && seq == d.next-1 {
			break // already stored: only ack it
		}
		if seq != d.next {
			return map[string]any{"t": "err", "msg": fmt.Sprintf("expected block %d", d.next)}, nil
		}
		b, _ := base64.StdEncoding.DecodeString(m["data"].(string))
		d.got = append(d.got, b...)
		d.next++
		if lose(d.loseAck, seq) {
			return nil, errLost
		}
	case m["end"] == true && d.ended && d.oldEnd:
		return map[string]any{"t": "err", "msg": "no update in progress"}, nil
	case m["end"] == true:
		sum := sha256.Sum256(d.got)
		if hex.EncodeToString(sum[:]) != d.sha {
			return map[string]any{"t": "err", "msg": "SHA-256 differs"}, nil
		}
		d.ended = true
		if d.loseEnd > 0 {
			d.loseEnd--
			return nil, errLost
		}
	default:
		return nil, errors.New("unexpected message")
	}
	return map[string]any{"t": "ack"}, nil
}

func TestSend(t *testing.T) {
	img := bytes.Repeat([]byte("firmware"), 1000) // 8000 bytes: 8 blocks
	js := &jobs.Jobs{}
	runs := 0
	run := func(dev *otaDevice) error {
		runs++
		done := make(chan error, 1)
		// A target per run: a finished job may still count as running for a moment.
		j, err := js.Start("update", fmt.Sprintf("desk%d", runs), func(r jobs.Report) error {
			_, err := Send(context.Background(), dev, img, "0.2.0", r)
			done <- err
			return err
		})
		if err != nil {
			t.Fatal(err)
		}
		err = <-done
		if got, _ := js.Get(j.ID); err == nil && got.Done != len(img) {
			t.Errorf("progress %d of %d", got.Done, len(img))
		}
		return err
	}
	dev := &otaDevice{failAt: -1}
	if err := run(dev); err != nil || !bytes.Equal(dev.got, img) {
		t.Fatalf("send: %v (%d bytes arrived)", err, len(dev.got))
	}
	dev = &otaDevice{failAt: 3}
	if err := run(dev); err == nil || !dev.aborted {
		t.Fatalf("a refused block must stop the update and abort it: %v", err)
	}

	// A lost block or ack is sent again, also to firmware that refuses a repeated block.
	for _, old := range []bool{false, true} {
		dev = &otaDevice{failAt: -1, old: old, loseBlock: map[int]int{2: 2}, loseAck: map[int]int{0: 1, 7: 1}}
		if err := run(dev); err != nil || !bytes.Equal(dev.got, img) || dev.aborted {
			t.Fatalf("send with losses (old firmware %v): %v (%d bytes arrived)", old, err, len(dev.got))
		}
	}
	dev = &otaDevice{failAt: -1, loseBlock: map[int]int{4: blockTries}}
	if err := run(dev); !errors.Is(err, context.DeadlineExceeded) || !dev.aborted {
		t.Fatalf("a block that never arrives must stop the update and abort it: %v", err)
	}
	// A lost ack of "end" is no failed update: the device has the image and restarts.
	for _, oldEnd := range []bool{false, true} {
		for _, n := range []int{1, 100} {
			dev = &otaDevice{failAt: -1, loseEnd: n, oldEnd: oldEnd}
			if err := run(dev); err != nil || dev.aborted {
				t.Fatalf("lost ack of end (old firmware %v, %d times): %v", oldEnd, n, err)
			}
		}
	}
	// "expected block" to a first try is a real error.
	dev = &otaDevice{failAt: -1, old: true, next: 1}
	if err := run(dev); err == nil || !dev.aborted {
		t.Fatalf("a device that is out of step must stop the update: %v", err)
	}
}

func TestCanUpdate(t *testing.T) {
	for _, c := range []struct {
		fw   string
		caps []string
		want bool
	}{
		{"0.1.3", nil, false},
		{"0.1.3", []string{"ota"}, true},
		{"0.2.0", nil, true},
		{"1.0.0", nil, true},
		{"0.0.0-dev+abc1234", nil, true},
		{"", nil, true},
	} {
		if got := CanUpdate(hub.Info{FW: c.fw, Caps: c.caps}); got != c.want {
			t.Errorf("CanUpdate(%q, %v) = %v, want %v", c.fw, c.caps, got, c.want)
		}
	}
}
