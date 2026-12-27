# peak blasphemy other build routes

Public source only. Never make the private data repo public. Derived inputs and the IPA stay private; public artifacts are logs only. IPA and data files are delivered separately.

## Weak Mac first
Build workflow runner choice defaults to macos-15 (standard weak Mac), with macos-latest, macos-14, macos-15-intel, macos-26, xcode-27 as options. No xlarge/paid larger runners. Shader parallelism J=2, newest available Xcode selected and logged, brew only for missing tools.

## Fork route (card-free)
1. Fork this public repo to an account you control.
2. In the fork: Settings > Actions > General > allow all actions.
3. Create a fine-grained token that can read/write only the private data repo releases, add it in the fork as Actions secret DATA_REPO_TOKEN. Never paste the token in chat.
4. Actions > build peak blasphemy > Run workflow > runner macos-15.
5. IPA uploads only to the private data repo; public artifact is logs only.

## Codemagic route (card-free signup)
Personal free plan has macOS M2 minutes and Xcode 27.2/27.3 images. Connect this public repo, set encrypted env var DATA_REPO_TOKEN (private data repo releases only, never in chat), use mac_mini_m2, xcode 27.2, run the same steps as .github/workflows/build-peak-blasphemy.yml, publish logs only as artifacts and upload the IPA only to the private data repo release. Do not publish the IPA as a Codemagic artifact.

## Codemagic exact steps (card-free)
1. Sign up free at codemagic.io with GitHub.
2. Add application: connect public repo Hithereniro/peak-blasphemy, choose codemagic.yaml configuration.
3. Environment variables: add DATA_REPO_TOKEN as encrypted/secure variable (fine-grained token, private peak-blasphemy-data releases read/write only, never in chat).
4. Start build: workflow peak-blasphemy-weak-mac, instance mac_mini_m2, Xcode 27.2.
5. Artifacts must show only dmsh.log and build_ipa.log. The IPA goes only to the private data repo release ipa-v1.

## Bitrise exact steps (card-free)
1. Sign up free at bitrise.io with GitHub.
2. Add new app from public repo Hithereniro/peak-blasphemy, configuration in repository (bitrise.yml).
3. Workflow Editor > Secrets: add DATA_REPO_TOKEN (same limited token, never in chat).
4. Stacks & Machines: weakest macOS Xcode stack available. Start build workflow peak-blasphemy-weak-mac.
5. Deploy artifacts must be logs only. The IPA goes only to the private data repo release ipa-v1.

## GitHub Support
Paste-ready ticket: docs/SUPPORT-TICKET.md. No private data in it.

## Split Linux/Mac build
GitHub build workflow now runs a Linux prep job first (source-only scan, YAML check, classic fetch proof, no private inputs, no artifacts), then the weak Mac job does only metallib compile and IPA packaging. Shader translation cannot move to Linux as-is: dmsh_xlate and spirv-cross in-repo are Mach-O universal binaries, and rebuilding them would change the translator fingerprint the lock file checks. A Linux self-hosted runner on the workspace VM could run the prep job only; it cannot compile metallibs or package the IPA (no Xcode/metal/codesign), and registering it needs a runner token from repo settings.
