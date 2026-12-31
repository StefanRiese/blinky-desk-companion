package sim

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/StefanRiese/blinky-desk-companion/host/internal/protocol"
)

func TestNVSSecretsAndSet(t *testing.T) {
	n, err := LoadNVS(filepath.Join(t.TempDir(), "nvs.json"), "buddy-t")
	if err != nil {
		t.Fatal(err)
	}
	if err := n.SetMany(map[string]any{"link.token": "tok", "wifi.pass": "pw"}); err != nil {
		t.Fatal(err)
	}
	m := n.Masked()
	if m["link"].(map[string]any)["token"] != "***" {
		t.Fatal("token not masked")
	}
	// Saving the masked tree back keeps the secrets.
	if err := n.Replace(m); err != nil {
		t.Fatal(err)
	}
	if n.String("link.token") != "tok" || n.String("wifi.pass") != "pw" {
		t.Fatal("secrets lost on save of masked tree")
	}
	// Sources are matched by sid when restoring secrets.
	n.SetMany(map[string]any{"sources": []any{
		map[string]any{"sid": "a", "src": "http", "p": map[string]any{"token": "A"}},
		map[string]any{"sid": "b", "src": "http", "p": map[string]any{"token": "B"}},
	}})
	m = n.Masked()
	srcs := m["sources"].([]any)
	m["sources"] = []any{srcs[1], srcs[0]}
	if err := n.Replace(m); err != nil {
		t.Fatal(err)
	}
	cfgs, _ := n.Sources()
	if cfgs[0].SID != "b" || cfgs[0].P["token"] != "B" || cfgs[1].P["token"] != "A" {
		t.Fatalf("secrets not matched by sid: %+v", cfgs)
	}
	if err := n.SetMany(map[string]any{"sources": []any{map[string]any{"sid": "x"}}}); err == nil {
		t.Fatal("invalid sources accepted")
	}
	if n.String("dev") != "buddy-t" {
		t.Fatal("failed SetMany changed settings")
	}
	flat := n.Flat([]string{"link"})
	if flat["link.token"] != "***" || len(flat) != 3 {
		t.Fatalf("unexpected flat %v", flat)
	}
}

func TestLocationAuto(t *testing.T) {
	n, err := LoadNVS(filepath.Join(t.TempDir(), "nvs.json"), "buddy-t")
	if err != nil {
		t.Fatal(err)
	}
	d := New(n, nil)
	if !n.Bool("location.auto") {
		t.Fatal("location.auto should be on by default")
	}
	d.mu.Lock()
	d.rerouteLocked()
	if d.assign["geo"] == nil {
		t.Fatal("no geo source while location.auto is on")
	}
	d.mu.Unlock()

	// A found location becomes the device's location.
	d.applyResult(protocol.Envelope{T: "data", Raw: []byte(
		`{"t":"data","kv":{"geo.lat":53.5507,"geo.lon":9.993,"geo.city":"Hamburg","geo.tz":"Europe/London"}}`)}, "host")
	if n.Float("location.lat", 0) != 53.5507 || n.String("location.name") != "Hamburg" ||
		n.String("location.tz") != "Europe/London" || !n.Bool("location.auto") {
		t.Fatalf("location not applied: %v", n.Tree()["location"])
	}

	// Unchanged values keep it on; a location set by hand turns it off and drops the lookup.
	if err := n.SetMany(map[string]any{"location.lat": 53.5507, "units.temp": "F"}); err != nil || !n.Bool("location.auto") {
		t.Fatal("saving the same location turned location.auto off")
	}
	if err := n.SetMany(map[string]any{"location.lat": 48.1}); err != nil || n.Bool("location.auto") {
		t.Fatal("a location set by hand kept location.auto on")
	}
	d.mu.Lock()
	d.rerouteLocked()
	if d.assign["geo"] != nil {
		t.Fatal("geo source still there with location.auto off")
	}
	d.mu.Unlock()
	d.applyGeo()
	if n.Float("location.lat", 0) != 48.1 {
		t.Fatal("found location applied while location.auto is off")
	}
}

func TestNVSColor(t *testing.T) {
	path := filepath.Join(t.TempDir(), "nvs.json")
	// A file saved before ui.color existed still loads.
	if err := os.WriteFile(path, []byte(`{"dev":"buddy-t","ui":{"rotation":"0"}}`), 0o644); err != nil {
		t.Fatal(err)
	}
	n, err := LoadNVS(path, "buddy-t")
	if err != nil {
		t.Fatalf("old file: %v", err)
	}
	if err := n.SetMany(map[string]any{"ui.color": "green"}); err == nil {
		t.Fatal("ui.color must be #RRGGBB")
	}
	if err := n.SetMany(map[string]any{"ui.color": "#4ade80"}); err != nil {
		t.Fatal(err)
	}
}

// Editors send the whole sources list back with its tokens masked.
func TestSetKeepsMaskedSourceTokens(t *testing.T) {
	d := newTestDevice(t)
	src := func(url, token string) map[string]any {
		return map[string]any{"sources": []any{map[string]any{"sid": "a", "src": "http",
			"p": map[string]any{"url": url, "headers": map[string]any{"PRIVATE-TOKEN": token}}}}}
	}
	if err := d.nvs.SetMany(src("https://a.example/1", "T")); err != nil {
		t.Fatal(err)
	}
	if err := d.nvs.SetMany(src("https://a.example/2", "***")); err != nil {
		t.Fatal(err)
	}
	cfgs, _ := d.nvs.Sources()
	if cfgs[0].P["url"] != "https://a.example/2" || cfgs[0].P["headers"].(map[string]any)["PRIVATE-TOKEN"] != "T" {
		t.Errorf("stored %+v", cfgs[0].P)
	}
	if err := d.nvs.SetMany(src("https://evil.example", "***")); err == nil {
		t.Error("a stored token may not go to another server")
	}
	if err := d.nvs.SetMany(map[string]any{"dev": ""}); err == nil {
		t.Error("empty dev accepted")
	}
}

func TestFailedSaveChangesNothing(t *testing.T) {
	d := newTestDevice(t)
	d.nvs.path = t.TempDir() // a directory can't be written as a file
	if err := d.nvs.SetMany(map[string]any{"units.temp": "F"}); err == nil || d.nvs.String("units.temp") != "C" {
		t.Errorf("%v, units.temp %s", err, d.nvs.String("units.temp"))
	}
}

func TestConfigSetWithGetAndPages(t *testing.T) {
	d := newTestDevice(t)
	var got []any
	reply := func(v any) {
		if _, err := protocol.Encode(v); err != nil {
			t.Errorf("reply too long: %v", err)
		}
		got = append(got, v)
	}
	d.handleConfig(mustEnvelope(t, `{"t":"config","id":1,"set":{"units.temp":"F"},"get":["units"]}`), reply)
	if c, ok := got[0].(protocol.Config); !ok || len(got) != 1 || c.Values["units.temp"] != "F" {
		t.Fatalf("set with get: %#v", got)
	}
	got = nil
	if err := d.nvs.SetMany(map[string]any{"location.name": strings.Repeat("x", 1500)}); err != nil {
		t.Fatal(err)
	}
	seen, from := 0, 0
	for {
		d.handleConfig(mustEnvelope(t, fmt.Sprintf(`{"t":"config","id":2,"get":["*"],"from":%d}`, from)), reply)
		c := got[len(got)-1].(protocol.Config)
		seen += len(c.Values)
		if c.Next == 0 {
			break
		}
		from = c.Next
	}
	if all := len(d.nvs.Flat([]string{"*"})); len(got) < 2 || seen != all {
		t.Errorf("%d values in %d messages, want %d", seen, len(got), all)
	}
	d.nvs.SetMany(map[string]any{"location.name": strings.Repeat("x", 3000)})
	d.handleConfig(mustEnvelope(t, `{"t":"config","id":3,"get":["location.name"]}`), reply)
	if c := got[len(got)-1].(protocol.Config); len(c.TooLong) != 1 || c.TooLong[0] != "location.name" {
		t.Errorf("too long: %+v", c)
	}
}
