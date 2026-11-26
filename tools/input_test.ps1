Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class T {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X,Y; }
  [StructLayout(LayoutKind.Sequential)] public struct INPUT { public int type; public KEYBDINPUT ki; public int p1,p2; }
  [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk,wScan; public int dwFlags,time; public IntPtr extra; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, int d, IntPtr e);
  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, INPUT[] i, int size);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  public static void HoldKey(ushort vk, int ms) {
    INPUT[] d = new INPUT[1]; d[0].type = 1; d[0].ki.wVk = vk;
    INPUT[] u = new INPUT[1]; u[0].type = 1; u[0].ki.wVk = vk; u[0].ki.dwFlags = 2;
    SendInput(1, d, Marshal.SizeOf(typeof(INPUT)));
    System.Threading.Thread.Sleep(ms);
    SendInput(1, u, Marshal.SizeOf(typeof(INPUT)));
  }
  public static void Click(int x, int y) {
    SetCursorPos(x, y); System.Threading.Thread.Sleep(150);
    mouse_event(0x0002,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(80);
    mouse_event(0x0004,0,0,0,IntPtr.Zero);
  }
}
'@

function Grab([IntPtr]$hwnd, [int]$w, [int]$h) {
  $bmp = New-Object System.Drawing.Bitmap $w, $h
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc()
  [void][T]::PrintWindow($hwnd, $hdc, 2)
  $g.ReleaseHdc($hdc); $g.Dispose()
  return $bmp
}

function ImgDiff([System.Drawing.Bitmap]$a, [System.Drawing.Bitmap]$b, [int]$skipL, [int]$skipT, [int]$skipR, [int]$skipB) {
  [long]$n = 0
  for ($y = 0; $y -lt $a.Height; $y += 4) {
    $inPanelY = ($y -ge $skipT -and $y -lt $skipB)
    for ($x = 0; $x -lt $a.Width; $x += 4) {
      if ($inPanelY -and $x -ge $skipL -and $x -lt $skipR) { continue }
      $ca = $a.GetPixel($x, $y); $cb = $b.GetPixel($x, $y)
      $d = [Math]::Abs($ca.R - $cb.R) + [Math]::Abs($ca.G - $cb.G) + [Math]::Abs($ca.B - $cb.B)
      if ($d -gt 40) { $n++ }
    }
  }
  return $n
}

$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$hwnd = $p.MainWindowHandle
[void][T]::SetForegroundWindow($hwnd)
$r = New-Object T+RECT
[void][T]::GetWindowRect($hwnd, [ref]$r)
$w = $r.R - $r.L; $h = $r.B - $r.T
$o = New-Object T+POINT
[void][T]::ClientToScreen($hwnd, [ref]$o)
"窗口 ${w}x${h}  客户区原点 $($o.X),$($o.Y)"

# 对照组：面板隐藏 → 点地面
[T]::HoldKey(0x77, 200)
Start-Sleep -Seconds 1
$a = Grab $hwnd $w $h
[T]::Click($o.X + 480, $o.Y + 300)
Start-Sleep -Milliseconds 2500
$b = Grab $hwnd $w $h
$diffHidden = ImgDiff $a $b 0 0 0 0
"对照组（面板隐藏，点地面）：差异像素 $diffHidden"

# 实验组：面板打开 → 点面板
[T]::HoldKey(0x77, 200)
Start-Sleep -Milliseconds 2500
$c = Grab $hwnd $w $h
[T]::Click($o.X + 150, $o.Y + 430)
Start-Sleep -Milliseconds 2500
$d = Grab $hwnd $w $h
$diffShown = ImgDiff $c $d 30 95 915 545
"实验组（面板打开，点面板）：差异像素 $diffShown"

$a.Dispose(); $b.Dispose(); $c.Dispose(); $d.Dispose()
$p2 = Get-Process 'Grim Dawn' | Select-Object -First 1
$hw = $p2.MainWindowHandle
$rr = New-Object T+RECT
[void][T]::GetWindowRect($hw, [ref]$rr)
$ww = $rr.R - $rr.L; $hh = $rr.B - $rr.T
$oo = New-Object T+POINT
[void][T]::ClientToScreen($hw, [ref]$oo)
# 面板应当是打开状态；在面板右侧的空白区点地面
[void][T]::SetForegroundWindow($hw)
Start-Sleep -Milliseconds 600
$e = Grab $hw $ww $hh
[T]::Click($oo.X + 945, $oo.Y + 300)
Start-Sleep -Milliseconds 2500
$f = Grab $hw $ww $hh
$diffOutside = ImgDiff $e $f 30 95 915 545
"面板打开、点面板外侧游戏区：差异像素 $diffOutside"
$e.Dispose(); $f.Dispose()
