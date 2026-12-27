# peak blasphemy

peak blasphemy is a personal iPhone 11 port project. This public repository holds source code, build workflow, and notes only.

Game data, IPA files, romfs files, keys, saves, and derived game inputs are never stored in this repository and are never uploaded to CI. Final builds are delivered privately.

## Goal

Make peak blasphemy feel like a simple phone game on iPhone 11: tap the icon, go straight into the game, use phone touch controls, open settings from a small in-game button, and let saves, settings, and shader/texture cache work automatically.

## Current state

Legacy traditional-Metal source path (no Metal 4), iOS 16.1, handheld default, BC textures transcoded to ASTC 4x4, every shader/pipeline built once on first launch and saved to a resumable disk cache, phone touch controls, cheap capped logs. Acceptance target: RAM peak under 1.5 GB on iPhone 11. No iPhone 11 working claim is made until an on-device test with screenshot or video plus log proves it.

See `docs/PLAN.md`.
