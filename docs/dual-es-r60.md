# Xiaomi Viewer Dual ES - R60 (0.7.43)

- Independent GitHub update channel: `SnoopyTeam/xiaomi-camera-viewer`.
- Manual check from Help > Check for updates. Only stable `dual-es-vX.Y.Z` releases are considered, in numerical version order.
- Small application-only update: viewer, updater, PowerShell helper, channel marker, dependency hashes and license notices.
- Existing runtime DLLs and font must match the release's dependency manifest; they are not redistributed in this update.
- Download verified against GitHub's SHA-256 asset digest, package allowlist, executable versions and architecture. The existing transactional updater handles backup/rollback and restart.
- No account data, camera configuration, credentials or recordings are distributed or changed.
- Compatible with R60 onward, or R59 with the one-time trusted local helper replacement. Full installer prepared separately for local deployment; not offered as a public release asset.
- Update requires the viewer to close briefly. Finish any important live recordings first.