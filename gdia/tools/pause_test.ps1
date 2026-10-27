Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System; using System.Runtime.InteropServices;
public static class X {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [StructLayout(LayoutKind.Sequential)] public struct INPUT { public int type; public KEYBDINPUT ki; public int p1,p2; }
  [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk,wScan; public int dwFlags,time; public IntPtr extra; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, INPUT[] i, int size);
  public static void HoldKey(ushort vk, int ms) {
    INPUT[] d = new INPUT[1]; d[0].type = 1; d[0].ki.wVk = vk;
    INPUT[] u = new INPUT[1]; u[0].type = 1; u[0].ki.wVk = vk; u[0].ki.dwFlags = 2;
    SendInput(1, d, Marshal.SizeOf(typeof(INPUT))); System.Threading.Thread.Sleep(ms);
    SendInput(1, u, Marshal.SizeOf(typeof(INPUT)));
  }
}
"@
function Grab($hwnd,$w,$h) { $b=New-Object System.Drawing.Bitmap $w,$h; $g=[System.Drawing.Graphics]::FromImage($b); $hdc=$g.GetHdc(); [void][X]::PrintWindow($hwnd,$hdc,2); $g.ReleaseHdc($hdc); $g.Dispose(); return $b }
function D($a,$b){ [long]$n=0; for($y=546;$y -lt $a.Height;$y++){ for($x=0;$x -lt $a.Width;$x+=2){ $c1=$a.GetPixel($x,$y);$c2=$b.GetPixel($x,$y); if((([Math]::Abs($c1.R-$c2.R)+[Math]::Abs($c1.G-$c2.G)+[Math]::Abs($c1.B-$c2.B)) -gt 40)){$n++} } }; return $n }
$p = Get-Process 'Grim Dawn' | Select-Object -First 1
$hwnd = $p.MainWindowHandle
$r = New-Object X+RECT; [void][X]::GetWindowRect($hwnd,[ref]$r)
$w=$r.R-$r.L; $h=$r.B-$r.T
"按 F8 收起面板…"
[X]::HoldKey(0x77, 200)
Start-Sleep -Seconds 2
$a1 = Grab $hwnd $w $h; Start-Sleep -Seconds 3; $a2 = Grab $hwnd $w $h
"面板关闭后（应恢复动画）差异: $(D $a1 $a2)"
"再按 F8 打开面板…"
[X]::HoldKey(0x77, 200)
Start-Sleep -Seconds 2
$b1 = Grab $hwnd $w $h; Start-Sleep -Seconds 3; $b2 = Grab $hwnd $w $h
"面板打开后（应再次冻结）差异: $(D $b1 $b2)"
$a1.Dispose();$a2.Dispose();$b1.Dispose();$b2.Dispose()
