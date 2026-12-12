# 把 GDIB.dll 注入到 Grim Dawn（无需管理员权限）
#
#   .\run.ps1               # 注入到正在运行的游戏
#   .\run.ps1 -Snapshot     # 注入后顺便截一张游戏窗口
param(
    [string]$Process = 'Grim Dawn',
    [string]$Dll = (Join-Path $PSScriptRoot 'build\GDIB.dll'),
    [switch]$Snapshot,
    [int]$WaitSeconds = 3
)

$ErrorActionPreference = 'Stop'
if (-not (Test-Path $Dll)) { throw "找不到 DLL: $Dll（先跑 .\build.ps1）" }

if (-not ('RemoteInjector' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class RemoteInjector
{
    [DllImport("kernel32", SetLastError = true)] static extern IntPtr OpenProcess(int access, bool inherit, int pid);
    [DllImport("kernel32", SetLastError = true)] static extern IntPtr VirtualAllocEx(IntPtr proc, IntPtr addr, UIntPtr size, int type, int protect);
    [DllImport("kernel32", SetLastError = true)] static extern bool VirtualFreeEx(IntPtr proc, IntPtr addr, UIntPtr size, int type);
    [DllImport("kernel32", SetLastError = true)] static extern bool WriteProcessMemory(IntPtr proc, IntPtr addr, byte[] data, int size, out int written);
    [DllImport("kernel32", SetLastError = true)] static extern IntPtr CreateRemoteThread(IntPtr proc, IntPtr attr, UIntPtr stack, IntPtr start, IntPtr param, int flags, out int tid);
    [DllImport("kernel32", SetLastError = true)] static extern bool GetExitCodeThread(IntPtr thread, out IntPtr exitCode);
    [DllImport("kernel32", SetLastError = true)] static extern uint WaitForSingleObject(IntPtr handle, uint ms);
    [DllImport("kernel32", SetLastError = true)] static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32", CharSet = CharSet.Ansi, SetLastError = true)] static extern IntPtr GetModuleHandle(string name);
    [DllImport("kernel32", CharSet = CharSet.Ansi, SetLastError = true)] static extern IntPtr GetProcAddress(IntPtr module, string name);

    public static string Inject(int pid, string dllPath)
    {
        const int ACCESS = 0x0002 | 0x0008 | 0x0010 | 0x0020 | 0x0400;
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
        CloseHandle(thread); CloseHandle(proc);
        return exitCode == IntPtr.Zero ? "LoadLibraryW 返回 0（DLL 加载失败）"
                                        : "OK module=0x" + exitCode.ToInt64().ToString("X");
    }
}
'@
}

$target = Get-Process -ErrorAction SilentlyContinue |
    Where-Object {
        $_.ProcessName -like "*$Process*" -and $_.MainWindowHandle -ne 0 -and
        $_.Path -match '[\\/]x64[\\/]Grim Dawn\.exe$'
    } |
    Select-Object -First 1
if (-not $target) {
    Write-Host '没找到运行中的 x64\Grim Dawn.exe，请从 Steam 启动 Windows 64 位游戏。' -ForegroundColor Yellow
    exit 1
}

Write-Host "目标进程: $($target.ProcessName) (pid $($target.Id))"
try {
    $loadedOld = $target.Modules | Where-Object { $_.ModuleName -ieq 'GDIA.dll' }
    if ($loadedOld) {
        Write-Host "拒绝注入：目标进程已加载旧版 GDIA.dll，请退出游戏并卸载旧版后再试。" -ForegroundColor Red
        exit 1
    }
} catch {}
$result = [RemoteInjector]::Inject($target.Id, $Dll)
Write-Host "注入结果: $result"
if ($result -notlike 'OK*') { exit 1 }

Start-Sleep -Seconds $WaitSeconds
$logPath = Join-Path $env:TEMP 'gdib.log'
if (Test-Path $logPath) {
    Write-Host "`n---- gdib.log ----" -ForegroundColor Cyan
    Get-Content $logPath | Select-Object -Last 15
}

if ($Snapshot) {
    Add-Type -AssemblyName System.Drawing
    Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
public static class GdiaShot {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L,T,R,B; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
}
'@
    $hwnd = $target.MainWindowHandle
    $r = New-Object GdiaShot+RECT
    [void][GdiaShot]::GetWindowRect($hwnd, [ref]$r)
    $w = $r.R - $r.L; $h = $r.B - $r.T
    if ($w -gt 0 -and $h -gt 0) {
        $bmp = New-Object System.Drawing.Bitmap $w, $h
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $hdc = $g.GetHdc(); [void][GdiaShot]::PrintWindow($hwnd, $hdc, 2); $g.ReleaseHdc($hdc); $g.Dispose()
        $shots = Join-Path $PSScriptRoot 'shots'
        New-Item -ItemType Directory -Force -Path $shots | Out-Null
        $png = Join-Path $shots ("shot-{0}.png" -f (Get-Date -Format 'HHmmss'))
        $bmp.Save($png, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
        Write-Host "截图: $png"
    }
}
