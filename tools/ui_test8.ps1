Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class U9 {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X,Y; }
  [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk,wScan; public int dwFlags,time; public IntPtr extra; }
  [StructLayout(LayoutKind.Sequential)] public struct KINPUT { public int type; public KEYBDINPUT ki; public int p1,p2; }
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, int d, IntPtr e);
  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, KINPUT[] i, int size);
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  public static void ClickAt(int sx, int sy) {
    SetCursorPos(sx, sy); System.Threading.Thread.Sleep(200);
    mouse_event(0x0002,0,0,0,IntPtr.Zero); System.Threading.Thread.Sleep(100);
    mouse_event(0x0004,0,0,0,IntPtr.Zero);
  }
  public static void TypeAscii(string s) {
    foreach (char c in s) {
      KINPUT[] d = new KINPUT[1]; d[0].type = 1; d[0].ki.wScan = (ushort)c; d[0].ki.dwFlags = 4;
      KINPUT[] u = new KINPUT[1]; u[0].type = 1; u[0].ki.wScan = (ushort)c; u[0].ki.dwFlags = 6;
      SendInput(1, d, Marshal.SizeOf(typeof(KINPUT)));
      System.Threading.Thread.Sleep(35);
      SendInput(1, u, Marshal.SizeOf(typeof(KINPUT)));
      System.Threading.Thread.Sleep(35);
    }
  }
  public static void PostChars(IntPtr h, string s) {
    foreach (char c in s) { PostMessage(h, 0x0102, (IntPtr)(int)c, (IntPtr)1); System.Threading.Thread.Sleep(70); }
  }
}
'@
function Shot([IntPtr]$hwnd, [string]$name) {
  $r = New-Object U9+RECT
  [void][U9]::GetWindowRect($hwnd, [ref]$r)
  $bmp = New-Object System.Drawing.Bitmap ($r.R-$r.L), ($r.B-$r.T)
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $hdc = $g.GetHdc(); [void][U9]::PrintWindow($hwnd, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose()
  $path = "$(Split-Path -Parent $PSScriptRoot)\shots\$name-" + (Get-Date -Format 'HHmmss') + ".png"
  $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
  return $path
}

[void][U9]::SetProcessDpiAwarenessContext([IntPtr](-4))
$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$h = $p.MainWindowHandle
$co = New-Object U9+POINT
[void][U9]::ClientToScreen($h, [ref]$co)
function ClickC($x, $y) { [U9]::ClickAt($co.X + $x, $co.Y + $y) }

$WU = [string][char]0x7269 + [string][char]0x7406 + [string][char]0x4F24 + [string][char]0x5BB3   # 物理伤害

# A) 中文搜索：清除后，搜索框里投递「物理伤害」→ 应只命中带该属性的装备
ClickC 837 73 ; Start-Sleep -Milliseconds 400
ClickC 187 73 ; Start-Sleep -Milliseconds 400
[U9]::PostChars($h, $WU)
Start-Sleep -Milliseconds 700
"A-中文搜索 物理伤害: " + (Shot $h "h1-cnsearch")

# B) ASCII 属性过滤：清除后，属性含填 196、数值 >= 100 → 应命中巨斧
ClickC 837 73 ; Start-Sleep -Milliseconds 400
ClickC 187 130 ; Start-Sleep -Milliseconds 400
[U9]::TypeAscii("196")
Start-Sleep -Milliseconds 300
ClickC 330 130 ; Start-Sleep -Milliseconds 400
[U9]::TypeAscii("100")
Start-Sleep -Milliseconds 700
"B-属性含 196 且 >=100: " + (Shot $h "h2-ascii")
