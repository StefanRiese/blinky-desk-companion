package protocol

import (
	"encoding/json"
	"strings"
)

// Masked replaces secret values in logs, APIs and config exports.
const Masked = "***"

// The firmware masks and restores the same way (firmware/components/app_core/src/mask.cpp):
// keep the lists below and the rules in sync.

// secretWords: a key that ends in one of these names a secret ("PRIVATE-TOKEN", "x_api_key").
var secretWords = []string{"token", "secret", "password", "passwd", "authorization", "api_key", "apikey",
	"access_key", "private_key", "cookie"}

// publicHeaders are the HTTP headers that are shown; every other one may carry a secret.
var publicHeaders = map[string]bool{"accept": true, "accept_language": true, "accept_encoding": true,
	"content_type": true, "user_agent": true, "cache_control": true}

// urlSecrets are names that mean a secret in a URL's query, besides the ones of IsSecretKey.
var urlSecrets = map[string]bool{"key": true, "appid": true, "sig": true, "signature": true}

func normalKey(key string) string { return strings.ReplaceAll(strings.ToLower(key), "-", "_") }

// IsSecretKey reports whether a (possibly dotted) key names a secret.
func IsSecretKey(key string) bool {
	if i := strings.LastIndexByte(key, '.'); i >= 0 {
		key = key[i+1:]
	}
	key = normalKey(key)
	if key == "pass" || strings.HasSuffix(key, "_pass") {
		return true
	}
	for _, w := range secretWords {
		if strings.HasSuffix(key, w) {
			return true
		}
	}
	return false
}

// MaskValue returns a copy of v (decoded JSON) with secret values replaced: those of secret
// keys, HTTP headers, and secrets inside URLs.
func MaskValue(v any) any { return maskValue(v, "") }

// maskValue masks v, the value of key parent.
func maskValue(v any, parent string) any {
	switch t := v.(type) {
	case map[string]any:
		out := make(map[string]any, len(t))
		for k, val := range t {
			switch {
			case parent == "pick": // names chosen by the user → where the value is
				out[k] = val
			case IsSecretKey(k) || (parent == "headers" && !publicHeaders[normalKey(k)]):
				if s, ok := val.(string); ok && s == "" {
					out[k] = ""
				} else {
					out[k] = Masked
				}
			default:
				out[k] = maskValue(val, k)
			}
		}
		return out
	case []any:
		out := make([]any, len(t))
		for i, val := range t {
			out[i] = maskValue(val, "")
		}
		return out
	case string:
		return mapURL(t, func(string, string) string { return Masked })
	default:
		return v
	}
}

// MaskJSON masks secrets in an encoded JSON object. Invalid input is returned unchanged.
func MaskJSON(b []byte) []byte {
	var v any
	if err := json.Unmarshal(b, &v); err != nil {
		return b
	}
	out, err := json.Marshal(MaskValue(v))
	if err != nil {
		return b
	}
	return out
}

// splitURL cuts an http(s) URL into scheme ("https://"), authority and the rest.
func splitURL(s string) (scheme, authority, rest string, ok bool) {
	i := strings.Index(s, "://")
	if i < 0 {
		return "", "", "", false
	}
	if p := strings.ToLower(s[:i]); p != "http" && p != "https" {
		return "", "", "", false
	}
	scheme, rest = s[:i+3], s[i+3:]
	end := strings.IndexAny(rest, "/?#")
	if end < 0 {
		end = len(rest)
	}
	return scheme, rest[:end], rest[end:], true
}

// mapURL replaces every secret in an http(s) URL with f(name, value): the password (or the
// only part) before the "@", and query parameters with a secret name. Other strings and
// empty values stay as they are.
func mapURL(s string, f func(name, value string) string) string {
	scheme, auth, rest, ok := splitURL(s)
	if !ok {
		return s
	}
	if at := strings.LastIndexByte(auth, '@'); at > 0 {
		user, pass, both := strings.Cut(auth[:at], ":")
		switch {
		case both && pass != "":
			auth = user + ":" + f("@", pass) + auth[at:]
		case !both:
			auth = f("@", user) + auth[at:]
		}
	}
	rest, frag, hasFrag := strings.Cut(rest, "#")
	path, query, hasQuery := strings.Cut(rest, "?")
	out := scheme + auth + path
	if hasQuery {
		params := strings.Split(query, "&")
		for i, p := range params {
			name, value, _ := strings.Cut(p, "=")
			if value != "" && (IsSecretKey(name) || urlSecrets[normalKey(name)]) {
				params[i] = name + "=" + f(name, value)
			}
		}
		out += "?" + strings.Join(params, "&")
	}
	if hasFrag {
		out += "#" + frag
	}
	return out
}

// origin returns where a URL goes: scheme, host and port. "" for anything unusual.
func origin(s string) string {
	scheme, auth, _, ok := splitURL(s)
	if !ok || strings.ContainsAny(s, "\\ \t\r\n") {
		return ""
	}
	return strings.ToLower(scheme + auth[strings.LastIndexByte(auth, '@')+1:])
}
