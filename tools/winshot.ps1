# Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
# Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
param([int]$ProcId, [string]$OutDir)
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices; using System.Collections.Generic; using System.Text;
public class W {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc f, IntPtr l);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern int GetClassName(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint flags);
  [DllImport("dwmapi.dll")] public static extern int DwmGetWindowAttribute(IntPtr h, int attr, out RECT r, int size);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  public static List<IntPtr> Of(uint pid) {
    var l = new List<IntPtr>();
    EnumWindows((h, x) => { uint p; GetWindowThreadProcessId(h, out p); if (p == pid) l.Add(h); return true; }, IntPtr.Zero);
    return l;
  }
}
"@
$i = 0
foreach ($h in [W]::Of([uint32]$ProcId)) {
  $r = New-Object W+RECT; [void][W]::GetWindowRect($h, [ref]$r)
  $sb = New-Object System.Text.StringBuilder 256; [void][W]::GetClassName($h, $sb, 256)
  $w = $r.R - $r.L; $hh = $r.B - $r.T
  "window $h class=$($sb.ToString()) visible=$([W]::IsWindowVisible($h)) at ($($r.L),$($r.T)) size ${w}x${hh}"
  if ($w -gt 50 -and $hh -gt 50) {
    $bmp = New-Object System.Drawing.Bitmap $w, $hh
    $g = [System.Drawing.Graphics]::FromImage($bmp); $dc = $g.GetHdc()
    [void][W]::PrintWindow($h, $dc, 2); $g.ReleaseHdc($dc); $g.Dispose()
    $f = Join-Path $OutDir ("fw_window_$i.png"); $bmp.Save($f); "  saved $f"; $i++
    # the unit's screen: the visible 800x480 window
    if ([W]::IsWindowVisible($h) -and $w -eq 800 -and $hh -eq 480) { $bmp.Save((Join-Path $OutDir "screen.png")) }
    # the unit's front (the bezel frame with the screen over it): as shown on the desktop
    if ([W]::IsWindowVisible($h) -and $w -gt 1000) {
      $v = New-Object W+RECT; [void][W]::DwmGetWindowAttribute($h, 9, [ref]$v, 16)   # the visible frame
      $vw = $v.R - $v.L; $vh = $v.B - $v.T
      $f = New-Object System.Drawing.Bitmap $vw, $vh; $fg = [System.Drawing.Graphics]::FromImage($f)
      $fg.CopyFromScreen($v.L, $v.T, 0, 0, (New-Object System.Drawing.Size $vw, $vh)); $fg.Dispose()
      $f.Save((Join-Path $OutDir "front.png")); $f.Dispose()
    }
    $bmp.Dispose()
  }
}
