# Prompt: keep desktop icons in place across an Explorer restart

Reusable prompt (give to Claude Code / any agent) for the feature implemented in
`installer/desktop-layout.ps1` and wired into `installer/reset-icon-cache.ps1`.

---

Windows 10/11, PowerShell 5.1. Any tool that has to restart `explorer.exe` (icon/thumbnail cache reset,
shell-extension install) scatters the user's desktop icons. Make the restart invisible to the layout:

1. **Before** killing Explorer, snapshot every desktop icon's live position. Do not trust the registry
   (`HKCU\...\Shell\Bags\1\Desktop\IconLayouts`): Explorer only writes it on a clean exit, so recent moves are
   lost on `taskkill /f`. Instead read the desktop list view directly:
   find `SHELLDLL_DefView` > `SysListView32` (child of `Progman` or a `WorkerW`), then from the Explorer process
   use `LVM_GETITEMCOUNT`, `LVM_GETITEMTEXTW` and `LVM_GETITEMPOSITION` with the `LVITEMW` / `POINT` buffers
   allocated in Explorer's memory (`OpenProcess` + `VirtualAllocEx` + `Read/WriteProcessMemory`).
   Needs same-bitness (64-bit PowerShell). Store `{name, x, y}` as JSON in `%LOCALAPPDATA%\<app>\`, keep the last 5
   timestamped copies, and also `reg export` the Bags key as a manual fallback.
2. Restart Explorer (unelevated).
3. **After**, wait until the desktop list view exists and its item count is >= 90 % of the snapshot and stable for
   ~1.5 s (the desktop fills asynchronously). Then place each icon by *name* with `LVM_SETITEMPOSITION`
   (`lParam = MAKELPARAM(x, y)`), skipping icons already in place, and run a second pass after ~1.5 s because
   Explorer sometimes re-lays out once more. Report anything that could not be placed.
4. Skip gracefully when: the desktop has no icons, the list view is not found, or "Auto arrange icons"
   (`LVS_AUTOARRANGE`) is on. Never block or fail the main task because of layout problems.
5. Provide standalone launchers (`SaveDesktopLayout.cmd`, `RestoreDesktopLayout.cmd`) and a `-NoLayoutRestore` switch.
6. Verify on a live desktop: save, move one icon on purpose, restore, confirm the icon is back.

Do not restart Explorer just to test this; test with a deliberate single-icon move instead.
