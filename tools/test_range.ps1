Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class RT {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk,wScan; public int dwFlags,time; public IntPtr extra; }
  [StructLayout(LayoutKind.Sequential)] public struct KINPUT { public int type; public KEYBDINPUT ki; public int p1,p2; }
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, int d, IntPtr e);
  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, KINPUT[] i, int size);
  public static void Click(int sx, int sy) {
    SetCursorPos(sx, sy); System.Threading.Thread.Sleep(200);
    mouse_event(0x0002,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(110);
    mouse_event(0x0004,0,0,0,IntPtr.Zero);
  }
  public static void TypeAscii(string s) {
    foreach (char c in s) {
      KINPUT[] d = new KINPUT[1]; d[0].type = 1; d[0].ki.wScan = (ushort)c; d[0].ki.dwFlags = 4;
      KINPUT[] u = new KINPUT[1]; u[0].type = 1; u[0].ki.wScan = (ushort)c; u[0].ki.dwFlags = 6;
      SendInput(1, d, Marshal.SizeOf(typeof(KINPUT)));
      System.Threading.Thread.Sleep(30);
      SendInput(1, u, Marshal.SizeOf(typeof(KINPUT)));
      System.Threading.Thread.Sleep(30);
    }
  }
}
'@
[void][RT]::SetProcessDpiAwarenessContext([IntPtr](-4))
$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$h = $p.MainWindowHandle
[void][RT]::SetCursorPos(0,0)
$r = New-Object RT+RECT
[void][RT]::GetWindowRect($h, [ref]$r)
$w = $r.R - $r.L; $ht = $r.B - $r.T
function ClickImg($ix, $iy) { [RT]::Click([int]($r.L + $ix/1926.0*$w), [int]($r.T + $iy/1131.0*$ht)) }
function Shot($name) {
  $bmp = New-Object System.Drawing.Bitmap $w, $ht
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc(); [void][RT]::PrintWindow($h, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose()
  $path = "$(Split-Path -Parent $PSScriptRoot)\shots\$name-" + (Get-Date -Format 'HHmmss') + ".png"
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
  return $path
}

"1) 属性含 = 196"
ClickImg 155 149
Start-Sleep -Milliseconds 400
[RT]::TypeAscii("196")
Start-Sleep -Milliseconds 600
"   " + (Shot "rt1-key")

"2) 数值下限 100 / 上限 700（184-599 应落在区间内）"
ClickImg 350 149
Start-Sleep -Milliseconds 300
[RT]::TypeAscii("100")
Start-Sleep -Milliseconds 400
ClickImg 475 149
Start-Sleep -Milliseconds 300
[RT]::TypeAscii("700")
Start-Sleep -Milliseconds 700
"   " + (Shot "rt2-range")

"3) 上限改成 500（599 超出 → 应不匹配）"
ClickImg 475 149
Start-Sleep -Milliseconds 300
[RT]::TypeAscii("500")
Start-Sleep -Milliseconds 700
"   " + (Shot "rt3-tight")
