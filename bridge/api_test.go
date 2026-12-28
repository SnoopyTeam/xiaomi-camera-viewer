package main

import (
	"crypto/rc4"
	"crypto/sha256"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"slices"
	"strings"
	"testing"

	"github.com/spec8472/xiaomi-viewer/bridge/internal/cloud"
	"github.com/spec8472/xiaomi-viewer/bridge/internal/miss/cs2"
	"github.com/spec8472/xiaomi-viewer/bridge/internal/recordings"
	"github.com/spec8472/xiaomi-viewer/bridge/internal/stream"
)

func decode(t *testing.T, payload []byte) map[string]any {
	t.Helper()
	var out map[string]any
	if err := json.Unmarshal(payload, &out); err != nil {
		t.Fatalf("response is not valid JSON: %v (%s)", err, payload)
	}
	return out
}

// Every response, success or failure, must carry an "ok" member: the C side
// has exactly one code path for reading results.
func TestHandleCallAlwaysReturnsEnvelope(t *testing.T) {
	methods := []string{
		"login.begin",
		"login.captcha",
		"login.verify",
		"login.token",
		"account.forget",
		"device.list",
		"device.diagnostics",
		"miot.get",
		"miot.set",
		"miot.action",
		"nonsense.method",
	}

	for _, method := range methods {
		t.Run(method, func(t *testing.T) {
			out := decode(t, handleCall(method, []byte("{}")))
			if _, present := out["ok"]; !present {
				t.Errorf("response for %s has no ok member: %v", method, out)
			}
		})
	}
}

func TestUnknownMethodIsRejected(t *testing.T) {
	out := decode(t, handleCall("does.not.exist", nil))

	if out["ok"] != false {
		t.Errorf("expected ok=false, got %v", out["ok"])
	}
	if out["error"] == nil || out["error"] == "" {
		t.Error("expected an explanatory error message")
	}
}

func TestMalformedRequestIsRejected(t *testing.T) {
	out := decode(t, handleCall("login.begin", []byte("{not json")))

	if out["ok"] != false {
		t.Errorf("expected ok=false for malformed JSON, got %v", out["ok"])
	}
}

// An empty request body is treated as an empty object rather than crashing,
// because the C caller may legitimately pass NULL for a no-argument method.
func TestEmptyRequestIsTreatedAsEmptyObject(t *testing.T) {
	out := decode(t, handleCall("account.forget", nil))

	if out["ok"] != true {
		t.Errorf("expected account.forget with no arguments to succeed, got %v", out)
	}
}

func TestIsDualLensModel(t *testing.T) {
	tests := []struct {
		model string
		want  bool
	}{
		{"isa.camera.500dh", true},
		{"isa.camera.cw501d", true},
		{"isa.camera.hlmax", true},
		{"mxiang.camera.c500os", true},
		{"chuangmi.camera.072ae2", true},
		{"chuangmi.camera.075ae1", true},
		{"chuangmi.camera.021a04", false},
		{"chuangmi.camera.072ae2x", false},
		{"vendor.camera.CW500", true},
		{"isa.camera.hlc8a", false},
		// CW700S uses two focal lengths for one hybrid-zoom view. Do not put it
		// through the CW500 independent-channel and packet-tag path without a
		// hardware capture proving that it exposes both feeds that way.
		{"isa.camera.700sa", false},
		{"chuangmi.camera.046c04", false},
	}

	for _, tt := range tests {
		if got := isDualLensModel(tt.model); got != tt.want {
			t.Errorf("isDualLensModel(%q) = %v, want %v", tt.model, got, tt.want)
		}
	}
}

func TestLensListAcceptsAScalarOrAnArray(t *testing.T) {
	var l lensList
	if err := json.Unmarshal([]byte(`1`), &l); err != nil {
		t.Fatalf("scalar: %v", err)
	}
	if len(l) != 1 || l[0] != 1 {
		t.Fatalf("scalar = %v, want [1]", l)
	}
	if err := json.Unmarshal([]byte(`[0,1]`), &l); err != nil {
		t.Fatalf("array: %v", err)
	}
	if len(l) != 2 || l[0] != 0 || l[1] != 1 {
		t.Fatalf("array = %v, want [0 1]", l)
	}
}

func TestLoginRequiresCredentials(t *testing.T) {
	out := decode(t, handleCall("login.begin", []byte(`{"username":"","password":""}`)))

	if out["ok"] != false {
		t.Error("expected empty credentials to be rejected before any network call")
	}
}

func TestCallsAgainstAnUnknownAccountFail(t *testing.T) {
	for _, method := range []string{"device.list", "device.diagnostics", "miot.get", "miot.set", "miot.action"} {
		t.Run(method, func(t *testing.T) {
			out := decode(t, handleCall(method, []byte(`{"user_id":"nobody","did":"1"}`)))
			if out["ok"] != false {
				t.Errorf("expected %s to fail for an account that is not signed in", method)
			}
		})
	}
}

func TestTransportDiagnosticsExcludeKeyMaterial(t *testing.T) {
	for _, vendor := range []string{"cs2", "tutk", "agora", "mtp", "99"} {
		t.Run(vendor, func(t *testing.T) {
			payload := transportDiagnostics(&cloud.MissSession{
				Vendor:        vendor,
				UID:           "sensitive-peer-id",
				DevicePublic:  "sensitive-device-key",
				ClientPublic:  "sensitive-client-key",
				ClientPrivate: "sensitive-private-key",
				Sign:          "sensitive-signature",
			})
			if strings.Contains(string(payload), "sensitive-") {
				t.Fatalf("diagnostics leaked credentials: %s", payload)
			}
			out := decode(t, payload)
			if out["vendor"] != vendor || out["implemented"] != (vendor == "cs2") ||
				out["key_exchange_ready"] != true || out["peer_id_available"] != true {
				t.Fatalf("diagnostics lost negotiation evidence: %s", payload)
			}
		})
	}
}

func TestStreamOpenRequiresDidAndAddress(t *testing.T) {
	session, response := openStream([]byte(`{"user_id":"nobody"}`))

	if session != nil {
		t.Error("expected no session for an incomplete request")
	}
	out := decode(t, response)
	if out["ok"] != false {
		t.Errorf("expected ok=false, got %v", out)
	}
}

func TestStreamOpenDoesNotTrustSavedIP(t *testing.T) {
	tests := []struct {
		name        string
		savedIP     string
		cloudFails  bool
		doorbell    bool
		unsupported bool
		wantError   string
	}{
		{name: "stale", savedIP: "203.0.113.7",
			wantError: "bridge: the cloud no longer lists this camera"},
		{name: "missing", wantError: "bridge: the cloud no longer lists this camera"},
		{name: "unspecified", savedIP: "0.0.0.0",
			wantError: "bridge: the cloud no longer lists this camera"},
		{name: "lookup failure", savedIP: "203.0.113.7", cloudFails: true,
			wantError: "bridge: looking up where the camera is: 503 Service Unavailable"},
		{name: "doorbell", savedIP: "203.0.113.7", doorbell: true,
			wantError: "bridge: the cloud no longer lists this camera"},
		{name: "unsupported transport", savedIP: "203.0.113.7", unsupported: true,
			wantError: `camera negotiated the "tutk" transport, which this build does not implement`},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			deviceLookups := 0
			woke := false
			originalTransport := http.DefaultTransport
			t.Cleanup(func() {
				http.DefaultTransport = originalTransport
				registry.Forget("test-user")
			})
			http.DefaultTransport = testRoundTripper(func(req *http.Request) (*http.Response, error) {
				status := http.StatusOK
				header := http.Header{}
				body := ""
				switch req.URL.Path {
				case "/pass/serviceLogin":
					body = `&&&START&&&{"ssecurity":"dGVzdA==","passToken":"test-token","location":"https://session.invalid/"}`
				case "/":
					header["Set-Cookie"] = []string{
						"userId=test-user; Path=/",
						"serviceToken=test-session; Path=/",
					}
				case "/app/v2/home/device_list_page":
					deviceLookups++
					if tt.doorbell && !woke {
						t.Error("searched for a sleeping doorbell before waking it")
					}
					if tt.cloudFails {
						status = http.StatusServiceUnavailable
					} else {
						body = `{"code":0,"result":{"list":[]}}`
					}
				case "/app/v2/user/get_device_cnt":
					body = `{"code":0,"result":{"share":{"share_family":[]}}}`
				case "/app/home/rpc/camera":
					woke = true
					body = `{"code":0,"result":{}}`
				case "/app/v2/device/miss_get_vendor":
					vendor := 4
					if tt.unsupported {
						vendor = 1
					}
					body = fmt.Sprintf(`{"code":0,"result":{"vendor":{"vendor":%d,"vendor_params":{"p2p_id":"sensitive-peer","relay_server":"sensitive-server"}}}}`, vendor)
				default:
					t.Errorf("unexpected request: %s", req.URL)
					status = http.StatusInternalServerError
				}
				if req.Method == http.MethodPost && status == http.StatusOK {
					if err := req.ParseForm(); err != nil {
						t.Fatal(err)
					}
					nonce, err := base64.StdEncoding.DecodeString(req.Form.Get("_nonce"))
					if err != nil {
						t.Fatal(err)
					}
					key := sha256.Sum256(append([]byte("test"), nonce...))
					cipher, err := rc4.NewCipher(key[:])
					if err != nil {
						t.Fatal(err)
					}
					discard := make([]byte, 1024)
					cipher.XORKeyStream(discard, discard)
					encrypted := make([]byte, len(body))
					cipher.XORKeyStream(encrypted, []byte(body))
					body = base64.StdEncoding.EncodeToString(encrypted)
				}
				return &http.Response{
					StatusCode: status,
					Status:     fmt.Sprintf("%d %s", status, http.StatusText(status)),
					Header:     header,
					Body:       io.NopCloser(strings.NewReader(body)),
					Request:    req,
				}, nil
			})

			if _, err := registry.Restore("test-user", "", "test-token"); err != nil {
				t.Fatal(err)
			}
			model := "isa.camera.500dh"
			if tt.doorbell {
				model = "xiaomi.cateye.test"
			}
			session, response := openStream([]byte(fmt.Sprintf(
				`{"user_id":"test-user","did":"camera","ip":%q,"model":%q}`, tt.savedIP, model)))
			if session != nil {
				session.Close()
				t.Fatal("opened a stream without finding the camera")
			}
			out := decode(t, response)
			if out["ok"] != false || out["error"] != tt.wantError {
				t.Errorf("response = %v, want discovery error %q", out, tt.wantError)
			}
			rawFacts := handleCall("device.transportFacts", []byte(`{"user_id":"test-user","did":"camera"}`))
			cached := decode(t, rawFacts)
			summary, ok := cached["facts"].(map[string]any)
			if !ok || cached["available"] != true || summary["peer"] != true || summary["relay"] != true || strings.Contains(string(rawFacts), "sensitive-") {
				t.Fatal("missing or unsafe diagnostics after failed open")
			}
			wantLookups := 1
			if tt.unsupported {
				wantLookups = 0
				if out["permanent"] != true {
					t.Error("unsupported transport was not reported as permanent")
				}
			}
			if deviceLookups != wantLookups {
				t.Errorf("device lookups = %d, want %d", deviceLookups, wantLookups)
			}
		})
	}
}

type testRoundTripper func(*http.Request) (*http.Response, error)

func (f testRoundTripper) RoundTrip(req *http.Request) (*http.Response, error) {
	return f(req)
}

func TestConnectCameraTriesCurrentAddressBeforeRediscovery(t *testing.T) {
	dialErr := fmt.Errorf("opening stream: %w", &cs2.DialError{Err: errors.New("transport timed out")})
	authErr := errors.New("miss: auth rejected")
	discoveryErr := errors.New("lan: camera not found")
	retryErr := &cs2.DialError{Err: errors.New("rediscovered address timed out")}

	tests := []struct {
		name            string
		cloudIP         string
		openErrors      []error
		discoveryError  error
		wantHosts       []string
		wantDiscoveries int
		wantErrors      []error
	}{
		{name: "direct success", cloudIP: "192.0.2.1",
			wantHosts: []string{"192.0.2.1"}},
		{name: "stale cloud address", cloudIP: "192.0.2.1", openErrors: []error{dialErr},
			wantHosts: []string{"192.0.2.1", "192.0.2.2"}, wantDiscoveries: 1},
		{name: "missing address",
			wantHosts: []string{"192.0.2.2"}, wantDiscoveries: 1},
		{name: "unspecified address", cloudIP: "0.0.0.0",
			wantHosts: []string{"192.0.2.2"}, wantDiscoveries: 1},
		{name: "authentication failure", cloudIP: "192.0.2.1", openErrors: []error{authErr},
			wantHosts: []string{"192.0.2.1"}, wantErrors: []error{authErr}},
		{name: "rediscovery failure", cloudIP: "192.0.2.1", openErrors: []error{dialErr},
			discoveryError: discoveryErr, wantHosts: []string{"192.0.2.1"},
			wantDiscoveries: 1, wantErrors: []error{dialErr, discoveryErr}},
		{name: "retry failure", cloudIP: "192.0.2.1", openErrors: []error{dialErr, retryErr},
			wantHosts:       []string{"192.0.2.1", "192.0.2.2"},
			wantDiscoveries: 1, wantErrors: []error{dialErr, retryErr}},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			var hosts []string
			discoveries := 0
			session := &stream.Session{}
			got, host, err := connectCamera(tt.cloudIP, func(host string) (*stream.Session, error) {
				hosts = append(hosts, host)
				attempt := len(hosts) - 1
				if attempt < len(tt.openErrors) && tt.openErrors[attempt] != nil {
					return nil, tt.openErrors[attempt]
				}
				return session, nil
			}, func() (string, error) {
				discoveries++
				return "192.0.2.2", tt.discoveryError
			})
			if !slices.Equal(hosts, tt.wantHosts) {
				t.Errorf("connection targets = %v, want %v", hosts, tt.wantHosts)
			}
			if discoveries != tt.wantDiscoveries {
				t.Errorf("discoveries = %d, want %d", discoveries, tt.wantDiscoveries)
			}
			if len(tt.wantErrors) == 0 {
				if err != nil || got != session || host != tt.wantHosts[len(tt.wantHosts)-1] {
					t.Errorf("connection = (%p, %q, %v), want the session at %q",
						got, host, err, tt.wantHosts[len(tt.wantHosts)-1])
				}
			} else {
				if got != nil {
					t.Error("returned a session after a failed connection")
				}
				for _, want := range tt.wantErrors {
					if !errors.Is(err, want) {
						t.Errorf("error = %v, want it to retain %v", err, want)
					}
				}
			}
		})
	}
}

func TestErrorResponseIsAlwaysParseable(t *testing.T) {
	out := decode(t, errString("failure with %q and %d", "quotes\"inside", 42))

	if out["ok"] != false {
		t.Error("expected ok=false")
	}
	if out["error"] == nil {
		t.Error("expected an error member")
	}
}

func TestRelayTestOptions(t *testing.T) {
	for _, model := range []string{"chuangmi.camera.021a04", "chuangmi.camera.072ae2", "chuangmi.camera.075ae1", "isa.camera.hlc8a"} {
		ch, q, ok := relayTestOptions(openRequest{Model: model})
		if !ok || ch != "0" || q != "sd" {
			t.Fatal(model)
		}
		_, _, ok = relayTestOptions(openRequest{Model: model, Channel: "1", Quality: "hd"})
		if ok != (model == "chuangmi.camera.072ae2" || model == "chuangmi.camera.075ae1") {
			t.Fatal(model)
		}
	}
	for _, r := range []openRequest{{Model: "unknown"}, {Model: "chuangmi.camera.021a04", Audio: true}, {Model: "chuangmi.camera.021a04", NativeSD: true}, {Model: "chuangmi.camera.072ae2", Channel: "both"}, {Model: "chuangmi.camera.021a04", Quality: "3"}} {
		if _, _, ok := relayTestOptions(r); ok {
			t.Fatal("unexpected options")
		}
	}
}

func TestRelayGridOptions(t *testing.T) {
	for _, mode := range []string{"online", "auto"} {
		for _, model := range []string{"chuangmi.camera.021a04", "chuangmi.camera.072ae2", "chuangmi.camera.075ae1", "isa.camera.hlc8a"} {
			req := openRequest{Connection: mode, Model: model, Audio: true, Quality: "5"}
			ch, q, ok := relayGridOptions(req)
			if !ok || ch != "0" || q != "sd" {
				t.Fatalf("default online profile for %s / %s: %q, %q, %v", mode, model, ch, q, ok)
			}
			req.RemoteAudio = true
			req.RemoteQuality = "hd"
			_, q, ok = relayGridOptions(req)
			if !ok || q != "hd" {
				t.Fatal("experimental HD must be explicitly selected")
			}
			req.Channel = "1"
			_, _, ok = relayGridOptions(req)
			if ok != (model == "chuangmi.camera.072ae2" || model == "chuangmi.camera.075ae1") {
				t.Fatal("invalid lens acceptance", model)
			}
		}
	}
	for _, req := range []openRequest{
		{Connection: "local", Model: "chuangmi.camera.021a04"},
		{Connection: "online", Model: "unknown"},
		{Connection: "online", Model: "chuangmi.camera.021a04", NativeSD: true},
		{Connection: "online", Model: "chuangmi.camera.072ae2", Channel: "10"},
		{Connection: "online", Model: "chuangmi.camera.021a04", RemoteQuality: "5"},
	} {
		if _, _, ok := relayGridOptions(req); ok {
			t.Fatal("invalid online options accepted")
		}
	}
}

func TestRemoteAudioOptIn(t *testing.T) {
	var req openRequest
	if err := json.Unmarshal([]byte(`{"connection":"online","model":"chuangmi.camera.021a04","audio":true}`), &req); err != nil {
		t.Fatal(err)
	}
	if req.RemoteAudio {
		t.Fatal("LAN audio must not enable remote audio")
	}
	if _, _, ok := relayGridOptions(req); !ok {
		t.Fatal("silent remote grid must remain available")
	}
	if err := json.Unmarshal([]byte(`{"remote_audio":true}`), &req); err != nil || !req.RemoteAudio {
		t.Fatal("explicit remote audio setting was not parsed")
	}
	req.Audio = false
	if _, _, ok := relayTestOptions(req); ok {
		t.Fatal("manual relay test must stay silent")
	}
	if _, _, ok := relayGridOptions(req); !ok {
		t.Fatal("grid must allow opt-in on a supported camera")
	}
	req.Model = "unknown"
	if _, _, ok := relayGridOptions(req); ok {
		t.Fatal("audio must not expand the supported camera set")
	}
}

func TestRemotePTZScope(t *testing.T) {
	for _, model := range []string{"chuangmi.camera.021a04", "chuangmi.camera.072ae2", "isa.camera.hlc8a"} {
		if !remotePtzModel(model, "0") || !remotePtzModel(model, "") || remotePtzModel(model, "1") {
			t.Fatal("incorrect remote motor scope", model)
		}
	}
	for _, model := range []string{"chuangmi.camera.075ae1", "unknown"} {
		if remotePtzModel(model, "0") {
			t.Fatal("fixed or unsupported model admitted", model)
		}
	}
	for _, enabled := range []bool{false, true} {
		s := &stream.Session{Protocol: "cs2-relay", RemotePTZ: enabled}
		if !remoteGridCommandAllowed(s, "stats") || remoteGridCommandAllowed(s, "ptz.step") != enabled {
			t.Fatal("incorrect remote command capability")
		}
		for _, command := range []string{"ptz.raw", "command.raw", "recordings.list", "playback.start", "talk.start", "talk.frame", "talk.stop"} {
			if remoteGridCommandAllowed(s, command) {
				t.Fatal("unexpected remote command", command)
			}
		}
		if !enabled {
			res := handleStreamCommand(s, []byte(`{"method":"ptz.step","direction":"left"}`))
			var out map[string]any
			if json.Unmarshal(res, &out) != nil || out["ok"] != false {
				t.Fatal("non-grid or fixed lens must reject a motor step")
			}
		}
	}
}

func TestRemoteTalkScope(t *testing.T) {
	for _, model := range []string{"chuangmi.camera.021a04", "chuangmi.camera.072ae2", "chuangmi.camera.075ae1", "isa.camera.hlc8a"} {
		if !remoteTalkModel(model, "0", true) || remoteTalkModel(model, "1", true) ||
			remoteTalkModel(model, "0", false) || remoteTalkModel(model, "10", true) {
			t.Fatal("incorrect remote talk scope", model)
		}
	}
	if remoteTalkModel("unknown", "0", true) {
		t.Fatal("unsupported model")
	}
	for _, enabled := range []bool{false, true} {
		s := &stream.Session{Protocol: "cs2-relay", RemoteTalk: enabled}
		for _, name := range []string{"talk.start", "talk.frame", "talk.stop"} {
			if remoteGridCommandAllowed(s, name) != enabled {
				t.Fatal("talk scope", name)
			}
		}
		for _, name := range []string{"ptz.raw", "command.raw", "recordings.list", "playback.start", "recordings.file"} {
			if remoteGridCommandAllowed(s, name) {
				t.Fatal("unexpected permission", name)
			}
		}
	}
}

func TestRelaySDOptions(t *testing.T) {
	for _, model := range []string{"chuangmi.camera.021a04", "chuangmi.camera.072ae2", "chuangmi.camera.075ae1", "isa.camera.hlc8a"} {
		req := openRequest{Model: model, RemoteSD: true, Connection: "online", Channel: "0", RemoteQuality: "hd"}
		ch, q, ok := relaySDOptions(req)
		if !ok || ch != "0" || q != "sd" || relaySDStorageChannel(req) != 0 {
			t.Fatalf("unexpected SD negotiation: %s %s %v", ch, q, ok)
		}
		for _, change := range []func(*openRequest){
			func(r *openRequest) { r.Connection = "local" },
			func(r *openRequest) { r.Connection = "auto" },
			func(r *openRequest) { r.Channel = "2" },
			func(r *openRequest) { r.NativeSD = true },
			func(r *openRequest) { r.RelayTest = true },
			func(r *openRequest) { r.PreferRelay = true },
			func(r *openRequest) { r.Audio = true },
			func(r *openRequest) { r.RemoteAudio = true },
			func(r *openRequest) { r.RemoteSD = false },
			func(r *openRequest) { r.Model = "unknown" },
		} {
			other := req
			change(&other)
			if _, _, ok := relaySDOptions(other); ok {
				t.Fatalf("accepted invalid SD route: %+v", other)
			}
		}
		if _, _, ok := relayGridOptions(req); ok {
			t.Fatal("storage session must not be live grid")
		}
	}
}

func TestRemoteSecondarySD(t *testing.T) {
	for _, model := range []string{"chuangmi.camera.021a04", "chuangmi.camera.072ae2", "chuangmi.camera.075ae1", "isa.camera.hlc8a"} {
		req := openRequest{Model: model, RemoteSD: true, Connection: "online", Channel: "1"}
		ch, q, ok := relaySDOptions(req)
		if ok != (model == "chuangmi.camera.072ae2") || (ok && (ch != "1" || q != "sd" || relaySDStorageChannel(req) != 10)) {
			t.Fatalf("unexpected secondary SD negotiation %s %s %s %v", model, ch, q, ok)
		}
	}
	// Normal live requests must not be remapped to the primary media channel.
	live := openRequest{Model: "chuangmi.camera.072ae2", Connection: "online", Channel: "1", RemoteQuality: "sd"}
	if ch, _, ok := relayGridOptions(live); !ok || ch != "1" || relaySDStorageChannel(live) != 0 {
		t.Fatalf("live secondary route changed: %s %v", ch, ok)
	}
	clips, starts := distinctSecondaryClips([]recordings.Clip{{Start: 100, Duration: 60}}, []recordings.Clip{{Start: 100, Duration: 60}, {Start: 200, Duration: 60}, {Start: 200, Duration: 60}, {Start: 300, Duration: 0}})
	if len(clips) != 1 || clips[0].Start != 200 || !starts[200] || starts[100] || starts[300] {
		t.Fatalf("unexpected distinct clips %v %v", clips, starts)
	}
	s := &stream.Session{Protocol: "cs2-relay", RemoteSD: true, RemoteSDStorage: 10, RemoteSDStarts: starts}
	for _, req := range []string{
		`{"method":"recordings.list","channel":0}`,
		`{"method":"recordings.file","channel":1,"start":200}`,
		`{"method":"recordings.file","channel":10,"start":100}`,
		`{"method":"recordings.lens2Info"}`,
	} {
		ans := string(handleStreamCommand(s, []byte(req)))
		if !strings.Contains(ans, "mismatch") && !strings.Contains(ans, "distinct indexed") && !strings.Contains(ans, "unavailable") {
			t.Fatalf("unscoped request: %s", ans)
		}
	}
}

func TestRemotePeerScope(t *testing.T) {
	for _, s := range []*stream.Session{
		{Protocol: "cs2-lan", RemoteSDLensProbe: true},
		{Protocol: "cs2-relay", RemoteSD: true},
		{Protocol: "cs2-relay", RemoteSD: true, RemoteSDStorage: 10},
		{Protocol: "cs2-relay"},
	} {
		for _, req := range []string{
			`{"method":"recordings.peer.list","channel":10}`,
			`{"method":"recordings.peer.file","channel":10,"start":500}`,
		} {
			if ans := string(handleStreamCommand(s, []byte(req))); !strings.Contains(ans, "unavailable") {
				t.Fatalf("unscoped peer: %s", ans)
			}
		}
	}
	s := &stream.Session{Protocol: "cs2-relay", RemoteSD: true, RemoteSDLensProbe: true, RemoteSDStarts: map[int64]bool{200: true}}
	if !remoteGridCommandAllowed(s, "recordings.peer.list") || !remoteGridCommandAllowed(s, "recordings.peer.file") {
		t.Fatal("verified C300 primary peer denied")
	}
	for _, req := range []string{
		`{"method":"recordings.peer.list","channel":0}`,
		`{"method":"recordings.peer.file","channel":1,"start":200}`,
		`{"method":"recordings.peer.file","channel":10,"start":100}`,
		`{"method":"recordings.file","channel":10,"start":200}`,
	} {
		ans := string(handleStreamCommand(s, []byte(req)))
		if !strings.Contains(ans, "mismatch") && !strings.Contains(ans, "unavailable") && !strings.Contains(ans, "distinct indexed") {
			t.Fatalf("unscoped peer: %s", ans)
		}
	}
}

func TestRemoteSDCommands(t *testing.T) {
	s := &stream.Session{Protocol: "cs2-relay", RemoteSD: true}
	for _, method := range []string{"stats", "recordings.list", "recordings.file"} {
		if !remoteGridCommandAllowed(s, method) {
			t.Fatalf("denied %s", method)
		}
	}
	for _, method := range []string{"auto.lanReady", "recordings.other", "recordings.events", "recordings.inspect", "playback.start", "playback.stop", "ptz", "talk.start", "raw", "format", "delete"} {
		if remoteGridCommandAllowed(s, method) {
			t.Fatalf("allowed %s", method)
		}
		request, _ := json.Marshal(map[string]any{"method": method})
		if !strings.Contains(string(handleStreamCommand(s, request)), "command unavailable") {
			t.Fatalf("request not rejected: %s", method)
		}
	}
	for _, method := range []string{"recordings.list", "recordings.file"} {
		request, _ := json.Marshal(map[string]any{"method": method, "channel": 10})
		if !strings.Contains(string(handleStreamCommand(s, request)), "session storage channel mismatch") {
			t.Fatalf("secondary request not rejected: %s", method)
		}
	}
}

func TestLens2IndexDiagnosticScope(t *testing.T) {
	for _, s := range []*stream.Session{
		{Protocol: "cs2-relay", RemoteSD: true},
		{Protocol: "cs2-relay"},
		{Protocol: "cs2-relay", RemoteSDLensProbe: true},
		{Protocol: "cs2-lan"},
	} {
		ans := handleStreamCommand(s, []byte(`{"method":"recordings.lens2Info"}`))
		if !strings.Contains(string(ans), "unavailable") {
			t.Fatalf("unscoped diagnostic: %s", ans)
		}
	}
	s := &stream.Session{Protocol: "cs2-relay", RemoteSD: true, RemoteSDLensProbe: true}
	if !remoteGridCommandAllowed(s, "recordings.lens2Info") {
		t.Fatal("C300 diagnostic not allowed")
	}
	for _, method := range []string{"recordings.list", "recordings.file", "recordings.lens2Info"} {
		req, _ := json.Marshal(map[string]any{"method": method, "channel": 10})
		if !strings.Contains(string(handleStreamCommand(s, req)), "session storage channel mismatch") {
			t.Fatalf("secondary file or raw index allowed: %s", method)
		}
	}
	got := lens2IndexCounts([]recordings.Clip{{Start: 100}, {Start: 200}}, []recordings.Clip{{Start: 100}, {Start: 300}, {Start: 400}})
	if got["primary"] != 2 || got["secondary"] != 3 || got["distinct"] != 2 {
		t.Fatalf("wrong counts: %v", got)
	}
}
