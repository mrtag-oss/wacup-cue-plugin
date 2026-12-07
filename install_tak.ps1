param(
    [ValidateSet("auto", "x86", "x64", "both")]
    [string]$Arch = "auto",
    [string]$WacupX86Dir = "C:\Program Files (x86)\WACUP",
    [string]$WacupX64Dir = "C:\Program Files\WACUP",
    [switch]$KeepLegacyInTak,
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
    if ($KeepLegacyInTak) { $argList += "-KeepLegacyInTak" }
    if ($Uninstall) { $argList += "-Uninstall" }
    $proc = Start-Process powershell.exe -Verb RunAs -ArgumentList $argList -Wait -PassThru
    exit $proc.ExitCode
}

$running = Get-Process -Name wacup, winamp -ErrorAction SilentlyContinue
if ($running) {
    Write-Warning "WACUP is currently running. Please close WACUP before installing/updating in_takdeco.dll."
}

function Install-TakTarget([string]$TargetArch, [string]$WacupDir) {
    $PluginsDir = Join-Path $WacupDir "Plugins"
    if (-not (Test-Path $PluginsDir)) {
        Write-Host "[$TargetArch] Skipped (not found: $PluginsDir)"
        return
    }

    $DstDll = Join-Path $PluginsDir "in_takdeco.dll"
    $DstDeco = Join-Path $PluginsDir "tak_deco_lib.dll"
    $LegacyTak = Join-Path $PluginsDir "in_tak.dll"
    $LegacyOff = Join-Path $PluginsDir "in_tak.dll.off"

    if ($Uninstall) {
        if (Test-Path $DstDll) {
            Remove-Item -Force $DstDll
            Write-Host "[$TargetArch] Removed: $DstDll"
        } else {
            Write-Host "[$TargetArch] Not installed: $DstDll"
        }
        if ($TargetArch -eq "x86" -and (Test-Path $LegacyOff) -and (-not (Test-Path $LegacyTak))) {
            Move-Item -Force $LegacyOff $LegacyTak
            Write-Host "[$TargetArch] Restored legacy plugin: $LegacyTak"
        }
        return
    }

    $SrcDll = Join-Path $Root "build\$TargetArch\in_takdeco.dll"
    $SrcDeco = Join-Path $Root "build\$TargetArch\tak_deco_lib.dll"
    if (-not (Test-Path $SrcDll)) {
        throw "[$TargetArch] Built plugin not found: $SrcDll. Run .\build_tak.ps1 first."
    }
    if (-not (Test-Path $SrcDeco)) {
        throw "[$TargetArch] tak_deco_lib.dll not found: $SrcDeco."
    }

    Copy-Item -Force $SrcDll $DstDll
    $srcHash = (Get-FileHash $SrcDll -Algorithm SHA256).Hash
    $dstHash = (Get-FileHash $DstDll -Algorithm SHA256).Hash
    if ($srcHash -ne $dstHash) {
        throw "[$TargetArch] Hash mismatch after copy of in_takdeco.dll!"
    }
    Write-Host "[$TargetArch] Installed: $DstDll"
    Write-Host "[$TargetArch] SHA256: $dstHash"

    Copy-Item -Force $SrcDeco $DstDeco
    $srcDecoHash = (Get-FileHash $SrcDeco -Algorithm SHA256).Hash
    $dstDecoHash = (Get-FileHash $DstDeco -Algorithm SHA256).Hash
    if ($srcDecoHash -ne $dstDecoHash) {
        throw "[$TargetArch] Hash mismatch after copy of tak_deco_lib.dll!"
    }
    Write-Host "[$TargetArch] Installed: $DstDeco"

    if ($TargetArch -eq "x86" -and (-not $KeepLegacyInTak) -and (Test-Path $LegacyTak)) {
        if (-not (Test-Path $LegacyOff)) {
            Move-Item -Force $LegacyTak $LegacyOff
            Write-Host "[$TargetArch] Disabled legacy ANSI in_tak.dll -> in_tak.dll.off (restore with: .\install_tak.bat -Uninstall)"
        } else {
            Remove-Item -Force $LegacyTak
            Write-Host "[$TargetArch] Removed legacy in_tak.dll (backup preserved in in_tak.dll.off)"
        }
    }

    if ($TargetArch -eq "x64") {
        $LoaderDll = Join-Path $PluginsDir "gen_bigclock2.dll"
        $loaderOk = $false
        if (Test-Path $LoaderDll) {
            $co = (Get-Item $LoaderDll).VersionInfo.CompanyName
            if ($co -ne "WACUP") { $loaderOk = $true }
        }
        if (-not $loaderOk) {
            Write-Warning "[x64] WACUP x64 3rd-Party Plug-in Loader (gen_bigclock2.dll) is not installed or was overwritten by a WACUP update. Run .\install_x64_loader.bat so 64-bit WACUP loads in_takdeco.dll."
        }
    }
}

$doX86 = ($Arch -eq "x86" -or $Arch -eq "both" -or ($Arch -eq "auto" -and (Test-Path (Join-Path $WacupX86Dir "Plugins"))))
$doX64 = ($Arch -eq "x64" -or $Arch -eq "both" -or ($Arch -eq "auto" -and (Test-Path (Join-Path $WacupX64Dir "Plugins"))))

if (-not $doX86 -and -not $doX64) {
    throw "No WACUP installations found in '$WacupX86Dir' or '$WacupX64Dir'."
}

if ($doX86) { Install-TakTarget "x86" $WacupX86Dir }
if ($doX64) { Install-TakTarget "x64" $WacupX64Dir }
