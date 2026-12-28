# Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
# Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
param([int]$ProcId, [string]$OutDir)
Add-Type -AssemblyName System.Drawing
$source = @"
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
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindow(string cls, string title);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  // The screen as the unit shows it: navserver's map layer wherever the HMI paints its colour key (magenta).
  public static void Compose(System.Drawing.Bitmap screen, System.Drawing.Bitmap map) {
    var r = new System.Drawing.Rectangle(0, 0, screen.Width, screen.Height);
    var s = screen.LockBits(r, System.Drawing.Imaging.ImageLockMode.ReadWrite, System.Drawing.Imaging.PixelFormat.Format32bppArgb);
    var m = map.LockBits(r, System.Drawing.Imaging.ImageLockMode.ReadOnly, System.Drawing.Imaging.PixelFormat.Format32bppArgb);
    int n = s.Stride / 4 * screen.Height;
    var sp = new int[n]; var mp = new int[n];
    Marshal.Copy(s.Scan0, sp, 0, n); Marshal.Copy(m.Scan0, mp, 0, n);
    for (int k = 0; k < n; k++) if ((sp[k] & 0xFFFFFF) == 0xFF00FF) sp[k] = mp[k];
    Marshal.Copy(sp, 0, s.Scan0, n);
    screen.UnlockBits(s); map.UnlockBits(m);
  }
  public static List<IntPtr> Of(uint pid) {
    var l = new List<IntPtr>();
    EnumWindows((h, x) => { uint p; GetWindowThreadProcessId(h, out p); if (p == pid) l.Add(h); return true; }, IntPtr.Zero);
    return l;
  }
}
"@
# The helper compiled once into a DLL next to the screenshots (compiling it takes seconds),
# again when this script changes.
$dll = Join-Path $OutDir "winshot.dll"
if ((Test-Path $dll) -and (Get-Item $dll).LastWriteTime -gt (Get-Item $PSCommandPath).LastWriteTime) {
  Add-Type -Path $dll
} else {
  Remove-Item $dll -ErrorAction SilentlyContinue
  Add-Type -TypeDefinition $source -ReferencedAssemblies System.Drawing -OutputAssembly $dll -OutputType Library
  Add-Type -Path $dll
}
foreach ($h in [W]::Of([uint32]$ProcId)) {
  if (-not [W]::IsWindowVisible($h)) { continue }
  $r = New-Object W+RECT; [void][W]::GetWindowRect($h, [ref]$r)
  $sb = New-Object System.Text.StringBuilder 256; [void][W]::GetClassName($h, $sb, 256)
  $w = $r.R - $r.L; $hh = $r.B - $r.T
  "window $h class=$($sb.ToString()) visible=$([W]::IsWindowVisible($h)) at ($($r.L),$($r.T)) size ${w}x${hh}"
  if ($w -gt 50 -and $hh -gt 50) {
    $bmp = New-Object System.Drawing.Bitmap $w, $hh
    $g = [System.Drawing.Graphics]::FromImage($bmp); $dc = $g.GetHdc()
    [void][W]::PrintWindow($h, $dc, 2); $g.ReleaseHdc($dc); $g.Dispose()
    # the unit's screen: the visible 800x480 window
    if ([W]::IsWindowVisible($h) -and $w -eq 800 -and $hh -eq 480) {
      $layer = [W]::FindWindow("RNS510MapLayer", [NullString]::Value)
      if ($layer -ne [IntPtr]::Zero) {
        # the screen painted by the window itself (flags 0): the colour key stays magenta
        $g = [System.Drawing.Graphics]::FromImage($bmp); $dc = $g.GetHdc()
        [void][W]::PrintWindow($h, $dc, 0); $g.ReleaseHdc($dc); $g.Dispose()
        $map = New-Object System.Drawing.Bitmap 800, 480
        $mg = [System.Drawing.Graphics]::FromImage($map); $mdc = $mg.GetHdc()
        [void][W]::PrintWindow($layer, $mdc, 2); $mg.ReleaseHdc($mdc); $mg.Dispose()
        [W]::Compose($bmp, $map); $map.Dispose()
      }
      # mediaserver's video layer (DVD, TV, AUX, camera), when shown: in the colour key over its rectangle
      $video = [W]::FindWindow("RNS510VideoLayer", [NullString]::Value)
      if ($video -ne [IntPtr]::Zero -and [W]::IsWindowVisible($video)) {
        $g = [System.Drawing.Graphics]::FromImage($bmp); $dc = $g.GetHdc()
        [void][W]::PrintWindow($h, $dc, 0); $g.ReleaseHdc($dc); $g.Dispose()
        $vr = New-Object W+RECT; [void][W]::GetWindowRect($video, [ref]$vr)
        $vid = New-Object System.Drawing.Bitmap ($vr.R - $vr.L), ($vr.B - $vr.T)
        $vg = [System.Drawing.Graphics]::FromImage($vid); $vdc = $vg.GetHdc()
        [void][W]::PrintWindow($video, $vdc, 2); $vg.ReleaseHdc($vdc); $vg.Dispose()
        $full = New-Object System.Drawing.Bitmap 800, 480
        $fg2 = [System.Drawing.Graphics]::FromImage($full); $fg2.Clear([System.Drawing.Color]::Black)   # the video plane
        $fg2.DrawImage($vid, $vr.L - $r.L, $vr.T - $r.T); $fg2.Dispose()
        [W]::Compose($bmp, $full); $full.Dispose(); $vid.Dispose()
      }
      $bmp.Save((Join-Path $OutDir "screen.png"))
    }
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
