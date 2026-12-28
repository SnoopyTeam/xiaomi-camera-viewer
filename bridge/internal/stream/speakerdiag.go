package stream

import (
	"bytes"
	"encoding/json"
	"fmt"
)

// Summarize only the speaker response, never the body or unknown field values.
// The diagnostic must not disclose identifiers or other camera data.
func speakerSummary(body []byte) string {
	body = bytes.TrimRight(body, "\x00")
	var fields map[string]json.RawMessage
	if json.Unmarshal(body, &fields) != nil || fields == nil {
		return fmt.Sprintf("present-nonjson bytes=%d", len(body))
	}
	out := "present-json"
	for _, key := range []string{"result", "code", "status", "codec", "sample_rate", "samplerate", "rate"} {
		raw, ok := fields[key]
		if !ok {
			continue
		}
		var n int
		if json.Unmarshal(raw, &n) == nil && !bytes.Equal(raw, []byte("null")) && n >= -1000000000 && n <= 1000000000 {
			out += fmt.Sprintf(" %s=%d", key, n)
			continue
		}
		var x string
		if json.Unmarshal(raw, &x) == nil {
			switch x {
			case "success", "ok", "error", "fail", "failed", "busy", "opus", "pcm", "pcma", "pcmu":
				out += fmt.Sprintf(" %s=%s", key, x)
				continue
			}
		}
		out += " " + key + "=present"
	}
	return out
}

func (s *Session) SpeakerReplySummary() string {
	if r := s.speakerReply.Load(); r != nil {
		return speakerSummary(r.body)
	}
	return "none"
}
