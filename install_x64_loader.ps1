param(
    [string]$WacupX64Dir = "C:\Program Files\WACUP",
    [switch]$Uninstall
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path

$isAdmin = ([Security.Principal.WindowsPrincipal] [Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)

if (-not $isAdmin) {
    Write-Host "Administrator privileges are required to write to Program Files. Requesting UAC elevation..."
    $argList = @(
        "-NoProfile", "-ExecutionPolicy", "Bypass",
        "-File", "`"$($MyInvocation.MyCommand.Path)`"",
        "-WacupX64Dir", "`"$WacupX64Dir`""
    )
    if ($Uninstall) { $argList += "-Uninstall" }
    $proc = Start-Process powershell.exe -Verb RunAs -ArgumentList $argList -Wait -PassThru
    exit $proc.ExitCode
}

$running = Get-Process -Name wacup, winamp -ErrorAction SilentlyContinue
if ($running) {
    Write-Warning "WACUP is currently running. Please close WACUP before installing/updating the x64 plug-in loader."
}

function Install-LoaderTarget([string]$WacupDir) {
    $PluginsDir = Join-Path $WacupDir "Plugins"
    if (-not (Test-Path $PluginsDir)) {
        throw "WACUP x64 Plugins directory not found: $PluginsDir"
    }

    $DstDll = Join-Path $PluginsDir "gen_bigclock2.dll"

    if ($Uninstall) {
        if (Test-Path $DstDll) {
            Remove-Item -Force $DstDll
            Write-Host "[x64] Removed: $DstDll"
        } else {
            Write-Host "[x64] Not installed at: $DstDll"
        }
        return
    }

    $SrcDll = Join-Path $Root "build\x64\gen_bigclock2.dll"
    if (-not (Test-Path $SrcDll)) {
        throw "Built x64 loader not found: $SrcDll. Run .\build_x64_loader.ps1 first."
    }

    Copy-Item -Force $SrcDll $DstDll
    $srcHash = (Get-FileHash $SrcDll -Algorithm SHA256).Hash
    $dstHash = (Get-FileHash $DstDll -Algorithm SHA256).Hash
    if ($srcHash -ne $dstHash) {
        throw "[x64] Hash mismatch after copy!"
    }
    Write-Host "[x64] Installed WACUP x64 3rd-Party Plug-in Loader: $DstDll"
    Write-Host "[x64] SHA256: $dstHash"
    Write-Host "[x64] Drop native x64 3rd-party plug-ins (in_*.dll, gen_*.dll, out_*.dll, ml_*.dll) into $PluginsDir and start WACUP."
}

Install-LoaderTarget $WacupX64Dir
