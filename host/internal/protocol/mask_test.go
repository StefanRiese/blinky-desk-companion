// Tests for masking secrets, restoring them and reading settings in several messages.
package protocol

import (
	"encoding/json"
	"os"
	"reflect"
	"strings"
	"testing"
)

// TestMaskExamples checks the golden lines that the firmware's tests check, too.
func TestMaskExamples(t *testing.T) {
	b, err := os.ReadFile("../../../protocol/examples/mask.ndjson")
	if err != nil {
		t.Fatal(err)
	}
	for i, line := range strings.Split(strings.TrimSpace(string(b)), "\n") {
		var c struct {
			Mask, Next, Prev, Out any
			Err                   bool
		}
		if err := json.Unmarshal([]byte(line), &c); err != nil {
			t.Fatalf("line %d: %v", i+1, err)
		}
		if c.Mask != nil {
			if got := MaskValue(c.Mask); !reflect.DeepEqual(got, c.Out) {
				t.Errorf("line %d: masked %v, want %v", i+1, got, c.Out)
			}
			continue
		}
		got, err := RestoreSources(c.Next, c.Prev)
		if (err != nil) != c.Err || !reflect.DeepEqual(got, c.Out) {
			t.Errorf("line %d: restored %v, %v, want %v", i+1, got, err, c.Out)
		}
	}
}

func TestReadConfigInPages(t *testing.T) {
	var froms []any
	reply, err := ReadConfig([]string{"*"}, func(msg map[string]any) (map[string]any, error) {
		froms = append(froms, msg["from"])
		if msg["from"] == nil {
			return map[string]any{"t": "config", "values": map[string]any{"a": 1.0}, "next": 5.0}, nil
		}
		return map[string]any{"t": "config", "values": map[string]any{"b": 2.0}, "too_long": []any{"sources"}}, nil
	})
	want := map[string]any{"t": "config", "values": map[string]any{"a": 1.0, "b": 2.0}, "too_long": []any{"sources"}}
	if err != nil || !reflect.DeepEqual(reply, want) || !reflect.DeepEqual(froms, []any{nil, 5}) {
		t.Errorf("reply %v, %v (asked from %v)", reply, err, froms)
	}
}
