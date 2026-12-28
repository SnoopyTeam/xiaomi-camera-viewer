package main

import (
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"net"
	"os"
	"strings"
	"sync"
	"time"

	"github.com/spec8472/xiaomi-viewer/bridge/internal/cloud"
	"github.com/spec8472/xiaomi-viewer/bridge/internal/lan"
	"github.com/spec8472/xiaomi-viewer/bridge/internal/miss/cs2"
	"github.com/spec8472/xiaomi-viewer/bridge/internal/recordings"
	"github.com/spec8472/xiaomi-viewer/bridge/internal/stream"
)

// Version is reported by xmb_version and stamped into the app's about box. It is
// set at link time from the project version by scripts/build-bridge.ps1, so it is
// a var rather than a const; the fallback only shows up in a bare `go build`.
var Version = "0.0.0-dev"

var (
	registry          = cloud.NewRegistry()
	dualStreams       = stream.NewSharedPool()
	remoteDualStreams = stream.NewSharedPool()

	// The login conversation spans several calls, but the region is only known
	// at the start, so it is parked here until the account can be completed.
	pendingMu     sync.Mutex
	pendingRegion string
)

// --- Response helpers -------------------------------------------------------

func okResponse(fields map[string]any) []byte {
	if fields == nil {
		fields = map[string]any{}
	}
	fields["ok"] = true
	b, err := json.Marshal(fields)
	if err != nil {
		return errResponse(err)
	}
	return b
}

func errResponse(err error) []byte {
	b, marshalErr := json.Marshal(map[string]any{"ok": false, "error": err.Error()})
	if marshalErr != nil {
		// Last resort: hand back something the caller can still parse.
		return []byte(`{"ok":false,"error":"bridge: failed to encode error"}`)
	}
	return b
}

func errString(format string, args ...any) []byte {
	return errResponse(fmt.Errorf(format, args...))
}

// permanentError marks a failure that retrying cannot fix, so the caller can
// stop reconnecting and leave the reason on screen.
func permanentError(format string, args ...any) []byte {
	b, err := json.Marshal(map[string]any{
		"ok":        false,
		"error":     fmt.Sprintf(format, args...),
		"permanent": true,
	})
	if err != nil {
		return errString(format, args...)
	}
	return b
}

// --- Control plane ----------------------------------------------------------

// handleCall dispatches one control-plane request. It never returns an error;
// failures are encoded into the JSON response so the C side has one code path.
func handleCall(method string, request []byte) []byte {
	if len(request) == 0 {
		request = []byte("{}")
	}

	switch method {
	case "login.begin":
		return handleLoginBegin(request)
	case "login.captcha":
		return handleLoginCaptcha(request)
	case "login.verify":
		return handleLoginVerify(request)
	case "login.token":
		return handleLoginToken(request)
	case "account.forget":
		return handleAccountForget(request)
	case "device.list":
		return handleDeviceList(request)
	case "device.transportFacts":
		var req struct {
			User string `json:"user_id"`
			Did  string `json:"did"`
		}
		if json.Unmarshal(request, &req) != nil || req.Did == "" || req.User == "" {
			return errString("invalid diagnostics request")
		}
		acc, err := registry.Get(req.User)
		if err != nil {
			return okResponse(map[string]any{"available": false})
		}
		facts, ok := acc.LastTransport(req.Did)
		return okResponse(map[string]any{"available": ok, "facts": facts})
	case "device.diagnostics":
		return handleDeviceDiagnostics(request)
	case "miot.get":
		return handleMiotGet(request)
	case "miot.set":
		return handleMiotSet(request)
	case "miot.action":
		return handleMiotAction(request)
	case "cloud.raw":
		return handleCloudRaw(request)
	default:
		return errString("bridge: unknown method %q", method)
	}
}

func handleLoginBegin(request []byte) []byte {
	var req struct {
		Username string `json:"username"`
		Password string `json:"password"`
		Region   string `json:"region"`
	}
	if err := json.Unmarshal(request, &req); err != nil {
		return errResponse(err)
	}
	if req.Username == "" || req.Password == "" {
		return errString("bridge: username and password are required")
	}

	pendingMu.Lock()
	pendingRegion = req.Region
	pendingMu.Unlock()

	return loginResult(registry.BeginLogin(req.Username, req.Password))
}

func handleLoginCaptcha(request []byte) []byte {
	var req struct {
		Code string `json:"code"`
	}
	if err := json.Unmarshal(request, &req); err != nil {
		return errResponse(err)
	}
	return loginResult(registry.SubmitCaptcha(req.Code))
}

func handleLoginVerify(request []byte) []byte {
	var req struct {
		Ticket string `json:"ticket"`
	}
	if err := json.Unmarshal(request, &req); err != nil {
		return errResponse(err)
	}
	return loginResult(registry.SubmitVerify(req.Ticket))
}

// loginResult maps the three possible outcomes of a login step onto one shape.
// A challenge is not a failure, so captcha and verification are reported as
// successful calls with a status the caller acts on.
func loginResult(err error) []byte {
	var challenge *cloud.LoginError
	if errors.As(err, &challenge) {
		switch {
		case len(challenge.Captcha) > 0:
			return okResponse(map[string]any{
				"status":      "captcha",
				"captcha_png": base64.StdEncoding.EncodeToString(challenge.Captcha),
			})
		default:
			return okResponse(map[string]any{
				"status":       "verify",
				"verify_phone": challenge.VerifyPhone,
				"verify_email": challenge.VerifyEmail,
			})
		}
	}

	if err != nil {
		return errResponse(err)
	}

	pendingMu.Lock()
	region := pendingRegion
	pendingMu.Unlock()

	acc, err := registry.CompletePending(region)
	if err != nil {
		return errResponse(err)
	}

	return okResponse(map[string]any{
		"status": "success",
		"account": map[string]any{
			"user_id": acc.UserID,
			"token":   acc.Token,
			"region":  acc.Region,
		},
	})
}

func handleLoginToken(request []byte) []byte {
	var req struct {
		UserID string `json:"user_id"`
		Region string `json:"region"`
		Token  string `json:"token"`
	}
	if err := json.Unmarshal(request, &req); err != nil {
		return errResponse(err)
	}
	if req.UserID == "" || req.Token == "" {
		return errString("bridge: user_id and token are required")
	}

	acc, err := registry.Restore(req.UserID, req.Region, req.Token)
	if err != nil {
		return errResponse(err)
	}

	return okResponse(map[string]any{
		"status": "success",
		"account": map[string]any{
			"user_id": acc.UserID,
			"token":   acc.Token,
			"region":  acc.Region,
		},
	})
}

func handleAccountForget(request []byte) []byte {
	var req struct {
		UserID string `json:"user_id"`
	}
	if err := json.Unmarshal(request, &req); err != nil {
		return errResponse(err)
	}
	registry.Forget(req.UserID)
	return okResponse(nil)
}

func handleDeviceList(request []byte) []byte {
	var req struct {
		UserID string `json:"user_id"`
	}
	if err := json.Unmarshal(request, &req); err != nil {
		return errResponse(err)
	}

	acc, err := registry.Get(req.UserID)
	if err != nil {
		return errResponse(err)
	}

	devices, err := acc.Devices()
	if err != nil {
		return errResponse(err)
	}

	list := make([]map[string]any, 0, len(devices))
	for _, d := range devices {
		list = append(list, map[string]any{
			"did":   d.Did,
			"name":  d.Name,
			"model": d.Model,
			"ip":    d.IP,
			"mac":   d.MAC,
		})
	}

	return okResponse(map[string]any{"devices": list})
}

func handleDeviceDiagnostics(request []byte) []byte {
	var req struct {
		UserID string `json:"user_id"`
		Did    string `json:"did"`
	}
	if err := json.Unmarshal(request, &req); err != nil {
		return errResponse(err)
	}
	if req.Did == "" {
		return errString("bridge: did is required")
	}
	acc, err := registry.Get(req.UserID)
	if err != nil {
		return errResponse(err)
	}
	session, err := acc.MissVendor(req.Did)
	if err != nil {
		return errResponse(err)
	}
	return transportDiagnostics(session)
}

func transportDiagnostics(session *cloud.MissSession) []byte {
	return okResponse(map[string]any{
		"vendor":             session.Vendor,
		"implemented":        session.Vendor == "cs2",
		"key_exchange_ready": session.DevicePublic != "" && session.Sign != "",
		"peer_id_available":  session.UID != "",
	})
}

// --- MIoT -------------------------------------------------------------------

type miotRequest struct {
	UserID string `json:"user_id"`
	Did    string `json:"did"`
	Props  []struct {
		Siid  int `json:"siid"`
		Piid  int `json:"piid"`
		Value any `json:"value"`
	} `json:"props"`
	Siid int   `json:"siid"`
	Aiid int   `json:"aiid"`
	In   []any `json:"in"`
}

func (r *miotRequest) props() []cloud.MiotProp {
	out := make([]cloud.MiotProp, len(r.Props))
	for i, p := range r.Props {
		out[i] = cloud.MiotProp{Siid: p.Siid, Piid: p.Piid, Value: p.Value}
	}
	return out
}

func parseMiot(request []byte) (*cloud.Account, *miotRequest, error) {
	var req miotRequest
	if err := json.Unmarshal(request, &req); err != nil {
		return nil, nil, err
	}
	if req.Did == "" {
		return nil, nil, errors.New("bridge: did is required")
	}
	acc, err := registry.Get(req.UserID)
	if err != nil {
		return nil, nil, err
	}
	return acc, &req, nil
}

// handleCloudRaw signs an arbitrary IoT API call. The escape hatch for the
// cloud, matching miss.raw for the camera: most of Xiaomi's endpoints are
// undocumented, and the only way to learn what one answers is to call it.
func handleCloudRaw(request []byte) []byte {
	var req struct {
		UserID string `json:"user_id"`
		Path   string `json:"path"`
		Params string `json:"params"`
	}
	if err := json.Unmarshal(request, &req); err != nil {
		return errResponse(err)
	}
	if req.Path == "" {
		return errString("bridge: path is required")
	}

	acc, err := registry.Get(req.UserID)
	if err != nil {
		return errResponse(err)
	}

	res, err := acc.Raw(req.Path, req.Params)
	if err != nil {
		return errResponse(err)
	}
	return okResponse(map[string]any{"result": json.RawMessage(res)})
}

func handleMiotGet(request []byte) []byte {
	acc, req, err := parseMiot(request)
	if err != nil {
		return errResponse(err)
	}
	res, err := acc.MiotGet(req.Did, req.props())
	if err != nil {
		return errResponse(err)
	}
	return okResponse(map[string]any{"result": json.RawMessage(res)})
}

func handleMiotSet(request []byte) []byte {
	acc, req, err := parseMiot(request)
	if err != nil {
		return errResponse(err)
	}
	res, err := acc.MiotSet(req.Did, req.props())
	if err != nil {
		return errResponse(err)
	}
	return okResponse(map[string]any{"result": json.RawMessage(res)})
}

func handleMiotAction(request []byte) []byte {
	acc, req, err := parseMiot(request)
	if err != nil {
		return errResponse(err)
	}
	res, err := acc.MiotAction(req.Did, req.Siid, req.Aiid, req.In)
	if err != nil {
		return errResponse(err)
	}
	return okResponse(map[string]any{"result": json.RawMessage(res)})
}

// --- Media plane ------------------------------------------------------------

type openRequest struct {
	PreferRelay   bool   `json:"prefer_relay"`
	Connection    string `json:"connection"`
	RemoteQuality string `json:"remote_quality"`
	RemoteAudio   bool   `json:"remote_audio"`
	RelayTest     bool   `json:"relay_test"`
	NativeSD      bool   `json:"native_sd"`
	RemoteSD      bool   `json:"remote_sd"`
	UserID        string `json:"user_id"`
	Did           string `json:"did"`
	Model         string `json:"model"`
	IP            string `json:"ip"`
	Channel       string `json:"channel"`
	Quality       string `json:"quality"`
	Transport     string `json:"transport"`
	Audio         bool   `json:"audio"`
}

// A remote PTZ request may address only the motorised primary lens of a
// camera authenticated for the grid. A manual relay test never gets this capability.
func remotePtzModel(model, channel string) bool {
	if channel != "" && channel != "0" {
		return false
	}
	switch model {
	case "chuangmi.camera.021a04", "chuangmi.camera.072ae2", "isa.camera.hlc8a":
		return true
	}
	return false
}

func remoteTalkModel(model, channel string, audio bool) bool {
	if !audio || (channel != "" && channel != "0") {
		return false
	}
	switch model {
	case "chuangmi.camera.021a04", "chuangmi.camera.072ae2", "chuangmi.camera.075ae1", "isa.camera.hlc8a":
		return true
	}
	return false
}

// Counts distinct starts for a secondary catalogue without exposing recording dates.
func lens2IndexCounts(primary, secondary []recordings.Clip) map[string]any {
	starts := make(map[int64]bool, len(primary))
	for _, clip := range primary {
		starts[clip.Start] = true
	}
	distinct := 0
	for _, clip := range secondary {
		if !starts[clip.Start] {
			distinct++
		}
	}
	return map[string]any{"primary": len(primary), "secondary": len(secondary), "distinct": distinct}
}

// Only offer starts not present in the primary index. The displayed view
// still needs physical validation; identical starts cannot disambiguate a reply.
func distinctSecondaryClips(primary, secondary []recordings.Clip) ([]recordings.Clip, map[int64]bool) {
	shared := make(map[int64]bool, len(primary))
	for _, c := range primary {
		shared[c.Start] = true
	}
	starts := make(map[int64]bool, len(secondary))
	clips := make([]recordings.Clip, 0, len(secondary))
	for _, c := range secondary {
		if c.Start > 0 && c.Duration > 0 && !shared[c.Start] && !starts[c.Start] {
			starts[c.Start] = true
			clips = append(clips, c)
		}
	}
	return clips, starts
}

func remoteGridCommandAllowed(s *stream.Session, method string) bool {
	if s.RemoteSD {
		// Explicit read-only catalogue/file session. No live controls,
		// playback commands, raw requests, events, or changes to the card.
		return method == "stats" || method == "recordings.list" || method == "recordings.file" ||
			(s.RemoteSDLensProbe && (method == "recordings.lens2Info" ||
				method == "recordings.peer.list" || method == "recordings.peer.file"))
	}
	switch method {
	case "stats":
		return true
	case "ptz.step":
		return s.RemotePTZ
	case "talk.start", "talk.frame", "talk.stop":
		return s.RemoteTalk
	}
	return false
}

// Grid mode is deliberately separate from the LAN transport selector.
func relayGridOptions(r openRequest) (channel, quality string, ok bool) {
	if r.NativeSD || r.RemoteSD || (r.Connection != "online" && r.Connection != "auto") {
		return
	}
	r.Audio = false
	r.RemoteAudio = false // grid opt-in is handled by openRelayGrid, not the silent test
	r.Quality = r.RemoteQuality
	return relayTestOptions(r)
}

// Only the C300 Dual is admitted for experimental remote storage channel 10.
// Keep the verified R42 media channel and select storage independently.
func relaySDOptions(r openRequest) (channel, quality string, ok bool) {
	if !r.RemoteSD || r.Connection != "online" || r.NativeSD || r.RelayTest ||
		r.PreferRelay || r.Audio || r.RemoteAudio ||
		(r.Channel != "" && r.Channel != "0" && !(r.Model == "chuangmi.camera.072ae2" && r.Channel == "1")) {
		return
	}
	r.RemoteSD = false
	r.Quality = "sd"
	return relayTestOptions(r)
}

// Called only after relaySDOptions and the account/model lookup succeed.
func relaySDStorageChannel(r openRequest) uint32 {
	if r.RemoteSD && r.Model == "chuangmi.camera.072ae2" && r.Channel == "1" {
		return 10
	}
	return 0
}

func openRelayGrid(acc *cloud.Account, req openRequest) (*stream.Session, []byte) {
	fail := func(code string) (*stream.Session, []byte) { return nil, errString("%s", code) }
	channel, quality, ok := relayGridOptions(req)
	if req.RemoteSD {
		channel, quality, ok = relaySDOptions(req)
	}
	if !ok {
		return nil, permanentError("CS2-00: unsupported camera or remote mode")
	}
	// Always use the model and peer material returned for this account.
	d, e := lookupCamera(acc, req.Did)
	if e != nil || d.Model != req.Model {
		return fail("CS2-00: camera not available in account")
	}
	sess, e := acc.MissVendor(d.Did)
	if e != nil || sess.Vendor != "cs2" || sess.DevicePublic == "" || sess.Sign == "" {
		return fail("CS2-01: remote negotiation failed")
	}
	cfg := stream.Config{Remote: true, PeerID: sess.UID, Init: sess.Init, Model: d.Model,
		Channel: channel, Quality: quality, Audio: req.RemoteAudio, DevicePublic: sess.DevicePublic,
		ClientPrivate: sess.ClientPrivate, ClientPublic: sess.ClientPublic, Sign: sess.Sign}
	// Dual cameras share a single remote physical session, as on LAN, but
	// never attach to an existing LAN session. The first lens may be either one.
	dual := isDualLensModel(d.Model) && !req.RemoteSD
	var s *stream.Session
	if dual {
		key := strings.Join([]string{req.UserID, d.Did, d.Model, "relay"}, "\x00")
		s, e = remoteDualStreams.Open(key, cfg)
	} else {
		s, e = stream.Open(cfg)
	}
	if e != nil {
		var stage cs2.RelayError
		if errors.As(e, &stage) {
			return fail(string(stage))
		}
		var greeting *cs2.GreetingFailure
		if errors.As(e, &greeting) {
			return fail("CS2-04: no relay greeting")
		}
		return fail("CS2-09: remote session or lens unavailable")
	}
	// No 75-second deadline: the grid worker owns and closes this session.
	s.Protocol = "cs2-relay"
	s.RemoteSD = req.RemoteSD
	s.RemoteSDStorage = relaySDStorageChannel(req)
	s.RemoteSDLensProbe = req.RemoteSD && d.Model == "chuangmi.camera.072ae2" && s.RemoteSDStorage == 0
	s.RemotePTZ = !req.RemoteSD && remotePtzModel(d.Model, channel)
	s.RemoteTalk = !req.RemoteSD && remoteTalkModel(d.Model, channel, req.RemoteAudio)
	if req.Connection == "auto" {
		// A periodic LAN search checks the account's hardware address, not just
		// a possibly identical private IP on some other network. No media or
		// authentication session is opened by the probe.
		if len(lan.NormalizeMAC(d.MAC)) == 12 {
			mac := d.MAC
			s.StartLANProbe(func() bool {
				_, err := lan.Find(nil, mac, 2*time.Second)
				return err == nil
			}, 60*time.Second, 5*time.Second, 12*time.Second)
		}
	}
	return s, okResponse(map[string]any{"protocol": "cs2-relay", "vendor": "cs2", "shared": dual, "remote_sd": req.RemoteSD, "storage_channel": s.RemoteSDStorage, "media_channel": channel})
}

// Single, manual, silent session. The caller cannot supply a host, UID or routing data.
func relayTestOptions(r openRequest) (channel, quality string, ok bool) {
	dual := r.Model == "chuangmi.camera.072ae2" || r.Model == "chuangmi.camera.075ae1"
	if !dual && r.Model != "chuangmi.camera.021a04" && r.Model != "isa.camera.hlc8a" {
		return
	}
	if r.NativeSD || r.RemoteSD || r.Audio || r.RemoteAudio {
		return
	}
	channel = r.Channel
	if channel == "" {
		channel = "0"
	}
	if channel != "0" && !(dual && channel == "1") {
		return
	}
	quality = r.Quality
	if quality == "" {
		quality = "sd"
	}
	if quality != "hd" && quality != "sd" {
		return
	}
	return channel, quality, true
}

func openRelayTest(acc *cloud.Account, req openRequest) (*stream.Session, []byte) {
	fail := func(code string) (*stream.Session, []byte) { return nil, errString("%s", code) }
	channel, quality, ok := relayTestOptions(req)
	if !ok {
		return fail("CS2-00")
	}
	d, e := lookupCamera(acc, req.Did)
	if e != nil || d.Model != req.Model {
		return fail("CS2-00")
	}
	sess, e := acc.MissVendor(d.Did)
	if e != nil || sess.Vendor != "cs2" || sess.DevicePublic == "" || sess.Sign == "" {
		return fail("CS2-01")
	}
	s, e := stream.Open(stream.Config{Remote: true, PeerID: sess.UID, Init: sess.Init, Model: d.Model, Channel: channel,
		Quality: quality, DevicePublic: sess.DevicePublic, ClientPrivate: sess.ClientPrivate,
		ClientPublic: sess.ClientPublic, Sign: sess.Sign})
	if e != nil {
		var greeting *cs2.GreetingFailure
		if errors.As(e, &greeting) {
			result, _ := json.Marshal(map[string]any{"ok": false, "error": "CS2-04", "greeting": greeting.Stats})
			return nil, result
		}
		var stage cs2.RelayError
		if errors.As(e, &stage) {
			return fail(string(stage))
		}
		return fail("CS2-09")
	}
	time.AfterFunc(75*time.Second, s.Close)
	return s, okResponse(map[string]any{"protocol": "cs2-relay", "vendor": "cs2"})
}

// openStream resolves the cloud key material and brings up a media session.
func openStream(request []byte) (*stream.Session, []byte) {
	var req openRequest
	if err := json.Unmarshal(request, &req); err != nil {
		return nil, errResponse(err)
	}
	if req.Did == "" {
		return nil, errString("bridge: did is required")
	}

	acc, err := registry.Get(req.UserID)
	if err != nil {
		return nil, errResponse(err)
	}

	if req.RemoteSD {
		// Explicit relay-only request: no local fallback or shared grid handle.
		return openRelayGrid(acc, req)
	}
	if req.RelayTest {
		return openRelayTest(acc, req)
	}
	// Native SD remains strictly local, even when the tile is online.
	if req.NativeSD {
		req.Connection = ""
	}
	switch req.Connection {
	case "", "local":
	case "online":
		return openRelayGrid(acc, req)
	case "auto":
		if _, _, ok := relayGridOptions(req); !ok {
			return nil, permanentError("CS2-00: unsupported camera or remote mode")
		}
		if req.PreferRelay {
			return openRelayGrid(acc, req)
		}
	default:
		return nil, permanentError("bridge: invalid connection mode")
	}
	// Battery-powered doorbells sleep and must be woken over the cloud before
	// they will answer a peer-to-peer handshake.
	if strings.Contains(req.Model, ".cateye.") {
		_ = acc.WakeUp(req.Did)
	}

	// Check the transport before connecting or searching for a CS2 reply.
	sess, err := acc.MissVendor(req.Did)
	if err != nil {
		return nil, errResponse(err)
	}
	if sess.Vendor != "cs2" {
		return nil, permanentError(
			"camera negotiated the %q transport, which this build does not implement",
			sess.Vendor)
	}

	dev, err := lookupCamera(acc, req.Did)
	if err != nil {
		return nil, errResponse(err)
	}

	cfg := stream.Config{
		NativeSD:      req.NativeSD,
		Transport:     req.Transport,
		Model:         req.Model,
		Channel:       req.Channel,
		Quality:       req.Quality,
		Audio:         req.Audio,
		DevicePublic:  sess.DevicePublic,
		ClientPublic:  sess.ClientPublic,
		ClientPrivate: sess.ClientPrivate,
		Sign:          sess.Sign,
	}

	dual := isDualLensModel(req.Model) && !req.NativeSD
	open := func(host string) (*stream.Session, error) {
		cfg.Host = host
		if dual {
			sharedKey := strings.Join(
				[]string{req.UserID, req.Did, host, req.Transport, req.Model}, "\x00")
			if s, found, attachErr := dualStreams.Attach(sharedKey, cfg); found {
				if attachErr != nil {
					return nil, fmt.Errorf("shared dual-lens stream: %w", attachErr)
				}
				return s, nil
			}
			return dualStreams.Open(sharedKey, cfg)
		}
		return stream.Open(cfg)
	}

	s, host, err := connectCamera(dev.IP, open, func() (string, error) {
		return locateOnLAN(dev)
	})
	if err != nil {
		// The local address may now belong to an unrelated device on a new
		// LAN, or a camera may negotiate but refuse StartMedia. Auto can try
		// the independently authenticated Xiaomi relay for this same account.
		if req.Connection == "auto" {
			return openRelayGrid(acc, req)
		}
		return nil, errString("bridge: vendor %s: %s", sess.Vendor, err)
	}

	if req.Connection == "auto" {
		s.SetReadTimeout(15 * time.Second)
	}
	return s, streamOpenResponse(s, sess.Vendor, host, dual)
}

func connectCamera(cloudIP string, open func(string) (*stream.Session, error),
	discover func() (string, error)) (*stream.Session, string, error) {
	var directErr error
	if hasAddress(cloudIP) {
		s, err := open(cloudIP)
		if err == nil {
			return s, cloudIP, nil
		}
		var dialErr *cs2.DialError
		if !errors.As(err, &dialErr) {
			return nil, cloudIP, err
		}
		directErr = err
		log.Printf("bridge: direct connection to %s failed: %v; rediscovering on LAN", cloudIP, err)
	}

	host, err := discover()
	if err != nil {
		if directErr != nil {
			err = fmt.Errorf("direct connection to %s failed: %w; rediscovery failed: %w",
				cloudIP, directErr, err)
		}
		return nil, "", err
	}

	s, err := open(host)
	if err != nil && directErr != nil {
		err = fmt.Errorf("direct connection to %s failed: %w; connection to rediscovered %s failed: %w",
			cloudIP, directErr, host, err)
	}
	return s, host, err
}

func streamOpenResponse(s *stream.Session, vendor, host string, shared bool) []byte {
	return okResponse(map[string]any{
		"protocol":    s.Protocol,
		"remote_addr": s.RemoteAddr,
		"vendor":      vendor,
		"host":        host,
		"shared":      shared,
	})
}

func isDualLensModel(model string) bool {
	model = strings.ToLower(model)
	// Provisional live support. Start with one stream and only request
	// videoquality2 when the owner adds the second tile.
	return model == "chuangmi.camera.072ae2" ||
		model == "chuangmi.camera.075ae1" ||
		strings.Contains(model, ".hlmax") ||
		strings.Contains(model, "500dh") ||
		strings.Contains(model, "cw500") ||
		strings.Contains(model, "cw501d") ||
		model == "mxiang.camera.c500os"
}

// lanSearchTimeout bounds the broadcast search. Cameras answer within a second,
// so this is mostly patience for a device that is booting.
const lanSearchTimeout = 8 * time.Second

func lookupCamera(acc *cloud.Account, did string) (*cloud.Device, error) {
	devices, err := acc.Devices()
	if err != nil {
		return nil, fmt.Errorf("bridge: looking up where the camera is: %w", err)
	}

	for _, d := range devices {
		if d.Did == did {
			return d, nil
		}
	}
	return nil, fmt.Errorf("bridge: the cloud no longer lists this camera")
}

// locateOnLAN is the fallback when the current cloud address is absent or fails.
// Its result is not cached: a DHCP lease can change between stream sessions.
func locateOnLAN(dev *cloud.Device) (string, error) {
	if dev.MAC == "" && !hasAddress(dev.IP) {
		return "", fmt.Errorf(
			"bridge: the cloud has neither an address nor a MAC for this camera")
	}

	ip, err := lan.Find(net.ParseIP(dev.IP), dev.MAC, lanSearchTimeout)
	if err != nil {
		cloudIP := "none"
		if hasAddress(dev.IP) {
			cloudIP = dev.IP
		}
		return "", fmt.Errorf(
			"bridge: could not find this camera on the local network "+
				"(cloud address %s, MAC %s): %w", cloudIP, dev.MAC, err)
	}

	return ip.String(), nil
}

// hasAddress reports whether the cloud gave a real address rather than the
// 0.0.0.0 it hands back for a camera it has not heard from.
func hasAddress(ip string) bool {
	return ip != "" && ip != "0.0.0.0"
}

// lensList is playback.start's lens field. The camera wants an array on the
// wire; this type also accepts a bare number so a caller that unwraps a
// one-element array (PowerShell's ConvertTo-Json) still names the right lens
// instead of failing the command.
type lensList []int

func (l *lensList) UnmarshalJSON(data []byte) error {
	if len(data) == 0 || string(data) == "null" {
		return nil
	}
	if data[0] == '[' {
		var inner []int
		if err := json.Unmarshal(data, &inner); err != nil {
			return err
		}
		*l = inner
		return nil
	}
	var n int
	if err := json.Unmarshal(data, &n); err != nil {
		return err
	}
	*l = []int{n}
	return nil
}

// handleStreamCommand runs an in-band command against a live session.
func handleStreamCommand(s *stream.Session, request []byte) []byte {
	var req struct {
		Method    string                   `json:"method"`
		Direction string                   `json:"direction"`
		Voice     []byte                   `json:"voice"`
		Body      string                   `json:"body"`
		Cmd       uint32                   `json:"cmd"`
		Channel   byte                     `json:"channel"`
		Encrypt   *bool                    `json:"encrypt"`
		Envelope  *bool                    `json:"envelope"`
		Start     int64                    `json:"start"`
		End       int64                    `json:"end"`
		Lenses    lensList                 `json:"lenses"`
		Entries   []recordings.NativeEntry `json:"entries"`
		// Per-firmware playback options; see recordings.PlaybackOptions.
		Offset           int64  `json:"offset"`
		AutoSwitchToLive *bool  `json:"autoswitchtolive"`
		ResumeLive       bool   `json:"resume_live"`
		Speed            int    `json:"speed"`
		Day              string `json:"day"`
		Raw              bool   `json:"raw"`
	}
	if err := json.Unmarshal(request, &req); err != nil {
		return errResponse(err)
	}

	if req.Method == "auto.lanReady" && !s.RemoteSD {
		// Reports only a fresh positive identity match from the background probe.
		enabled, checks, matches := s.LANProbeStats()
		return okResponse(map[string]any{"ready": s.LANReady(), "enabled": enabled, "checks": checks, "matches": matches})
	}
	if s.Protocol == "cs2-relay" && !remoteGridCommandAllowed(s, req.Method) {
		return errString("CS2: command unavailable for this remote session")
	}
	peerCommand := req.Method == "recordings.peer.list" || req.Method == "recordings.peer.file"
	if peerCommand && (s.Protocol != "cs2-relay" || !s.RemoteSD || !s.RemoteSDLensProbe || s.RemoteSDStorage != 0 || req.Channel != 10) {
		return errString("CS2 SD: peer command unavailable for this session or channel")
	}
	if s.RemoteSD && req.Method != "stats" {
		if !peerCommand && uint32(req.Channel) != s.RemoteSDStorage {
			return errString("CS2 SD: session storage channel mismatch")
		}
		// Save and playback can be requested on separate C++ threads.
		// RDT has one reply feed; serialize the entire transaction.
		s.RemoteSDMu.Lock()
		defer s.RemoteSDMu.Unlock()
	}
	switch req.Method {
	case "recordings.lens2Info":
		// Never allow this through any generic LAN session or unknown firmware.
		// Return counts only, not timestamps, and never fetch a secondary file.
		if !s.RemoteSD || !s.RemoteSDLensProbe || s.Protocol != "cs2-relay" {
			return errString("CS2: lens 2 catalogue diagnostic unavailable")
		}
		primary, err := s.Recordings(0)
		if err != nil {
			return errResponse(err)
		}
		secondary, err := s.Recordings(10)
		if err != nil {
			return errResponse(err)
		}
		return okResponse(lens2IndexCounts(primary, secondary))
		// What the camera holds on its SD card: every clip, oldest first. This is
	// the only way to learn a clip's start, and a start is the only thing
	// playback.start accepts.
	//
	// Slow by the standards of everything else here -- a full card's catalogue
	// is around 170 kB reassembled from a couple of hundred pieces, and takes
	// seconds -- so a caller on a UI thread will stall for as long as it takes.
	case "recordings.other":
		clips, err := s.OtherRecordings(uint32(req.Channel))
		if err != nil {
			return errResponse(err)
		}
		return okResponse(map[string]any{"clips": clips})
	case "recordings.list", "recordings.peer.list":
		if peerCommand || (s.RemoteSD && s.RemoteSDStorage == 10) {
			s.RemoteSDStarts = nil
			primary, err := s.Recordings(0)
			if err != nil {
				return errString("CS2 SD lens 2: primary index read failed: %v", err)
			}
			if len(primary) == 0 {
				return errString("CS2 SD lens 2: primary index unavailable for comparison")
			}
			secondary, err := s.Recordings(10)
			if err != nil {
				return errString("CS2 SD lens 2: secondary index read failed: %v", err)
			}
			clips, starts := distinctSecondaryClips(primary, secondary)
			s.RemoteSDStarts = starts
			if len(clips) == 0 {
				return errString("CS2 SD lens 2: no distinct clip starts")
			}
			return okResponse(map[string]any{"clips": clips})
		}
		clips, err := s.Recordings(uint32(req.Channel))
		if err != nil {
			return errResponse(err)
		}
		return okResponse(map[string]any{"clips": clips})

	// One day's event index: which kind of detection each event clip holds.
	// day is the camera's local date as YYYYMMDD.
	case "recordings.events":
		events, pages, err := s.Events(req.Day)
		if err != nil {
			return errResponse(err)
		}
		out := map[string]any{"events": events}
		if req.Raw {
			raw := make([]string, len(pages))
			for i, p := range pages {
				raw[i] = hex.EncodeToString(p)
			}
			out["pages"] = raw
		}
		return okResponse(out)

	// Histogram of one raw index. A CW500's second lens is not marked here:
	// only the event bit appears above the duration, and channels 1 and 2
	// answer empty.
	case "recordings.inspect":
		info, err := s.InspectIndex(uint32(req.Channel))
		if err != nil {
			return errResponse(err)
		}
		return okResponse(map[string]any{"index": info})

	// Downloads one recorded MP4 by timestamp. Channel 0 is the only index
	// the camera will look up; a 7 MB recording must not come back through
	// the JSON command buffer, so the file is written to a temp path the
	// caller deletes when it is done.
	case "recordings.file", "recordings.peer.file":
		if (peerCommand || (s.RemoteSD && s.RemoteSDStorage == 10)) && !s.RemoteSDStarts[req.Start] {
			return errString("CS2 SD lens 2: select a distinct indexed clip")
		}
		data, err := s.FetchRecording(req.Start, uint32(req.Channel))
		if err != nil {
			return errResponse(err)
		}
		if len(data) == 0 {
			return okResponse(map[string]any{"found": false})
		}
		file, err := os.CreateTemp("", "xiaomi-viewer-sd-*.mp4")
		if err != nil {
			return errResponse(err)
		}
		path := file.Name()
		if _, err := file.Write(data); err != nil {
			_ = file.Close()
			_ = os.Remove(path)
			return errResponse(err)
		}
		if err := file.Close(); err != nil {
			_ = os.Remove(path)
			return errResponse(err)
		}
		return okResponse(map[string]any{
			"found": true,
			"path":  path,
			"size":  len(data),
		})

	// Sends a recording instead of the live picture. The frames arrive on the
	// ordinary media path, so a caller already reading frames need do nothing
	// else; the camera stops sending live video as soon as it accepts.
	//
	// start must be a clip's exact start as recordings.list gave it. This is
	// not a seek: any other instant, including a round minute or one the clip
	// plainly covers, is answered "filenotfound" by a camera that holds the
	// footage.
	case "playback.start":
		opt := recordings.PlaybackOptions{Offset: req.Offset, Speed: req.Speed}
		if req.AutoSwitchToLive != nil && !*req.AutoSwitchToLive {
			opt.NoAutoSwitch = true
		}
		var status recordings.Status
		var err error
		if len(req.Entries) > 0 {
			status, err = s.PlayNative(req.Entries, req.Speed)
		} else {
			status, err = s.Play(req.Start, req.End, []int(req.Lenses), opt)
		}
		if err != nil {
			return errResponse(err)
		}
		return okResponse(map[string]any{
			"found":    status.Found(),
			"status":   status.Status,
			"start":    status.Start,
			"duration": status.Duration,
			"lens":     status.Lens,
		})

	case "playback.pause":
		if err := s.PausePlayback(); err != nil {
			return errResponse(err)
		}
		return okResponse(nil)

	case "playback.stop":
		if err := s.StopPlayback(req.ResumeLive); err != nil {
			return errResponse(err)
		}
		return okResponse(nil)
	// One step per call. The camera has no notion of a movement that continues
	// until stopped, so there is no matching ptz.stop.
	case "talk.start", "talk.stop", "talk.frame":
		if err := s.Speaker(req.Method, req.Cmd, req.Voice); err != nil {
			return errResponse(err)
		}
		if req.Method == "talk.stop" {
			return okResponse(map[string]any{"speaker_reply": s.SpeakerReplySummary()})
		}
		return okResponse(nil)
	case "ptz.step":
		if err := s.Step(req.Direction); err != nil {
			return errResponse(err)
		}
		return okResponse(nil)

	// A diagnostic: sends an arbitrary motor payload so a candidate shape can be
	// tried against real hardware without a rebuild. Payloads vary by model and
	// none of them are documented, so this stays available for the next model
	// that needs working out. See scripts/probe-ptz.ps1.
	case "ptz.raw":
		if err := s.Motor(req.Body); err != nil {
			return errResponse(err)
		}
		return okResponse(nil)

	// The same escape hatch one level lower: the command id is the probe's to
	// choose. Most of the protocol is undocumented, and the only way to learn
	// what a command wants is to send candidates to a camera and read what comes
	// back with the replies command. See scripts/probe-playback.ps1.
	case "miss.raw":
		if err := s.Raw(req.Cmd, req.Body); err != nil {
			return errResponse(err)
		}
		return okResponse(nil)

	// The same again, one level lower still: the transport channel is the
	// probe's to choose as well. Channel 0 carries commands and 2 carries media;
	// what the other two do is the open question behind SD card playback, and
	// nothing can answer it without sending on them. Encryption defaults to on,
	// as it is on the command channel. See scripts/probe-rdt.ps1.
	case "miss.channel":
		encrypt := req.Encrypt == nil || *req.Encrypt
		// The command channel's envelope is the default because that is what
		// this bridge speaks everywhere else, but the RDT channel does without
		// one, so a probe has to be able to say so.
		envelope := req.Envelope == nil || *req.Envelope
		if err := s.RawChannel(req.Channel, req.Cmd, req.Body, encrypt, envelope); err != nil {
			return errResponse(err)
		}
		return okResponse(nil)

	// Binary RDT, for payloads that cannot travel as a JSON string. A recording
	// timestamp has bytes above 0x7F; putting those in miss.channel UTF-8s them
	// and the camera reads a different time. Body is hex. See FileRequest.
	case "rdt.send":
		raw := strings.ReplaceAll(req.Body, " ", "")
		raw = strings.TrimPrefix(strings.ToLower(raw), "hex:")
		payload, err := hex.DecodeString(raw)
		if err != nil {
			return errResponse(err)
		}
		if err := s.SendRDT(req.Cmd, payload); err != nil {
			return errResponse(err)
		}
		return okResponse(nil)

	case "replies":
		return okResponse(map[string]any{
			"replies":   s.Replies(),
			"unhandled": s.Unhandled(),
			"tap":       s.Tap(),
		})

	// Header-only evidence also survives codecs the viewer cannot decode.
	case "media.headers":
		return okResponse(map[string]any{"headers": s.MediaHeaders()})

	case "stats":
		st := s.Stats()
		return okResponse(map[string]any{
			"frames":      st.Frames,
			"bytes":       st.Bytes,
			"dropped":     st.Dropped,
			"replies":     st.Replies,
			"last_reply":  st.LastReply,
			"audio_asked": st.AudioAsked,
			"error":       st.Error,
		})

	default:
		return errString("bridge: unknown stream command %q", req.Method)
	}
}
