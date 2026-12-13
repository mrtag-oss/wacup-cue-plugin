param(
    [ValidateSet("auto", "x86", "x64", "both")]
    [string]$Arch = "auto",
    [string]$WacupX86Dir = "C:\Program Files (x86)\WACUP",
    [string]$WacupX64Dir = "C:\Program Files\WACUP",
    [switch]$Restore
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
. (Join-Path $Root "wacup_guard_common.ps1")

$isAdmin = ([Security.Principal.WindowsPrincipal] [Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)

if (-not $isAdmin) {
    Write-Host "Administrator privileges are required to update nde.dll in Program Files. Requesting UAC elevation..."
    $argList = @(
        "-NoProfile", "-ExecutionPolicy", "Bypass",
        "-File", "`"$($MyInvocation.MyCommand.Path)`"",
        "-Arch", $Arch,
        "-WacupX86Dir", "`"$WacupX86Dir`"",
        "-WacupX64Dir", "`"$WacupX64Dir`""
    )
    if ($Restore) { $argList += "-Restore" }
    $proc = Start-Process powershell.exe -Verb RunAs -ArgumentList $argList -Wait -PassThru
    exit $proc.ExitCode
}

$running = Get-Process -Name wacup, winamp -ErrorAction SilentlyContinue
if ($running) {
    throw "WACUP is currently running. Please close WACUP completely before replacing or restoring nde.dll."
}

function Update-Target([string]$TargetArch, [string]$WacupDir) {
    $DstDll = Join-Path $WacupDir "nde.dll"
    $BackupDll = Join-Path $WacupDir "nde.orig.dll"

    if (-not (Test-Path $WacupDir)) {
        Write-Host "[$TargetArch] Skipped (not found: $WacupDir)"
        return
    }

    if ($Restore) {
        if (-not (Test-Path $BackupDll)) {
            Write-Host "[$TargetArch] Backup not found: $BackupDll (nothing to restore)"
            return
        }
        if (Test-WacupFileLocked -Path $DstDll) { [void](Unlock-WacupFile -Path $DstDll) }
        Copy-Item -Force $BackupDll $DstDll
        $bakHash = (Get-FileHash $BackupDll -Algorithm SHA256).Hash
        $dstHash = (Get-FileHash $DstDll -Algorithm SHA256).Hash
        if ($bakHash -ne $dstHash) {
            throw "[$TargetArch] Hash mismatch after restore!"
        }
        Write-Host "[$TargetArch] Restored original nde.dll from $BackupDll"
        Write-Host "[$TargetArch] SHA256: $dstHash"
        Write-Host "[$TargetArch] Note: Any migrated .dat/.idx files have their original NDE backups saved alongside as *.nde_bak"
        return
    }

    $SrcDll = Join-Path $Root "build\$TargetArch\nde.dll"
    if (-not (Test-Path $SrcDll)) {
        throw "Built $TargetArch nde.dll not found: $SrcDll. Run .\build_nde.ps1 first."
    }

    if ((Test-Path $DstDll) -and (-not (Test-Path $BackupDll)) -and (-not (Test-IsOurSqliteNde -Path $DstDll))) {
        Copy-Item -Force $DstDll $BackupDll
        Write-Host "[$TargetArch] Backed up original nde.dll -> $BackupDll"
    }

    $dstHash = Copy-WacupProtectedFile -Source $SrcDll -Destination $DstDll
    Save-WacupVaultCopy -TargetArch $TargetArch -Name "nde.dll" -SourcePath $SrcDll
    Write-Host "[$TargetArch] Installed SQLite-backed nde.dll -> $DstDll"
    Write-Host "[$TargetArch] SHA256: $dstHash"
    Write-Host "[$TargetArch] Original nde.dll backup: $BackupDll"
    Write-Host "[$TargetArch] To roll back at any time: .\install_nde.bat -Restore"
}

$doX86 = ($Arch -eq "x86" -or $Arch -eq "both" -or ($Arch -eq "auto" -and (Test-Path (Join-Path $WacupX86Dir "nde.dll"))))
$doX64 = ($Arch -eq "x64" -or $Arch -eq "both" -or ($Arch -eq "auto" -and (Test-Path (Join-Path $WacupX64Dir "nde.dll"))))

if ($doX86) { Update-Target "x86" $WacupX86Dir }
if ($doX64) { Update-Target "x64" $WacupX64Dir }
