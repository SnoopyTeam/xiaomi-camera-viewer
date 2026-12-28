package recordings

import (
	"encoding/json"
	"reflect"
	"testing"
)

func TestNative(t *testing.T) {
	for _, speed := range []int{1, 4, 16} {
		b, err := NativeRequest([]NativeEntry{{0, 100, 58}, {10, 102, 56}}, speed)
		var v map[string]any
		if err != nil || json.Unmarshal([]byte(b), &v) != nil || len(v) != 7 || v["sessionid"] != float64(100) || v["autoswitchtolive"] != float64(0) {
			t.Fatal(b)
		}
		for k, p := range map[string][]any{"channel": {0., 10.}, "offset": {53., 51.}, "speed": {float64(speed), float64(speed)}, "endtime": {0., 0.}, "starttime": {100., 102.}} {
			if !reflect.DeepEqual(v[k], p) {
				t.Fatal(b)
			}
		}
	}
	if _, e := NativeRequest([]NativeEntry{{10, 100, 1}}, 1); e != nil {
		t.Fatal(e)
	}
	if _, e := NativeRequest([]NativeEntry{{1, 100, 1}}, 1); e == nil {
		t.Fatal("channel 1 accepted")
	}
}
