#!/usr/bin/env bash
# peak blasphemy weak-Mac build, shared by Codemagic and Bitrise.
# Source only here. Derived inputs are fetched with DATA_REPO_TOKEN from the
# private data repo, the IPA is uploaded only to that private repo, and the
# only artifacts a CI service may publish are the two log files in $LOG_DIR.
set -euo pipefail

GAME="${GAME:-010040801A4C8000}"
CLASSIC="${CLASSIC:-b5ac83de5c3c01ab30b3e0dbac8eaf32fe2f9b14}"
WORK="${WORK:-${TMPDIR:-/tmp}/peak-blasphemy-ci}"
LOG_DIR="${LOG_DIR:-$WORK/logs}"
mkdir -p "$WORK" "$LOG_DIR" "$WORK/out" "$WORK/inputs"
: "${DATA_REPO_TOKEN:?DATA_REPO_TOKEN secret is required (private data repo releases only)}"
export GH_TOKEN="$DATA_REPO_TOKEN"

sw_vers || true
sysctl -n machdep.cpu.brand_string || true
sysctl -n hw.ncpu hw.memsize || true
df -h / | tail -1 || true
ls /Applications | grep -i xcode || true
XC=$(ls -d /Applications/Xcode_27*.app /Applications/Xcode_26*.app /Applications/Xcode.app 2>/dev/null | grep -viE 'release_candidate|beta' | sort -V | tail -1)
echo "selected Xcode: $XC"
test -n "$XC"
export DEVELOPER_DIR="$XC/Contents/Developer"
xcodebuild -version
xcrun --sdk iphoneos --show-sdk-version
python3 --version
for tool in gh xcodegen zstd; do
  command -v "$tool" >/dev/null || brew install "$tool"
done
python3 -m pip install --break-system-packages fonttools || python3 -m pip install fonttools

# Private inputs only; never print or publish them.
gh release download inputs-v1 --repo Hithereniro/peak-blasphemy-data \
  --pattern inputs.tar.gz --dir "$WORK" --clobber
tar -xzf "$WORK/inputs.tar.gz" -C "$WORK/inputs"
test ! -e "$WORK/inputs/romfs.img"
test -z "$(find "$WORK/inputs" -name romfs.img -print -quit)"
rm -f "$WORK/inputs.tar.gz"

# Classic legacy engine export at the pinned commit.
git remote get-url classic >/dev/null 2>&1 || \
  git remote add classic https://github.com/widmonstertony/nxnative.git
git fetch --depth 1 classic "$CLASSIC"
ENGINE=$(python3 -c "import sys; sys.path.insert(0,'scripts'); from build_tonton_ios import classic_engine; from pathlib import Path; print(classic_engine(Path('$WORK/engines')))" | tail -n 1)
echo "engine: $ENGINE"
grep DMSH_CHAIN "$ENGINE/dm/gfx/nvn/dmsh_chain.h"

GD="$ENGINE/dm/games/$GAME"
mkdir -p "$GD"
cp "$WORK/inputs/split/shader_map.tsv" "$WORK/inputs/split/shader_facts.tsv" \
   "$WORK/inputs/split/shader_pairs.tsv" "$WORK/inputs/split/pso_pairs.tsv" \
   "$WORK/inputs/split/geo_pairs.tsv" "$GD/"
cp "dm/games/$GAME/game.tsv" "$GD/game.tsv"
wc -l "$GD/shader_map.tsv" "$GD/shader_pairs.tsv"
# Texture manifest (private inputs texture/texture_manifest.tsv): hard
# gate, census printed, packed as dm/texture_manifest.tsv by the overlay.
test -f "$WORK/inputs/texture/texture_manifest.tsv" || { echo 'texture manifest missing in private inputs: gate fails'; exit 1; }
cp "$WORK/inputs/texture/texture_manifest.tsv" "$GD/texture_manifest.tsv"
test -f "$WORK/inputs/texture/bundle_manifest.tsv" || { echo 'bundle manifest missing: coverage gate fails'; exit 1; }
cp "$WORK/inputs/texture/bundle_manifest.tsv" "$GD/bundle_manifest.tsv"
wc -l "$GD/texture_manifest.tsv" "$GD/bundle_manifest.tsv"
shasum -a 256 "$GD/texture_manifest.tsv" "$GD/bundle_manifest.tsv"
echo '[peak-coverage] census bundles=1408 files=1428 scene=718 audio_fmod_bank=79 video=20 textures=4211 shaders=4409 pairs=2177x2depthx2color=8708 compute=56 warm_seed=229 meshes=254'

# Weak Mac: J=2 shader parallelism.
mkdir -p "$WORK/work/build/ios"
(cd "$ENGINE" && DM_GAME="$GAME" IOSOUT="$WORK/work/build/ios/dmsh_b" \
  DMSH_TARGETS=ios J=2 \
  python3 dm/gfx/tools/dmsh_build.py "$WORK/inputs/shader-pkg" "$WORK/work/mac") \
  > "$LOG_DIR/dmsh.log" 2>&1 || { tail -60 "$LOG_DIR/dmsh.log"; exit 1; }
tail -20 "$LOG_DIR/dmsh.log"
ls "$WORK/work/build/ios/dmsh_b"
ls "$WORK/work/build/ios/dmsh_b"/b-* | wc -l

printf 'DM_PRESENT_HZ=60\nDM_OPMODE=0\nDM_LAUNCHER=0\nDM_PEAK_TOUCH=1\nDM_PEAK_LOG=1\nDM_BAKE=1\nDM_TEXCACHE=1\nDM_TEXCACHE_CAP_MB=384\nDM_SHOW_FPS=1\n' >> "$WORK/inputs/env.txt"
(cd "$ENGINE/dm/ios" && GAME="$GAME" W="$WORK/work" \
  PATCHED="$WORK/inputs/patched" \
  ROMFS="$WORK/inputs/shader-romfs" \
  MSL_IOS="$WORK/work/build/ios/dmsh_b" \
  AOC= DM_IOS_RENDERER=legacy DM_IOS_DEPLOYMENT_TARGET=16.1 DM_LEGACY_TARGET=m2 \
  DM_COPY_ROMFS=NO DM_DISPLAY_NAME="peak blasphemy" DM_APP_VERSION=1.0.8 \
  DM_LEGACY_MSL_CACHE="$WORK/work/mac" \
  DM_ICON="$WORK/inputs/icon.png" DM_ENV_FILE="$WORK/inputs/env.txt" \
  DM_ROMFS_ID_FILE="$WORK/inputs/romfs.id" \
  DM_SHOW_FPS=1 \
  bash tools/build_ipa.sh "$WORK/out/peak-blasphemy.ipa") \
  > "$LOG_DIR/build_ipa.log" 2>&1 || { tail -80 "$LOG_DIR/build_ipa.log"; exit 1; }
tail -30 "$LOG_DIR/build_ipa.log"
ls -la "$WORK/out"

python3 - "$WORK/out/peak-blasphemy.ipa" <<'PYEOF'
import sys, zipfile, plistlib
z = zipfile.ZipFile(sys.argv[1]); names = z.namelist()
libs = [n for n in names if n.endswith('.metallib')]
print('metallibs', len(libs)); assert len(libs) > 1000, len(libs)
assert not any(n.endswith('romfs.img') for n in names)
mans = [n for n in names if n.endswith('/dm/texture_manifest.tsv')]
print('texture_manifest', mans); assert mans, 'dm/texture_manifest.tsv missing: gate fails'
assert z.read(mans[0]).count(b'\n') == 4212
bmans = [n for n in names if n.endswith('/dm/bundle_manifest.tsv')]
print('bundle_manifest', bmans); assert bmans, 'dm/bundle_manifest.tsv missing: coverage gate fails'
assert z.read(bmans[0]).count(b'\n') == 1429
ids = [n for n in names if n.endswith('/romfs.id')]
print('romfs.id', ids); assert ids, 'romfs.id missing'
print(z.read(ids[0]).decode())
pl = [n for n in names if n.count('/') == 2 and n.endswith('/Info.plist')][0]
info = plistlib.loads(z.read(pl))
print('display', info.get('CFBundleDisplayName'), 'minOS', info.get('MinimumOSVersion'))
assert info.get('MinimumOSVersion') == '16.1'
exe = [n for n in names if n.endswith('/DmIOS')][0]
data = z.read(exe)
for s in (b'[bake] whole-set enumeration', b'DM_BAKE', b'dm_bake_checkpoint.tsv',
          b'phys_footprint', b'peak blasphemy touch controls on', b'DM_PEAK_TOUCH',
          b'[peak] t=', b'[peak-spike]', b'[peak-black]', b'[peak-input]',
          b'[peak-heart]', b'[peak-pressure]', b'[peak-crumb]', b'bake-v4',
          b'[texcache]', b'[peak-watch]', b'texture_manifest.tsv',
          b'[peak-coverage]', b'category=textures total=4211', b'category=bundles total=1408',
          b'category=meshes total=254', b'warm-only-not-prebuilt', b'dm_coverage_missing.tsv',
          b'checkpoint persisted', b'fragment/vertex-less',
          b'ATK', b'JUMP', b'HEAL', b'MENU', b'Cloud saves'):
    print(s, s in data); assert s in data, s
print('verify ok')
PYEOF

# IPA only to the private data repo. Never a public CI artifact.
gh release create ipa-v1 --repo Hithereniro/peak-blasphemy-data \
  --title "peak blasphemy IPA" --notes "Private test IPA. No romfs inside." 2>/dev/null || true
gh release upload ipa-v1 "$WORK/out/peak-blasphemy.ipa" \
  --repo Hithereniro/peak-blasphemy-data --clobber
shasum -a 256 "$WORK/out/peak-blasphemy.ipa"
echo "peak blasphemy IPA uploaded to private data repo only"
