# TotalThumbs - save / restore desktop icon positions around an Explorer restart.
#
# Restarting Explorer (what the icon-cache reset has to do) can leave the desktop icons scattered:
# positions only reach the registry when Explorer exits cleanly, and a forced kill loses any recent moves.
# So we read the LIVE positions straight out of Explorer's desktop list view *before* the restart and
# put every icon back *after* it.
#
#   dot-source:   . .\desktop-layout.ps1 ; Save-DesktopLayout -Dir $d ; ... ; Restore-DesktopLayout -Dir $d
#   standalone:   desktop-layout.ps1 -Save | -Restore | -List  [-Dir <folder>] [-Backup <file.json>]
#
# Needs 64-bit PowerShell on 64-bit Windows (the shell and this process must have the same bitness).
param(
    [switch]$Save,
    [switch]$Restore,
    [switch]$List,
    [string]$Dir = (Join-Path $env:LOCALAPPDATA 'TotalThumbs'),
    [string]$Backup,                 # restore from this snapshot instead of the latest one
    [int]$WaitSeconds = 30
)

if (-not ('TTDesktop' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

public static class TTDesktop
{
    delegate bool EnumProc(IntPtr h, IntPtr l);
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc p, IntPtr l);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern IntPtr FindWindowEx(IntPtr parent, IntPtr after, string cls, string title);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] static extern int GetWindowLong(IntPtr h, int index);
    [DllImport("user32.dll", SetLastError = true)] static extern IntPtr SendMessageTimeout(IntPtr h, uint msg, IntPtr w, IntPtr l, uint flags, uint timeout, out IntPtr result);
    [DllImport("kernel32.dll")] static extern IntPtr OpenProcess(uint access, bool inherit, uint pid);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
    [DllImport("kernel32.dll")] static extern IntPtr VirtualAllocEx(IntPtr p, IntPtr addr, UIntPtr size, uint type, uint prot);
    [DllImport("kernel32.dll")] static extern bool VirtualFreeEx(IntPtr p, IntPtr addr, UIntPtr size, uint type);
    [DllImport("kernel32.dll")] static extern bool ReadProcessMemory(IntPtr p, IntPtr addr, byte[] buf, UIntPtr size, out UIntPtr read);
    [DllImport("kernel32.dll")] static extern bool WriteProcessMemory(IntPtr p, IntPtr addr, byte[] buf, UIntPtr size, out UIntPtr written);

    const uint LVM_GETITEMCOUNT = 0x1004, LVM_SETITEMPOSITION = 0x100F, LVM_GETITEMPOSITION = 0x1010, LVM_GETITEMTEXTW = 0x1073;
    const int GWL_STYLE = -16, LVS_AUTOARRANGE = 0x100;

    static IntPtr Send(IntPtr h, uint m, IntPtr w, IntPtr l)
    {
        IntPtr r;
        SendMessageTimeout(h, m, w, l, 2 /*SMTO_ABORTIFHUNG*/, 5000, out r);
        return r;
    }

    // The desktop is a SysListView32 inside SHELLDLL_DefView, parented to Progman or a WorkerW window.
    public static IntPtr FindListView()
    {
        IntPtr found = IntPtr.Zero;
        EnumWindows(delegate(IntPtr h, IntPtr l)
        {
            IntPtr v = FindWindowEx(h, IntPtr.Zero, "SHELLDLL_DefView", null);
            if (v != IntPtr.Zero)
            {
                IntPtr lv = FindWindowEx(v, IntPtr.Zero, "SysListView32", null);
                if (lv != IntPtr.Zero) { found = lv; return false; }
            }
            return true;
        }, IntPtr.Zero);
        return found;
    }

    // -1 when Explorer's desktop is not available (Explorer not running / still starting).
    public static int Count()
    {
        IntPtr lv = FindListView();
        if (lv == IntPtr.Zero) return -1;
        return (int)Send(lv, LVM_GETITEMCOUNT, IntPtr.Zero, IntPtr.Zero);
    }

    public static bool AutoArrange()
    {
        IntPtr lv = FindListView();
        return lv != IntPtr.Zero && (GetWindowLong(lv, GWL_STYLE) & LVS_AUTOARRANGE) != 0;
    }

    class Remote : IDisposable
    {
        public IntPtr Proc, Mem;
        public Remote(IntPtr lv)
        {
            if (Environment.Is64BitOperatingSystem != Environment.Is64BitProcess)
                throw new InvalidOperationException("Run this from 64-bit PowerShell (Explorer is 64-bit).");
            uint pid;
            GetWindowThreadProcessId(lv, out pid);
            Proc = OpenProcess(0x38 /*VM_OPERATION|VM_READ|VM_WRITE*/, false, pid);
            if (Proc == IntPtr.Zero) throw new InvalidOperationException("Cannot open the Explorer process.");
            Mem = VirtualAllocEx(Proc, IntPtr.Zero, (UIntPtr)4096u, 0x3000, 0x04);
            if (Mem == IntPtr.Zero) { CloseHandle(Proc); throw new InvalidOperationException("Cannot allocate memory in Explorer."); }
        }
        public IntPtr At(long off) { return new IntPtr(Mem.ToInt64() + off); }
        public void Write(long off, byte[] data) { UIntPtr n; WriteProcessMemory(Proc, At(off), data, (UIntPtr)(uint)data.Length, out n); }
        public byte[] Read(long off, int len) { byte[] b = new byte[len]; UIntPtr n; ReadProcessMemory(Proc, At(off), b, (UIntPtr)(uint)len, out n); return b; }
        public void Dispose()
        {
            if (Mem != IntPtr.Zero) VirtualFreeEx(Proc, Mem, UIntPtr.Zero, 0x8000);
            if (Proc != IntPtr.Zero) CloseHandle(Proc);
        }
    }

    static string ItemText(IntPtr lv, Remote r, int i)
    {
        int ps = IntPtr.Size, off = ps == 8 ? 24 : 20;       // offset of LVITEMW.pszText
        byte[] item = new byte[64];
        BitConverter.GetBytes(1).CopyTo(item, 0);            // mask = LVIF_TEXT
        BitConverter.GetBytes(i).CopyTo(item, 4);            // iItem
        byte[] pt = ps == 8 ? BitConverter.GetBytes(r.At(256).ToInt64()) : BitConverter.GetBytes(r.At(256).ToInt32());
        pt.CopyTo(item, off);
        BitConverter.GetBytes(512).CopyTo(item, off + ps);   // cchTextMax
        r.Write(0, item);
        Send(lv, LVM_GETITEMTEXTW, (IntPtr)i, r.At(0));
        string s = Encoding.Unicode.GetString(r.Read(256, 1024));
        int z = s.IndexOf('\0');
        return z >= 0 ? s.Substring(0, z) : s;
    }

    // One line per icon: "x<TAB>y<TAB>name"
    public static string[] Read()
    {
        IntPtr lv = FindListView();
        if (lv == IntPtr.Zero) throw new InvalidOperationException("Desktop icon list not found (is Explorer running?).");
        int n = (int)Send(lv, LVM_GETITEMCOUNT, IntPtr.Zero, IntPtr.Zero);
        List<string> res = new List<string>();
        using (Remote r = new Remote(lv))
        {
            for (int i = 0; i < n; i++)
            {
                string name = ItemText(lv, r, i);
                Send(lv, LVM_GETITEMPOSITION, (IntPtr)i, r.At(2048));
                byte[] p = r.Read(2048, 8);
                res.Add(BitConverter.ToInt32(p, 0) + "\t" + BitConverter.ToInt32(p, 4) + "\t" + name);
            }
        }
        return res.ToArray();
    }

    // Moves every icon whose name is in the snapshot back to its saved spot. Returns how many were moved.
    public static int Apply(string[] names, int[] xs, int[] ys)
    {
        IntPtr lv = FindListView();
        if (lv == IntPtr.Zero) throw new InvalidOperationException("Desktop icon list not found (is Explorer running?).");
        string[] now = Read();
        Dictionary<string, int> index = new Dictionary<string, int>(StringComparer.OrdinalIgnoreCase);
        int[] curX = new int[now.Length], curY = new int[now.Length];
        for (int i = 0; i < now.Length; i++)
        {
            string[] f = now[i].Split(new char[] { '\t' }, 3);
            curX[i] = int.Parse(f[0]); curY[i] = int.Parse(f[1]);
            if (!index.ContainsKey(f[2])) index[f[2]] = i;
        }
        int moved = 0;
        for (int k = 0; k < names.Length; k++)
        {
            int i;
            if (!index.TryGetValue(names[k], out i)) continue;
            if (curX[i] == xs[k] && curY[i] == ys[k]) continue;
            Send(lv, LVM_SETITEMPOSITION, (IntPtr)i, (IntPtr)(((ys[k] & 0xFFFF) << 16) | (xs[k] & 0xFFFF)));
            moved++;
        }
        return moved;
    }
}
'@
}

function Get-DesktopLayoutFile([string]$Dir) { Join-Path $Dir 'desktop-layout.json' }

# Snapshots the live desktop icon positions. Returns $true when a snapshot was written.
function Save-DesktopLayout([string]$Dir = (Join-Path $env:LOCALAPPDATA 'TotalThumbs')) {
    try {
        $lines = [TTDesktop]::Read()
    } catch {
        Write-Host "Desktop layout not saved: $($_.Exception.Message)"
        return $false
    }
    if (-not $lines -or $lines.Count -eq 0) { Write-Host 'Desktop has no icons - nothing to save.'; return $false }
    $items = foreach ($l in $lines) {
        $f = $l.Split("`t", 3)
        [pscustomobject]@{ name = $f[2]; x = [int]$f[0]; y = [int]$f[1] }
    }
    $bk = Join-Path $Dir 'layout-backups'
    New-Item -ItemType Directory -Force $bk | Out-Null
    $snap = [ordered]@{ saved = (Get-Date).ToString('s'); count = @($items).Count; items = @($items) }
    $json = ConvertTo-Json -InputObject $snap -Depth 4
    $latest = Get-DesktopLayoutFile $Dir
    $stamp = Join-Path $bk ("desktop-layout-{0}.json" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
    Set-Content -LiteralPath $latest -Value $json -Encoding UTF8
    Set-Content -LiteralPath $stamp -Value $json -Encoding UTF8
    # registry copy of the saved layout too (manual fallback: double-click it, then restart Explorer)
    & reg.exe export 'HKCU\Software\Microsoft\Windows\Shell\Bags\1\Desktop' (Join-Path $bk 'desktop-bag-latest.reg') /y 2>$null | Out-Null
    Get-ChildItem $bk -Filter 'desktop-layout-*.json' | Sort-Object Name -Descending | Select-Object -Skip 5 |
        Remove-Item -Force -ErrorAction SilentlyContinue
    Write-Host "Saved positions of $(@($items).Count) desktop icon(s)."
    return $true
}

# Waits for Explorer's desktop to fill up again, then puts every icon back. Returns $true on success.
function Restore-DesktopLayout([string]$Dir = (Join-Path $env:LOCALAPPDATA 'TotalThumbs'), [string]$File, [int]$WaitSeconds = 30) {
    if (-not $File) { $File = Get-DesktopLayoutFile $Dir }
    if (-not (Test-Path -LiteralPath $File)) { Write-Host "No saved desktop layout at $File"; return $false }
    $snap = Get-Content -LiteralPath $File -Raw -Encoding UTF8 | ConvertFrom-Json
    $items = @($snap.items)
    if ($items.Count -eq 0) { return $false }
    $names = [string[]]@($items | ForEach-Object { $_.name })
    $xs = [int[]]@($items | ForEach-Object { $_.x })
    $ys = [int[]]@($items | ForEach-Object { $_.y })

    # Explorer fills the desktop asynchronously: wait until the icon count is high enough and stable.
    $need = [math]::Ceiling($items.Count * 0.9)
    $deadline = (Get-Date).AddSeconds($WaitSeconds)
    $stable = 0; $last = -2
    while ((Get-Date) -lt $deadline) {
        $n = [TTDesktop]::Count()
        if ($n -ge $need -and $n -eq $last) { $stable++ } else { $stable = 0 }
        $last = $n
        if ($stable -ge 3) { break }
        Start-Sleep -Milliseconds 500
    }
    if ($last -lt 0) { Write-Host 'Desktop did not come back in time - layout not restored.'; return $false }
    if ([TTDesktop]::AutoArrange()) {
        Write-Host 'Desktop uses "Auto arrange icons" - positions are managed by Windows, nothing to restore.'
        return $true
    }
    # second pass: Explorer sometimes re-lays the icons out once more right after it settles
    $moved = 0
    foreach ($pass in 1..2) {
        $moved += [TTDesktop]::Apply($names, $xs, $ys)
        if ($pass -eq 1) { Start-Sleep -Milliseconds 1500 }
    }
    $left = [TTDesktop]::Apply($names, $xs, $ys)
    if ($left -eq 0) {
        Write-Host "Desktop icons restored to their saved positions (saved $($snap.saved))."
        return $true
    }
    Write-Host "Restored most desktop icons; $left could not be placed."
    return $false
}

if ($List) {
    [TTDesktop]::Read() | ForEach-Object { $f = $_.Split("`t", 3); '{0,6} {1,6}  {2}' -f $f[0], $f[1], $f[2] }
}
if ($Save) { if (-not (Save-DesktopLayout -Dir $Dir)) { exit 1 } }
if ($Restore) { if (-not (Restore-DesktopLayout -Dir $Dir -File $Backup -WaitSeconds $WaitSeconds)) { exit 1 } }
