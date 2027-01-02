param(
    [ValidateSet("auto", "x86", "x64", "both")]
    [string]$Arch = "auto",
    [string]$WacupX86Dir = "C:\Program Files (x86)\WACUP",
    [string]$WacupX64Dir = "C:\Program Files\WACUP",
    [switch]$Uninstall
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
. (Join-Path $Root "wacup_guard_common.ps1")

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
    Write-Warning "WACUP is currently running. Please close WACUP before installing/updating gen_wacupfix.dll."
}

function Install-WacupFixTarget([string]$TargetArch, [string]$WacupDir) {
    $PluginsDir = Join-Path $WacupDir "Plugins"
    if (-not (Test-Path $PluginsDir)) {
        Write-Host "[$TargetArch] Skipped (not found: $PluginsDir)"
        return
    }

    $DstDll = Join-Path $PluginsDir "gen_wacupfix.dll"

    if ($Uninstall) {
        if (Remove-WacupProtectedFile -Path $DstDll) {
            Write-Host "[$TargetArch] Removed: $DstDll"
        } else {
            Write-Host "[$TargetArch] Not installed: $DstDll"
        }
        return
    }

    $SrcDll = Join-Path $Root "build\$TargetArch\gen_wacupfix.dll"
    if (-not (Test-Path $SrcDll)) {
        throw "[$TargetArch] Built plugin not found: $SrcDll. Run .\build_wacupfix.ps1 -Arch $TargetArch first."
    }

    $dstHash = Copy-WacupProtectedFile -Source $SrcDll -Destination $DstDll
    Save-WacupVaultCopy -TargetArch $TargetArch -Name "gen_wacupfix.dll" -SourcePath $SrcDll
    Write-Host "[$TargetArch] Installed: $DstDll"
    Write-Host "[$TargetArch] SHA256: $dstHash"

    if ($TargetArch -eq "x64") {
        $LoaderDll = Join-Path $PluginsDir "gen_bigclock2.dll"
        $loaderOk = $false
        if (Test-Path $LoaderDll) {
            $co = (Get-Item $LoaderDll).VersionInfo.CompanyName
            if ($co -ne "WACUP") { $loaderOk = $true }
        }
        if (-not $loaderOk) {
            Write-Warning "[x64] WACUP x64 3rd-Party Plug-in Loader (gen_bigclock2.dll) is not installed or was overwritten by a WACUP update. Run .\install_x64_loader.bat so 64-bit WACUP loads gen_wacupfix.dll."
        }
    }
}

$doX86 = ($Arch -eq "x86" -or $Arch -eq "both" -or ($Arch -eq "auto" -and (Test-Path (Join-Path $WacupX86Dir "Plugins"))))
$doX64 = ($Arch -eq "x64" -or $Arch -eq "both" -or ($Arch -eq "auto" -and (Test-Path (Join-Path $WacupX64Dir "Plugins"))))

if (-not $doX86 -and -not $doX64) {
    throw "No WACUP installations found in '$WacupX86Dir' or '$WacupX64Dir'."
}

if ($doX86) { Install-WacupFixTarget "x86" $WacupX86Dir }
if ($doX64) { Install-WacupFixTarget "x64" $WacupX64Dir }
