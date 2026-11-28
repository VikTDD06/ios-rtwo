# Working on ios-rtwo (ios-sweet fork for the Motorola Edge 40 Pro)

- Read the `rtwo` handoff at the top of `NOTES.md` first. Everything below it
  is upstream ios-sweet history (Redmi Note 10 Pro): useful reference, but its
  addresses and its storage approach do not apply here.
- **Nothing is written to the phone's storage.** iOS runs from RAM, like
  HackiOS: `fastboot boot` the shim, the shim acts as a fastboot device,
  `fastboot stage` sends the iOS root into RAM, `fastboot oem boot` starts XNU
  with `rd=md0`. A reboot returns the untouched Android. Never flash any
  partition. The SM8550 UFS host is at the same address as sweet's, so
  sweet's UFS driver (0028/0030/0034/0047/0069, still in the series because
  `sweet_ufs.c` also hosts sweet's board-driver start-up) is disabled twice:
  patch 0083 makes `sweet_ufs_init()` return before any access, and rtwo
  device trees carry no `/sweet-ufs` node. Never remove either. Logs go to RAM
  that survives a warm reset (Moto ramoops region 0xae000000). If a write
  ever seems needed, stop and ask the user first.
- The user switches agents. Update the handoff in `NOTES.md` after each
  milestone and before stopping: commits, CI run IDs, exact build/boot results
  and unfinished work. Distinguish observations from guesses.
- Commit only when the user asks. Use `gh` for GitHub Actions kernel builds.
- Builds run in WSL2 (Ubuntu); `fastboot`/`adb` are the Windows
  platform-tools in `C:\Users\Vik\Documents\android\platform-tools`.
- Keep device dumps, serial numbers and downloaded Apple artifacts out of git.
