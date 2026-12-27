# peak blasphemy

peak blasphemy is a personal iPhone 11 port project. This public repository holds source code, build workflow, and notes only.

Game data, IPA files, romfs files, keys, saves, and derived game inputs are never stored in this repository and are never uploaded to CI. Final builds are delivered privately.

## Goal

Make peak blasphemy feel like a simple phone game on iPhone 11: tap the icon, go straight into the game, use phone touch controls, open settings from a small in-game button, and let saves, settings, and shader/texture cache work automatically.

## Current state

Static inspection is complete. The proven iPhone 11 blocker is a Metal 4 requirement in the current build, so the next step is a legacy traditional-Metal source path. No iPhone 11 working claim is made until an on-device test with screenshot or video plus log proves it.

See `docs/PLAN.md`.
