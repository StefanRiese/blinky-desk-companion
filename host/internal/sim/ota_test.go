package sim

import (
	"crypto/sha256"
	"encoding/base64"
	"encoding/json"
	"fmt"
	"path/filepath"
	"testing"

	"github.com/StefanRiese/blinky-desk-companion/host/internal/protocol"
)

// The last block sent again (its ack was lost) is acked and not stored twice, as in the
// firmware (firmware/test/test_ota.cpp).
func TestOTARepeatedBlock(t *testing.T) {
	n, err := LoadNVS(filepath.Join(t.TempDir(), "nvs.json"), "buddy-t")
	if err != nil {
		t.Fatal(err)
	}
	d := New(n, nil)
	send := func(m map[string]any) any {
		t.Helper()
		m["t"], m["id"] = "ota", 1
		line, err := json.Marshal(m)
		if err != nil {
			t.Fatal(err)
		}
		e, err := protocol.Decode(line)
		if err != nil {
			t.Fatal(err)
		}
		var got any
		d.handleOTA(e, func(v any) { got = v })
		return got
	}
	block := func(seq int, data string) any {
		return send(map[string]any{"seq": seq, "data": base64.StdEncoding.EncodeToString([]byte(data))})
	}
	sum := sha256.Sum256([]byte("onetwo"))
	send(map[string]any{"begin": map[string]any{"size": 6, "sha256": fmt.Sprintf("%x", sum)}})
	for _, c := range []struct {
		seq  int
		data string
		ack  bool
	}{{-1, "one", false}, {0, "one", true}, {0, "one", true}, {1, "two", true}, {0, "one", false}, {1, "two", true}} {
		if _, ack := block(c.seq, c.data).(protocol.Ack); ack != c.ack {
			t.Errorf("block %d: ack %v, want %v", c.seq, ack, c.ack)
		}
	}
	if got := string(d.ota.data); got != "onetwo" {
		t.Errorf("stored %q", got)
	}
	d.ota = otaState{done: true} // the image is in, but the ack of end was lost
	if _, ack := send(map[string]any{"end": true}).(protocol.Ack); !ack {
		t.Error("end sent again was refused")
	}
}
