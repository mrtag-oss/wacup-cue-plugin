param(
    [ValidateSet("auto", "x86", "x64", "both")]
    [string]$Arch = "auto",
    [string]$WacupX86Dir = "C:\Program Files (x86)\WACUP",
    [string]$WacupX64Dir = "C:\Program Files\WACUP",
    [switch]$KeepLegacyInMidi,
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
    if ($KeepLegacyInMidi) { $argList += "-KeepLegacyInMidi" }
    if ($Uninstall) { $argList += "-Uninstall" }
    $proc = Start-Process powershell.exe -Verb RunAs -ArgumentList $argList -Wait -PassThru
    exit $proc.ExitCode
}

$running = Get-Process -Name wacup, winamp -ErrorAction SilentlyContinue
if ($running) {
    Write-Warning "WACUP is currently running. Please close WACUP before installing/updating in_midisynth.dll."
}

function Install-MidiTarget([string]$TargetArch, [string]$WacupDir) {
    $PluginsDir = Join-Path $WacupDir "Plugins"
    if (-not (Test-Path $PluginsDir)) {
        Write-Host "[$TargetArch] Skipped (not found: $PluginsDir)"
        return
    }

    $DstDll = Join-Path $PluginsDir "in_midisynth.dll"
    $LegacyMidi = Join-Path $PluginsDir "in_midi.dll"
    $LegacyOff = Join-Path $PluginsDir "in_midi.dll.off"

    if ($Uninstall) {
        if (Test-Path $DstDll) {
            Remove-Item -Force $DstDll
            Write-Host "[$TargetArch] Removed: $DstDll"
        } else {
            Write-Host "[$TargetArch] Not installed: $DstDll"
        }
        if ($TargetArch -eq "x86" -and (Test-Path $LegacyOff) -and (-not (Test-Path $LegacyMidi))) {
            Move-Item -Force $LegacyOff $LegacyMidi
            Write-Host "[$TargetArch] Restored legacy plugin: $LegacyMidi"
        }
        return
    }

    $SrcDll = Join-Path $Root "build\$TargetArch\in_midisynth.dll"
    if (-not (Test-Path $SrcDll)) {
        throw "[$TargetArch] Built plugin not found: $SrcDll. Run .\build_midi.ps1 first."
    }

    Copy-Item -Force $SrcDll $DstDll
    $srcHash = (Get-FileHash $SrcDll -Algorithm SHA256).Hash
    $dstHash = (Get-FileHash $DstDll -Algorithm SHA256).Hash
    if ($srcHash -ne $dstHash) {
        throw "[$TargetArch] Hash mismatch after copy!"
    }
    Write-Host "[$TargetArch] Installed: $DstDll"
    Write-Host "[$TargetArch] SHA256: $dstHash"

    if ($TargetArch -eq "x86" -and (-not $KeepLegacyInMidi) -and (Test-Path $LegacyMidi)) {
        if (-not (Test-Path $LegacyOff)) {
            Move-Item -Force $LegacyMidi $LegacyOff
            Write-Host "[$TargetArch] Disabled legacy in_midi.dll -> in_midi.dll.off (restore with: .\install_midi.bat -Uninstall)"
        } else {
            Remove-Item -Force $LegacyMidi
            Write-Host "[$TargetArch] Removed updated legacy in_midi.dll (backup preserved in in_midi.dll.off)"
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
            Write-Warning "[x64] WACUP x64 3rd-Party Plug-in Loader (gen_bigclock2.dll) is not installed or was overwritten by a WACUP update. Run .\install_x64_loader.bat so 64-bit WACUP loads in_midisynth.dll."
        }
    }
}

$doX86 = ($Arch -eq "x86" -or $Arch -eq "both" -or ($Arch -eq "auto" -and (Test-Path (Join-Path $WacupX86Dir "Plugins"))))
$doX64 = ($Arch -eq "x64" -or $Arch -eq "both" -or ($Arch -eq "auto" -and (Test-Path (Join-Path $WacupX64Dir "Plugins"))))

if (-not $doX86 -and -not $doX64) {
    throw "No WACUP installations found in '$WacupX86Dir' or '$WacupX64Dir'."
}

if ($doX86) { Install-MidiTarget "x86" $WacupX86Dir }
if ($doX64) { Install-MidiTarget "x64" $WacupX64Dir }
