Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class U {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X,Y; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, int d, IntPtr e);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  public static void Click() {
    mouse_event(0x0002,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(80);
    mouse_event(0x0004,0,0,0,IntPtr.Zero);
  }
}
'@
function Grab([IntPtr]$hwnd, [int]$w, [int]$h) {
  $bmp = New-Object System.Drawing.Bitmap $w, $h
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc(); [void][U]::PrintWindow($hwnd, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose()
  return $bmp
}
function ImgDiff([System.Drawing.Bitmap]$a, [System.Drawing.Bitmap]$b) {
  [long]$n = 0
  # 面板区域（约 x 25..915, y 90..545）不计，只看露出来的游戏画面
  for ($y = 0; $y -lt $a.Height; $y += 2) {
    $inPanelY = ($y -ge 90 -and $y -lt 545)
    for ($x = 0; $x -lt $a.Width; $x += 2) {
      if ($inPanelY -and $x -ge 25 -and $x -lt 915) { continue }
      $ca = $a.GetPixel($x, $y); $cb = $b.GetPixel($x, $y)
      if (([Math]::Abs($ca.R-$cb.R) + [Math]::Abs($ca.G-$cb.G) + [Math]::Abs($ca.B-$cb.B)) -gt 40) { $n++ }
    }
  }
  return $n
}

$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$hwnd = $p.MainWindowHandle
[void][U]::SetForegroundWindow($hwnd)
Start-Sleep -Milliseconds 600
$r = New-Object U+RECT
[void][U]::GetWindowRect($hwnd, [ref]$r)
$w = $r.R - $r.L; $h = $r.B - $r.T
$o = New-Object U+POINT
[void][U]::ClientToScreen($hwnd, [ref]$o)

# 把光标放到面板中间，确认"屏蔽"状态（只有面板可见时才会屏蔽）
[void][U]::SetCursorPos($o.X + 300, $o.Y + 300)
Start-Sleep -Milliseconds 800
$log = Get-Content "$env:TEMP\gdia.log" -Raw
$blocked = $log -match '鼠标进入面板区域 → 游戏鼠标按键屏蔽'
"面板可见（已进入屏蔽状态）: $blocked"

# 基线：什么都不做，看画面自然变化
$a1 = Grab $hwnd $w $h
Start-Sleep -Milliseconds 2500
$a2 = Grab $hwnd $w $h
$base = ImgDiff $a1 $a2

# 实验：点面板（光标仍在面板上）
$b1 = Grab $hwnd $w $h
[void][U]::SetCursorPos($o.X + 300, $o.Y + 300)
Start-Sleep -Milliseconds 300
[U]::Click()
Start-Sleep -Milliseconds 2500
$b2 = Grab $hwnd $w $h
$test = ImgDiff $b1 $b2

"基线（不动，2.5s 自然变化）：$base"
"实验（点面板，2.5s 变化）：  $test"
# 再测一次：点面板外的游戏区域（应当会动，用来验证指标灵敏度）
$c1 = Grab $hwnd $w $h
[void][U]::SetCursorPos($o.X + 945, $o.Y + 300)
Start-Sleep -Milliseconds 300
[U]::Click()
Start-Sleep -Milliseconds 2500
$c2 = Grab $hwnd $w $h
$outside = ImgDiff $c1 $c2
"对照（点面板外）：$outside"
$c1.Dispose(); $c2.Dispose()
if ($test -le ($base * 2 + 100)) { "==> 点面板：没有引起移动（与基线同量级）" } else { "==> 点面板：仍然透传" }
$a1.Dispose(); $a2.Dispose(); $b1.Dispose(); $b2.Dispose()
