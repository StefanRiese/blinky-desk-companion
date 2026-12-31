package protocol

import (
	"errors"
	"fmt"
)

// Restoring masked secrets. An editor gets the sources with "***" for each secret and sends
// the whole list back when something in it changes. The stored secrets must then stay. The
// device does this itself; buddy-link does it too, for firmware up to 0.4.0, which would
// store the "***".

var errNoSecret = errors.New("no stored secret")

// hasMasked reports whether a masked secret is somewhere in v.
func hasMasked(v any) bool {
	switch t := v.(type) {
	case map[string]any:
		for _, val := range t {
			if hasMasked(val) {
				return true
			}
		}
	case []any:
		for _, val := range t {
			if hasMasked(val) {
				return true
			}
		}
	case string:
		found := t == Masked
		mapURL(t, func(_, value string) string {
			found = found || value == Masked
			return value
		})
		return found
	}
	return false
}

// restore returns next with every "***" replaced by the value at the same place in prev.
func restore(next, prev any) (any, error) {
	switch t := next.(type) {
	case string:
		if t == Masked {
			if prev == nil || prev == "" {
				return nil, errNoSecret
			}
			return prev, nil
		}
		// A URL: by name, and in order when a name comes twice.
		stored := map[string][]string{}
		if p, ok := prev.(string); ok {
			mapURL(p, func(name, value string) string {
				stored[name] = append(stored[name], value)
				return value
			})
		}
		used := map[string]int{}
		var err error
		out := mapURL(t, func(name, value string) string {
			n := used[name]
			used[name]++
			if value != Masked {
				return value
			}
			if n >= len(stored[name]) {
				err = errNoSecret
				return ""
			}
			return stored[name][n]
		})
		return out, err
	case map[string]any:
		pm, _ := prev.(map[string]any)
		out := make(map[string]any, len(t))
		for k, v := range t {
			r, err := restore(v, pm[k])
			if err != nil {
				return nil, err
			}
			out[k] = r
		}
		return out, nil
	case []any:
		pa, _ := prev.([]any)
		out := make([]any, len(t))
		for i, v := range t {
			var p any
			if i < len(pa) {
				p = pa[i]
			}
			r, err := restore(v, p)
			if err != nil {
				return nil, err
			}
			out[i] = r
		}
		return out, nil
	}
	return next, nil
}

// RestoreSources returns the sources list next with every "***" replaced by the secret
// stored in prev. A source is found by its sid, or by its place in the list if it was
// renamed. A secret is only put back while the source's URL still goes to the same server:
// otherwise anyone who may change settings could have a hidden token sent to them.
func RestoreSources(next, prev any) (any, error) {
	list, ok := next.([]any)
	if !ok || !hasMasked(next) {
		return next, nil
	}
	old, _ := prev.([]any)
	field := func(v any, key string) string {
		m, _ := v.(map[string]any)
		s, _ := m[key].(string)
		return s
	}
	find := func(list []any, sid string) any {
		for _, v := range list {
			if field(v, "sid") == sid {
				return v
			}
		}
		return nil
	}
	url := func(v any) string {
		m, _ := v.(map[string]any)
		return field(m["p"], "url")
	}
	out := make([]any, len(list))
	for i, v := range list {
		out[i] = v
		if !hasMasked(v) {
			continue
		}
		sid := field(v, "sid")
		match := find(old, sid)
		if match == nil && i < len(old) && find(list, field(old[i], "sid")) == nil {
			match = old[i] // renamed
		}
		if match != nil && origin(url(v)) != origin(url(match)) {
			return nil, fmt.Errorf("sources: %s: the address changed, enter its token or password again", sid)
		}
		r, err := restore(v, match)
		if err != nil {
			return nil, fmt.Errorf("sources: %s: enter its token or password (%s stands for a stored one)", sid, Masked)
		}
		out[i] = r
	}
	return out, nil
}

// Ask sends a config message to a device and returns its reply.
type Ask func(msg map[string]any) (map[string]any, error)

// ReadConfig asks for settings (get as in the config message) and returns the reply with
// all values. The device sends them in several messages when they don't fit one line; a
// setting too long for a line is named in the reply's too_long.
func ReadConfig(get []string, ask Ask) (map[string]any, error) {
	values, tooLong := map[string]any{}, []any{}
	for from := 0; ; {
		msg := map[string]any{"t": "config", "get": get}
		if from > 0 {
			msg["from"] = from
		}
		reply, err := ask(msg)
		if err != nil || reply["t"] == "err" {
			return reply, err
		}
		page, _ := reply["values"].(map[string]any)
		for k, v := range page {
			values[k] = v
		}
		long, _ := reply["too_long"].([]any)
		tooLong = append(tooLong, long...)
		next, _ := reply["next"].(float64)
		if int(next) <= from {
			reply["values"] = values
			delete(reply, "next")
			delete(reply, "too_long")
			if len(tooLong) > 0 {
				reply["too_long"] = tooLong
			}
			return reply, nil
		}
		from = int(next)
	}
}

// RestoreSet puts the stored secrets back into the sources of a config "set", if they are
// masked there. It asks the device for them.
func RestoreSet(set map[string]any, ask Ask) error {
	if !hasMasked(set["sources"]) {
		return nil
	}
	reply, err := ReadConfig([]string{"sources"}, ask)
	if err != nil {
		return err
	}
	values, _ := reply["values"].(map[string]any)
	sources, err := RestoreSources(set["sources"], values["sources"])
	if err == nil {
		set["sources"] = sources
	}
	return err
}
