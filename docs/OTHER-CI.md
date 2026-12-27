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
