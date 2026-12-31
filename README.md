# black-flag-iphone11

AC IV (Assassin's Creed The Rebel Collection, Black Flag program) iPhone 11
port project. This public repository holds source code, build workflow, and
notes only.

Game data, IPA files, romfs files, keys, saves, and derived game inputs are
never stored in this repository. Derived inputs live only in a private data
repository; final builds are delivered privately.

## Goal

The stock tool build requires Metal 4 and presents nothing on iPhone 11
(A13). This project rebuilds from source on the legacy traditional-Metal
renderer (no Metal 4), minimum iOS 16.1, Handheld default, 30 fps, upscale
off, compact texture storage, first-launch bit-by-bit disk bake of the
enumerated shader set with coverage logging, RAM accounting in a single
watcher log, and stock phone touch controls.

No iPhone 11 working claim is made until an on-device test with screenshot
or video plus log proves it. The pipeline pair census is not yet recorded,
so all-pipelines bake coverage is not claimed.
