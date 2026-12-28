package stream

import "time"

// SetReadTimeout is called before the session handle is published to the
// consumer. Ordinary LAN and SD sessions keep their original blocking reader.
func (s *Session) SetReadTimeout(timeout time.Duration) {
	s.readTimeout = timeout
}

// StartLANProbe controls only the Auto relay path. The probe must be bounded;
// it must not open another media session or send camera control commands.
// Require two fresh positive checks and expire the result so a delayed switch
// (for example during recording) cannot rely on stale network presence.
func (s *Session) StartLANProbe(probe func() bool, interval, confirmation, validFor time.Duration) {
	if probe == nil || interval <= 0 || confirmation <= 0 || validFor <= 0 {
		return
	}
	if !s.lanProbeEnabled.CompareAndSwap(false, true) {
		return
	}
	check := func() bool {
		found := probe()
		if found {
			s.lanProbeMatches.Add(1)
		}
		s.lanProbeChecks.Add(1)
		return found
	}
	go func() {
		defer s.lanReadyUntil.Store(0)
		wait := func(d time.Duration) bool {
			timer := time.NewTimer(d)
			defer timer.Stop()
			select {
			case <-s.done:
				return false
			case <-timer.C:
				return true
			}
		}
		for wait(interval) {
			if !check() {
				continue
			}
			if !wait(confirmation) {
				return
			}
			if !check() {
				continue
			}
			select {
			case <-s.done:
				return
			default:
				s.lanReadyUntil.Store(time.Now().Add(validFor).UnixNano())
			}
		}
	}()
}

func (s *Session) LANReady() bool {
	select {
	case <-s.done:
		return false
	default:
		return s.lanReadyUntil.Load() > time.Now().UnixNano()
	}
}

func (s *Session) LANProbeStats() (enabled bool, checks, matches uint64) {
	return s.lanProbeEnabled.Load(), s.lanProbeChecks.Load(), s.lanProbeMatches.Load()
}
