# Dual ES R17 · Review notes for issue #20

[Issue #20](https://github.com/lubos-hnanicek/xiaomi-camera-viewer/issues/20) · [Revision history](../CHANGELOG.md) · [Base commit](https://github.com/lubos-hnanicek/xiaomi-camera-viewer/commit/ad16059c442c408ce102f8f8301995ae3b82e01a)

This branch uses smanlin’s [PR #25](https://github.com/lubos-hnanicek/xiaomi-camera-viewer/pull/25), which builds on [#21](https://github.com/lubos-hnanicek/xiaomi-camera-viewer/pull/21) and [#22](https://github.com/lubos-hnanicek/xiaomi-camera-viewer/pull/22). Compare against the base commit to isolate the Dual ES changes.

## Hardware observations

| Device | Observed on Windows | Scope |
| --- | --- | --- |
| Mi 360° Home Security Camera 2K Pro · `chuangmi.camera.021a04` | Live view and earlier testing reported in #20 | 2K Pro support comes from #25. |
| C300 Dual · `chuangmi.camera.072ae2` | Two live tiles at 2304 × 1296 each and SD index with event clips | Lens 1 PTZ is experimental. Lens 2 is fixed. Retest dual SD playback on other firmware. |
| CW100 Dual · `chuangmi.camera.075ae1` | Both lenses at 2304 × 1296, simultaneous SD playback and live panorama in focus and grid views | Fixed lenses. Alignment depends on the scene. |
| CW400 | Live view remained available during SD playback on another device | Used as a regression check. |

Six live feeds represent four devices in this setup. Firmware and stream conditions may change the result. No personal recordings or device credentials are needed to review this branch.

## Reproduction and review

1. **Settings and image quality.** Open Camera settings for each dual model. Check the available properties, especially the night vision enum, against the device. Add lens 2 and select High on both. Inspect the decoded dimensions in the tile footer. The shared MISS session requests the second stream when selected. The tested devices returned 848 × 480 on profile 2 and 2304 × 1296 on profile 3. Check explicit numeric overrides separately.
2. **Blank panel.** Maximize the viewer on a second monitor positioned left of the primary. Minimize and restore, then repeat after sleep or a monitor change. Verify the video fills the restored client area without manual resizing. The fix retries D3D11 target creation and checks the window position again after 450 ms. Ctrl+Shift+F5 remains available for diagnosis.
3. **SD loading.** Switch between devices, including an empty index. Check that the previous list disappears. Open a clip with Both lenses selected and seek across a clip boundary. The primary should start independently. The second index uses channel 10 with fallback to 1. Its lookup has a five-second timeout per channel. Video transfers can take longer. The player matches clip start times plus normalized presentation timestamps within 350 ms and clears stale frames during gaps. Confirm unrelated cameras stay live and check recording safeguards.
4. **Panorama.** Enable Panorama on CW100 Dual. Adjust overlap, vertical offset and feathering. Reopen to check persistence in `cw100-view.ini`. Check focus, Auto layout, zoom and single-lens fallback. Composition affects display only.
5. **Windows integration.** With the options off, confirm normal close behavior. Enable sign-in launch and tray mode, then check restore on a second launch and Exit from the tray. Disable sign-in launch and verify removal of the per-user Run entry `XiaomiViewerDualES`. Preferences use `viewer-tray.ini`. Automated tray checks use simulated shell and registry calls. A real Windows sign-out and sign-in cycle remains to be verified.

## Test evidence and limits

Earlier local checks covered 324 panorama geometries, 1,820 mosaic layouts and 126,000 texture viewport cases. Synthetic dual playback produced 60 matched samples in the aligned case, 52 with an eight-sample delay and 40 with a twenty-sample gap. These checks exercise timing and geometry independently of network behavior.

The six-image render benchmark averaged about 1.415 ms per pass in both versions over 24 passes each. Sampled pixels matched. The changes target frame reuse, idle wakeups and unused surfaces. A system-wide CPU, GPU or RAM reduction remains unquantified. The overlay reports graphics memory and UI frame rate. GPU utilization requires separate measurement.

For upstream review, the model profiles and quality mapping can be reviewed first, followed by window restoration, dual SD playback, panorama and optional desktop features. Two-way talk and a general-purpose saved layout editor remain outside R17.

## Local validation of the source tree

Go tests passed across all packages with tests. On Windows x64, 13 of 15 CTest checks passed, including all five newly registered tests. A short temporary path was used for the diagnostics archive. The PowerShell updater test reported a fixture version mismatch, also reproduced on the unchanged #25 checkout. The native updater test could not resolve api.github.com from the test environment. Both updater tests remain enabled.
