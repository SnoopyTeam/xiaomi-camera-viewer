package stream

import (
	"github.com/spec8472/xiaomi-viewer/bridge/internal/miss"
	"strings"
	"testing"
)

func TestSpeakerReplySummary(t *testing.T) {
	var s Session
	if s.SpeakerReplySummary() != "none" {
		t.Fatal("unexpected reply")
	}
	s.speakerReply.Store(&reply{cmd: miss.CmdSpeakerStartRes, body: []byte(`{"result":"success","code":0,"codec":1032,"sample_rate":16000,"secret":"should-not-appear"}`)})
	got := s.SpeakerReplySummary()
	if got != "present-json result=success code=0 codec=1032 sample_rate=16000" {
		t.Fatal(got)
	}
	if got := speakerSummary([]byte(`{"result":"private-value"}`)); strings.Contains(got, "private-value") {
		t.Fatal("unapproved value")
	}
	if got := speakerSummary([]byte{1, 2, 3}); got != "present-nonjson bytes=3" {
		t.Fatal(got)
	}
}
