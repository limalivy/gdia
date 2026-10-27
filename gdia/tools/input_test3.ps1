Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class V {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X,Y; }
  [StructLayout(LayoutKind.Sequential)] public struct INPUT { public int type; public KEYBDINPUT ki; public int p1,p2; }
  [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk,wScan; public int dwFlags,time; public IntPtr extra; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, int d, IntPtr e);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, INPUT[] i, int size);
  public static void HoldKey(ushort vk, int ms) {
    INPUT[] d = new INPUT[1]; d[0].type = 1; d[0].ki.wVk = vk;
    INPUT[] u = new INPUT[1]; u[0].type = 1; u[0].ki.wVk = vk; u[0].ki.dwFlags = 2;
    SendInput(1, d, Marshal.SizeOf(typeof(INPUT)));
    System.Threading.Thread.Sleep(ms);
    SendInput(1, u, Marshal.SizeOf(typeof(INPUT)));
  }
  public static void Click() {
    mouse_event(0x0002,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(80);
    mouse_event(0x0004,0,0,0,IntPtr.Zero);
  }
}
'@
function Grab([IntPtr]$hwnd, [int]$w, [int]$h) {
  $bmp = New-Object System.Drawing.Bitmap $w, $h
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc(); [void][V]::PrintWindow($hwnd, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose()
  return $bmp
}
# 只统计面板之外露出来的游戏画面
function ImgDiff([System.Drawing.Bitmap]$a, [System.Drawing.Bitmap]$b) {
  [long]$n = 0
  for ($y = 546; $y -lt $a.Height; $y += 1) {
    for ($x = 0; $x -lt $a.Width; $x += 2) {
      $ca = $a.GetPixel($x, $y); $cb = $b.GetPixel($x, $y)
      if (([Math]::Abs($ca.R-$cb.R) + [Math]::Abs($ca.G-$cb.G) + [Math]::Abs($ca.B-$cb.B)) -gt 40) { $n++ }
    }
  }
  for ($x = 916; $x -lt $a.Width; $x += 1) {
    for ($y = 100; $y -lt 546; $y += 2) {
      $ca = $a.GetPixel($x, $y); $cb = $b.GetPixel($x, $y)
      if (([Math]::Abs($ca.R-$cb.R) + [Math]::Abs($ca.G-$cb.G) + [Math]::Abs($ca.B-$cb.B)) -gt 40) { $n++ }
    }
  }
  return $n
}

$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$hwnd = $p.MainWindowHandle
[void][V]::SetForegroundWindow($hwnd)
Start-Sleep -Milliseconds 500
$r = New-Object V+RECT
[void][V]::GetWindowRect($hwnd, [ref]$r)
$w = $r.R - $r.L; $h = $r.B - $r.T
$o = New-Object V+POINT
[void][V]::ClientToScreen($hwnd, [ref]$o)

# 用"最后一条面板开关记录"判断当前状态（日志里有历史行，不能简单匹配）
function PanelOpen {
  $last = Get-Content "$env:TEMP\gdia.log" | Select-String '面板打开|面板关闭' | Select-Object -Last 1
  return ($last -and $last.Line -match '面板打开')
}
if (-not (PanelOpen)) { [V]::HoldKey(0x77, 200); Start-Sleep -Seconds 1 }
"面板状态: 打开=$((PanelOpen))"

"等待角色停下（8 秒）…"
Start-Sleep -Seconds 8

# 基线
$a1 = Grab $hwnd $w $h
Start-Sleep -Seconds 3
$a2 = Grab $hwnd $w $h
$base = ImgDiff $a1 $a2

# 点面板
[void][V]::SetCursorPos($o.X + 200, $o.Y + 300)
Start-Sleep -Milliseconds 400
$b1 = Grab $hwnd $w $h
[V]::Click()
Start-Sleep -Seconds 3
$b2 = Grab $hwnd $w $h
$panelClick = ImgDiff $b1 $b2

# 收起面板后点地面（对照）
[V]::HoldKey(0x77, 200)
Start-Sleep -Seconds 1
$c1 = Grab $hwnd $w $h
[void][V]::SetCursorPos($o.X + 480, $o.Y + 300)
Start-Sleep -Milliseconds 300
[V]::Click()
Start-Sleep -Seconds 3
$c2 = Grab $hwnd $w $h
$groundClick = ImgDiff $c1 $c2

# 恢复面板
[V]::HoldKey(0x77, 200)

"基线（不动 3 秒）        : $base"
"面板打开时点面板        : $panelClick"
"面板关闭时点地面（对照）: $groundClick`n（对照阶段面板状态: 打开=$((PanelOpen))）"
if ($panelClick -le [Math]::Max(200, $base * 3) -and $groundClick -gt $panelClick * 3) {
  "==> 结论：面板打开时点击被拦住，收起面板后点击正常生效"
} else {
  "==> 结论：数据不支持（可能角色未停稳或拦截无效）"
}
$a1.Dispose(); $a2.Dispose(); $b1.Dispose(); $b2.Dispose(); $c1.Dispose(); $c2.Dispose()
