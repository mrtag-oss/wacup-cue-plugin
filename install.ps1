param(
    [ValidateSet("auto", "x86", "x64", "both")]
    [string]$Arch = "auto",
    [string]$WacupX86Dir = "C:\Program Files (x86)\WACUP",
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
        "-Arch", $Arch,
        "-WacupX86Dir", "`"$WacupX86Dir`"",
        "-WacupX64Dir", "`"$WacupX64Dir`""
    )
    if ($Uninstall) { $argList += "-Uninstall" }
    $proc = Start-Process powershell.exe -Verb RunAs -ArgumentList $argList -Wait -PassThru
    exit $proc.ExitCode
}

$running = Get-Process -Name wacup, winamp -ErrorAction SilentlyContinue
if ($running) {
    Write-Warning "WACUP is currently running. Please close WACUP before installing/updating the plugin."
}

function Install-Target([string]$TargetArch, [string]$WacupDir) {
    $PluginsDir = Join-Path $WacupDir "Plugins"
    if (-not (Test-Path $PluginsDir)) {
        Write-Host "[$TargetArch] Skipped (not found: $PluginsDir)"
        return
    }
    $DstDll = Join-Path $PluginsDir "in_cuesheet.dll"

    if ($Uninstall) {
        if (Test-Path $DstDll) {
            Remove-Item -Force $DstDll
            Write-Host "[$TargetArch] Removed: $DstDll"
        } else {
            Write-Host "[$TargetArch] Not installed at: $DstDll"
        }
        return
    }

    $SrcDll = Join-Path $Root "build\$TargetArch\in_cuesheet.dll"
    if (-not (Test-Path $SrcDll)) {
        throw "Built $TargetArch plugin not found: $SrcDll. Run .\build.ps1 first."
    }

    Copy-Item -Force $SrcDll $DstDll
    $srcHash = (Get-FileHash $SrcDll -Algorithm SHA256).Hash
    $dstHash = (Get-FileHash $DstDll -Algorithm SHA256).Hash
    if ($srcHash -ne $dstHash) {
        throw "[$TargetArch] Hash mismatch after copy!"
    }
    Write-Host "[$TargetArch] Installed: $DstDll"
    Write-Host "[$TargetArch] SHA256: $dstHash"

    $TakCandidates = @(
        (Join-Path $Root "build\$TargetArch\tak_deco_lib.dll"),
        (Join-Path $Root "third_party\tak\$TargetArch\tak_deco_lib.dll")
    )
    $TakSrc = $TakCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    if ($TakSrc) {
        $TakDst = Join-Path $PluginsDir "tak_deco_lib.dll"
        Copy-Item -Force $TakSrc $TakDst
        $takSrcHash = (Get-FileHash $TakSrc -Algorithm SHA256).Hash
        $takDstHash = (Get-FileHash $TakDst -Algorithm SHA256).Hash
        if ($takSrcHash -ne $takDstHash) {
            throw "[$TargetArch] tak_deco_lib.dll hash mismatch after copy!"
        }
        Write-Host "[$TargetArch] Installed: $TakDst"
        Write-Host "[$TargetArch] SHA256: $takDstHash"
    }
}

$doX86 = ($Arch -eq "x86" -or $Arch -eq "both" -or ($Arch -eq "auto" -and (Test-Path (Join-Path $WacupX86Dir "Plugins"))))
$doX64 = ($Arch -eq "x64" -or $Arch -eq "both" -or ($Arch -eq "auto" -and (Test-Path (Join-Path $WacupX64Dir "Plugins"))))

if ($doX86) { Install-Target "x86" $WacupX86Dir }
if ($doX64) {
    Install-Target "x64" $WacupX64Dir
    if (-not $Uninstall) {
        $LoaderDst = Join-Path (Join-Path $WacupX64Dir "Plugins") "gen_bigclock2.dll"
        if (-not (Test-Path $LoaderDst)) {
            Write-Warning "Note: WACUP x64 needs the 3rd-party plug-in loader (gen_bigclock2.dll) to load third-party x64 plug-ins. Run .\install_x64_loader.bat to install it."
        }
    }
}
