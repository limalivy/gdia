Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System; using System.Runtime.InteropServices;
public static class W {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X,Y; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, int d, IntPtr e);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  public static void Click() { mouse_event(0x0002,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(80); mouse_event(0x0004,0,0,0,IntPtr.Zero); }
}
"@
function Grab($hwnd,$w,$h) {
  $bmp = New-Object System.Drawing.Bitmap $w, $h
  $g = [System.Drawing.Graphics]::FromImage($bmp); $hdc = $g.GetHdc()
  [void][W]::PrintWindow($hwnd, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose(); return $bmp
}
function D($a,$b) { [long]$n=0; for($y=546;$y -lt $a.Height;$y++){ for($x=0;$x -lt $a.Width;$x+=2){ $c1=$a.GetPixel($x,$y);$c2=$b.GetPixel($x,$y); if((([Math]::Abs($c1.R-$c2.R)+[Math]::Abs($c1.G-$c2.G)+[Math]::Abs($c1.B-$c2.B)) -gt 40)){$n++} } }; return $n }
$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$hwnd = $p.MainWindowHandle
[void][W]::SetForegroundWindow($hwnd)
$r = New-Object W+RECT; [void][W]::GetWindowRect($hwnd,[ref]$r)
$w = $r.R-$r.L; $h = $r.B-$r.T
$o = New-Object W+POINT; [void][W]::ClientToScreen($hwnd,[ref]$o)
[void][W]::SetCursorPos($o.X + 200, $o.Y + 300)   # 停在面板上
"等角色站定 12 秒…"
Start-Sleep -Seconds 12
$a1 = Grab $hwnd $w $h; Start-Sleep -Seconds 3; $a2 = Grab $hwnd $w $h
$base = D $a1 $a2
[void][W]::SetCursorPos($o.X + 200, $o.Y + 300)
Start-Sleep -Milliseconds 400
$b1 = Grab $hwnd $w $h
[W]::Click()
Start-Sleep -Seconds 3
$b2 = Grab $hwnd $w $h
$click = D $b1 $b2
"基线      : $base"
"点面板后  : $click"
if ($click -le ($base + 300)) { "==> 点面板没有引起画面变化（角色没动）" } else { "==> 仍然有变化，需要继续排查" }
$a1.Dispose();$a2.Dispose();$b1.Dispose();$b2.Dispose()
