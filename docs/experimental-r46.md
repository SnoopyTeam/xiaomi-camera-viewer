# Experimental integrated branch (R46)

This is a downstream development snapshot, not an official upstream release.
It is intended for review and testing. It contains the dual-model settings and
quality mapping, live viewing for both lenses, opt-in authenticated CS2 remote
transport, local/remote selection, audio, PTZ, recording, and experimental
microSD playback/paired export. It also includes Spanish UI, window restoration,
tray integration, saved views, and viewer resource measurements.

R46 displays process CPU, resident RAM and the busiest GPU engine attributable
to the process. It samples once per second off the render thread; unsupported
GPU counters show unavailable. The video processor avoids redundant state
updates and mip generation at native display size. Stream resolution and
recording formats are unchanged. No quantitative CPU/GPU saving is claimed
without a controlled measurement.

Windows x64 compilation and offline CPU/RAM, mip-level and synthetic paired
playback/export tests passed. GPU utilization counters were not available in
the build/test environment. Live device validation is still required for R46;
experimental remote access and microSD behavior can vary by model and firmware.

The source is shared for interoperability with cameras owned by the signed-in
account. This branch contains no camera list, account credentials, device IDs,
private connection parameters, recordings, diagnostic log, or personal image.
The tests use synthetic fixtures; the manual media tests require synthetic
H.264/H.265 files or a generated MP4, not personal recordings. This cumulative
branch is intentionally not an upstream pull request; individual focused PRs
should be based on the relevant upstream branch and reviewed separately.

See the original project README, LICENSE and third-party notices for build
instructions and attribution. In particular, see the upstream discussion
https://github.com/lubos-hnanicek/xiaomi-camera-viewer/issues/20 and PR #25.
