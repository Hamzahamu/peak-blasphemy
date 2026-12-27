# GitHub Support ticket text (paste-ready, no private data)

Subject: Public repo standard macOS jobs never acquire a hosted runner; Linux jobs succeed

Hello GitHub Support,

Account: Hithereniro
Repository: https://github.com/Hithereniro/peak-blasphemy (public)

Standard GitHub-hosted macOS jobs in this public repository never acquire a
runner, while a Linux job in the same repository succeeds. Public standard
runners should be free, and I am using only standard weak Mac labels, no
larger runners.

Evidence:
1. https://github.com/Hithereniro/peak-blasphemy/actions/runs/52071987667
   xcode-27 build queued about 15 minutes, zero steps, annotation: "The job
   was not acquired by Runner of type hosted even after multiple attempts".
2. https://github.com/Hithereniro/peak-blasphemy/actions/runs/52122088063
   ubuntu-latest job succeeded in 3 seconds; macos-15 job in the same run
   queued about 15 minutes, zero steps, same not-acquired annotation, plus a
   macOS arm64 capacity note.
3. https://github.com/Hithereniro/peak-blasphemy/actions/runs/52122258054
   macos-latest, macos-26 and macos-15-intel jobs all queued about 15
   minutes, zero steps, same not-acquired annotation.
4. https://github.com/Hithereniro/peak-blasphemy/actions/runs/52122663110
   macos-15 build queued with no runner and zero steps.

An older annotation on this account (2026-12-17) said recent account
payments have failed or the spending limit needs to be increased. Please
check whether this account has a billing lock, failed-payment hold, budget
stop, or Actions restriction that blocks macOS hosted runners even for free
standard runners in a public repository, and tell me exactly how to clear
it. I do not want to add a payment method for free public standard runners
unless you confirm that is required.

Please also confirm whether macOS runner capacity is the cause, and if so
when standard macOS jobs on this account can expect to be acquired.

Thank you.
