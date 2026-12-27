# peak blasphemy plan

## Rules

- Rename everywhere user-facing to peak blasphemy first. Internal identity that data, save, or title checking depends on stays unchanged unless proof shows it is safe to change.
- Do not break things to fix things. Undo a fix that crashes or fixes nothing, then find another way.
- Never guess. Prove cause from logs, photos, video, or code first.
- Guard every confirmed working system. No working, fix, or FPS claim until an iPhone 11 test with screenshot or video plus log proves it.
- Game data is private. It never goes in this public repository, public CI artifacts, releases, or shared links.

## Work order

1. Legacy traditional-Metal path for iPhone 11 A13, because the current build requires Metal 4 and presents nothing without it.
2. Rename to peak blasphemy plus cheap capped logs only, with no gameplay or graphics behaviour change.
3. Phone touch controls learned from the first game's iPhone version: floating left stick, right sword, jump, dash, shield, heal, prayer, and special cluster, top map and inventory, drag-to-edit buttons, multi-touch preserved, menu confirm and back correct.
4. First-launch shader and texture pre-build: progress screen only when needed, small resumable batches, disk cache, release from RAM, stream on demand, fallback toggle, separate success and failure logging.
5. Remove the usual first screen. Launch straight into the game, with the same settings behind a small in-game settings button in simple English.
6. Simple phone-game finish: automatic saves, settings, and cache, clean background and resume, fullscreen, no emulator words, file picking, or technical jargon in normal use.

## Inspection facts

- Current build: version 1.0.8, minimum iOS 26, arm64, increased-memory entitlement present.
- Shaders: 4,415 shader files, 6,408 metallibs, 2,177 shader pairs, pipeline prebuild machinery present.
- Textures: BC textures are CPU-decoded to ASTC, so hardware BC is not required. Full texture enumeration is not proven yet.
- Launcher settings are already English. No Chinese user-interface strings were found.

## Audit update 2026-12-27

The legacy source route was audited read-only. A profile for this exact game version already exists in that source tree, with the opening route tested on Mac and iPhone validation still open. Proven guest controls are move, jump, attack, heal, and interact; remaining touch buttons need guest-action proof before binding. Opening-room resident memory on Mac was about 2.3-2.4 GB, so iPhone 11 memory is a real unproven risk.

Next step needs Hamza's exact confirmation to work in the cloned legacy source, adapt it here source-only, create a private data repo for derived inputs, and dispatch one CI build. No game data will be shared.
