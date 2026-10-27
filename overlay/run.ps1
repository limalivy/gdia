# 把 overlay 注入到目标进程。
#
#   .\run.ps1                  # 注入到正在运行的 Grim Dawn
#   .\run.ps1 -TestHost        # 启动测试宿主并注入（不需要游戏）
#   .\run.ps1 -TestHost -Snapshot   # 额外截图 + 数亮像素，用来验证文字确实画出来了
#
# 注入方式：CreateRemoteThread + LoadLibraryW（标准远程线程注入）。
param(
    [string]$Process = 'Grim Dawn',
    [string]$Dll = (Join-Path $PSScriptRoot 'build\GDOverlay.dll'),
    [switch]$TestHost,
    [switch]$Snapshot,
    [int]$WaitSeconds = 3
)

$ErrorActionPreference = 'Stop'

if (-not (Test-Path $Dll)) { throw "找不到 DLL: $Dll（先跑 .\build.ps1）" }

# ------------------------------------------------------------------ 注入器
if (-not ('RemoteInjector' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class RemoteInjector
{
    [DllImport("kernel32", SetLastError = true)]
    static extern IntPtr OpenProcess(int access, bool inherit, int pid);
    [DllImport("kernel32", SetLastError = true)]
    static extern IntPtr VirtualAllocEx(IntPtr proc, IntPtr addr, UIntPtr size, int type, int protect);
    [DllImport("kernel32", SetLastError = true)]
    static extern bool VirtualFreeEx(IntPtr proc, IntPtr addr, UIntPtr size, int type);
    [DllImport("kernel32", SetLastError = true)]
    static extern bool WriteProcessMemory(IntPtr proc, IntPtr addr, byte[] data, int size, out int written);
    [DllImport("kernel32", SetLastError = true)]
    static extern IntPtr CreateRemoteThread(IntPtr proc, IntPtr attr, UIntPtr stack, IntPtr start,
                                            IntPtr param, int flags, out int tid);
    [DllImport("kernel32", SetLastError = true)]
    static extern bool GetExitCodeThread(IntPtr thread, out IntPtr exitCode);
    [DllImport("kernel32", SetLastError = true)]
    static extern uint WaitForSingleObject(IntPtr handle, uint ms);
    [DllImport("kernel32", SetLastError = true)]
    static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32", CharSet = CharSet.Ansi, SetLastError = true)]
    static extern IntPtr GetModuleHandle(string name);
    [DllImport("kernel32", CharSet = CharSet.Ansi, SetLastError = true)]
    static extern IntPtr GetProcAddress(IntPtr module, string name);

    public static string Inject(int pid, string dllPath)
    {
        const int ACCESS = 0x0002 | 0x0008 | 0x0010 | 0x0020 | 0x0400; // CREATE_THREAD|VM_OP|VM_READ|VM_WRITE|QUERY
        IntPtr proc = OpenProcess(ACCESS, false, pid);
        if (proc == IntPtr.Zero) return "OpenProcess 失败: " + Marshal.GetLastWin32Error();

        byte[] path = Encoding.Unicode.GetBytes(dllPath + "\0");
        IntPtr remote = VirtualAllocEx(proc, IntPtr.Zero, (UIntPtr)path.Length, 0x1000, 0x04);
        if (remote == IntPtr.Zero) { CloseHandle(proc); return "VirtualAllocEx 失败: " + Marshal.GetLastWin32Error(); }

        int written;
        if (!WriteProcessMemory(proc, remote, path, path.Length, out written)) {
            VirtualFreeEx(proc, remote, UIntPtr.Zero, 0x8000); CloseHandle(proc);
            return "WriteProcessMemory 失败: " + Marshal.GetLastWin32Error();
        }

        IntPtr loadLibrary = GetProcAddress(GetModuleHandle("kernel32.dll"), "LoadLibraryW");
        if (loadLibrary == IntPtr.Zero) { CloseHandle(proc); return "找不到 LoadLibraryW"; }

        int tid;
        IntPtr thread = CreateRemoteThread(proc, IntPtr.Zero, UIntPtr.Zero, loadLibrary, remote, 0, out tid);
        if (thread == IntPtr.Zero) {
            VirtualFreeEx(proc, remote, UIntPtr.Zero, 0x8000); CloseHandle(proc);
            return "CreateRemoteThread 失败: " + Marshal.GetLastWin32Error();
        }

        WaitForSingleObject(thread, 10000);
        IntPtr exitCode;
        GetExitCodeThread(thread, out exitCode);
        VirtualFreeEx(proc, remote, UIntPtr.Zero, 0x8000);
        CloseHandle(thread);
        CloseHandle(proc);

        // 远程线程的返回值就是 LoadLibraryW 返回的模块基址，0 表示加载失败
        return exitCode == IntPtr.Zero ? "LoadLibraryW 返回 0（DLL 加载失败）"
                                        : "OK module=0x" + exitCode.ToInt64().ToString("X");
    }
}
'@
}

# ------------------------------------------------------------------ 截图工具
function Get-WindowShot {
    param([IntPtr]$Hwnd, [string]$Path)

    if (-not ('WindowShot' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class WindowShot
{
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hwnd, out RECT rect);
    // 2 = PW_RENDERFULLCONTENT，D3D 窗口用这个才能截到内容
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr hwnd, IntPtr hdc, uint flags);
}
'@
    }

    Add-Type -AssemblyName System.Drawing
    $rect = New-Object WindowShot+RECT
    if (-not [WindowShot]::GetWindowRect($Hwnd, [ref]$rect)) { throw "GetWindowRect 失败" }
    $w = $rect.Right - $rect.Left
    $h = $rect.Bottom - $rect.Top
    if ($w -le 0 -or $h -le 0) { throw "窗口尺寸无效: ${w}x${h}" }

    $bmp = New-Object System.Drawing.Bitmap $w, $h
    $gfx = [System.Drawing.Graphics]::FromImage($bmp)
    $hdc = $gfx.GetHdc()
    [void][WindowShot]::PrintWindow($Hwnd, $hdc, 2)
    $gfx.ReleaseHdc($hdc)
    $gfx.Dispose()
    $bmp.Save($Path, [System.Drawing.Imaging.ImageFormat]::Png)

    # 统计“亮像素”（ImGui 文字是浅色，测试宿主背景是深色）
    $bright = 0
    $minX = $w; $minY = $h; $maxX = 0; $maxY = 0
    for ($y = 0; $y -lt $h; $y += 2) {
        for ($x = 0; $x -lt $w; $x += 2) {
            $c = $bmp.GetPixel($x, $y)
            if ((($c.R + $c.G + $c.B) / 3) -gt 140) {
                $bright++
                if ($x -lt $minX) { $minX = $x }
                if ($y -lt $minY) { $minY = $y }
                if ($x -gt $maxX) { $maxX = $x }
                if ($y -gt $maxY) { $maxY = $y }
            }
        }
    }
    $bmp.Dispose()

    [pscustomobject]@{
        Path        = $Path
        Size        = "${w}x${h}"
        BrightPx    = $bright
        BrightBox   = if ($bright -gt 0) { "$minX,$minY - $maxX,$maxY" } else { "n/a" }
    }
}

# ------------------------------------------------------------------ 主流程
$target = $null
if ($TestHost) {
    Get-Process testhost -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Milliseconds 300
    $hostExe = Join-Path $PSScriptRoot 'build\testhost.exe'
    if (-not (Test-Path $hostExe)) { throw "找不到 testhost.exe（先跑 .\build.ps1）" }
    $target = Start-Process -FilePath $hostExe -PassThru
    Start-Sleep -Seconds 2
} else {
    $candidates = Get-Process -ErrorAction SilentlyContinue |
        Where-Object { $_.ProcessName -like "*$Process*" -and $_.MainWindowHandle -ne 0 }
    if (-not $candidates) {
        Write-Host "没找到进程 '$Process'。先把游戏启动起来再运行本脚本。" -ForegroundColor Yellow
        exit 1
    }
    $target = $candidates | Select-Object -First 1
}

Write-Host "目标进程: $($target.ProcessName) (pid $($target.Id))"
Write-Host "注入 DLL: $Dll"
$result = [RemoteInjector]::Inject($target.Id, $Dll)
Write-Host "注入结果: $result"

if ($result -notlike 'OK*') { exit 1 }

Start-Sleep -Seconds $WaitSeconds

$logPath = Join-Path $env:TEMP 'gdoverlay.log'
if (Test-Path $logPath) {
    Write-Host "`n---- gdoverlay.log ----" -ForegroundColor Cyan
    Get-Content $logPath | Select-Object -Last 25
}

if ($Snapshot) {
    $shots = Join-Path $PSScriptRoot 'shots'
    New-Item -ItemType Directory -Force -Path $shots | Out-Null
    $png = Join-Path $shots ("shot-{0}.png" -f (Get-Date -Format 'HHmmss'))
    $target.Refresh()
    $shot = Get-WindowShot -Hwnd $target.MainWindowHandle -Path $png
    Write-Host "`n---- 截图 ----" -ForegroundColor Cyan
    $shot | Format-List
}
