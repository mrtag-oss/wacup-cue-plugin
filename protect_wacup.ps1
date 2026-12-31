param(
    [ValidateSet("Menu", "Lock", "Unlock", "Status", "Restore", "SafeUpdate", "InstallTask", "RemoveTask", "GuardTick")]
    [string]$Action = "Menu",
    [ValidateSet("auto", "x86", "x64", "both")]
    [string]$Arch = "auto",
    [string]$WacupX86Dir = "C:\Program Files (x86)\WACUP",
    [string]$WacupX64Dir = "C:\Program Files\WACUP",
    [string]$InstallerPath = "",
    [string]$VaultRoot = "",
    [switch]$Force,
    [switch]$Silent,
    [switch]$NoElevate,
    [switch]$Lock,
    [switch]$Unlock,
    [switch]$Status,
    [switch]$Restore,
    [switch]$InstallTask,
    [switch]$RemoveTask
)

$ErrorActionPreference = "Stop"
$ScriptSelf = $MyInvocation.MyCommand.Path
$Root = Split-Path -Parent $ScriptSelf
. (Join-Path $Root "wacup_guard_common.ps1")

if (-not $VaultRoot) {
    $VaultRoot = Join-Path $env:ProgramData "WACUP_PluginGuard"
}

# Allow convenient switch aliases (-Lock, -Unlock, -Status, -Restore, -InstallTask, -RemoveTask)
if ($Lock)        { $Action = "Lock" }
elseif ($Unlock)  { $Action = "Unlock" }
elseif ($Status)  { $Action = "Status" }
elseif ($Restore) { $Action = "Restore" }
elseif ($InstallTask) { $Action = "InstallTask" }
elseif ($RemoveTask)  { $Action = "RemoveTask" }
elseif ($InstallerPath -and ($Action -eq "Menu")) { $Action = "SafeUpdate" }

$TaskName = "WACUP_Plugin_Guard"

function Write-GuardLog([string]$Message) {
    if (-not $Silent) { Write-Host $Message }
    try {
        New-Item -ItemType Directory -Force -Path $VaultRoot | Out-Null
        $ts = (Get-Date).ToString("yyyy-MM-dd HH:mm:ss")
        Add-Content -Path (Join-Path $VaultRoot "guard.log") -Value "[$ts] $Message" -Encoding UTF8
    } catch {}
}

function Invoke-SelfElevate([string]$TargetAction) {
    if ($NoElevate -or (Test-WacupIsAdmin)) { return }
    Write-Host "Administrator privileges are required for '$TargetAction'. Requesting UAC elevation..."
    $argList = @(
        "-NoProfile", "-ExecutionPolicy", "Bypass",
        "-File", "`"$ScriptSelf`"",
        "-Action", $TargetAction,
        "-Arch", $Arch,
        "-WacupX86Dir", "`"$WacupX86Dir`"",
        "-WacupX64Dir", "`"$WacupX64Dir`"",
        "-VaultRoot", "`"$VaultRoot`""
    )
    if ($InstallerPath) { $argList += @("-InstallerPath", "`"$InstallerPath`"") }
    if ($Force) { $argList += "-Force" }
    if ($Silent) { $argList += "-Silent" }
    $proc = Start-Process powershell.exe -Verb RunAs -WorkingDirectory $Root -ArgumentList $argList -Wait -PassThru
    exit $proc.ExitCode
}

function Get-ActiveTargets {
    $targets = @()
    $doX86 = ($Arch -eq "x86" -or $Arch -eq "both" -or ($Arch -eq "auto" -and (Test-Path -LiteralPath (Join-Path $WacupX86Dir "Plugins"))))
    $doX64 = ($Arch -eq "x64" -or $Arch -eq "both" -or ($Arch -eq "auto" -and (Test-Path -LiteralPath (Join-Path $WacupX64Dir "Plugins"))))
    if ($doX86) { $targets += [PSCustomObject]@{ Arch = "x86"; Dir = $WacupX86Dir } }
    if ($doX64) { $targets += [PSCustomObject]@{ Arch = "x64"; Dir = $WacupX64Dir } }
    return $targets
}

function Resolve-GoldenSource([string]$TargetArch, [string]$Name) {
    $repoSrc = Join-Path $Root "build\$TargetArch\$Name"
    if (Test-Path -LiteralPath $repoSrc) { return $repoSrc }
    $vaultSrc = Join-Path (Join-Path $VaultRoot $TargetArch) $Name
    if (Test-Path -LiteralPath $vaultSrc) { return $vaultSrc }
    return $null
}

function Test-X64LoaderAbiHealth([string]$WacupDir) {
    $winampDll = Join-Path $WacupDir "Winamp.dll"
    if (-not (Test-Path -LiteralPath $winampDll)) {
        return [PSCustomObject]@{ Ok = $false; Detail = "Winamp.dll not found" }
    }
    $tester = Join-Path $Root "build\x64\test_x64_loader.exe"
    if (-not (Test-Path -LiteralPath $tester)) {
        return [PSCustomObject]@{ Ok = $true; Detail = "test_x64_loader.exe not present (skipped)" }
    }
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    Push-Location -LiteralPath $Root
    try {
        $out = & $tester $winampDll 2>&1
        $rc = $LASTEXITCODE
        $resolvedLine = ($out | Where-Object { $_ -like "*Resolved:*" } | Select-Object -First 1)
        if ($rc -eq 0) {
            return [PSCustomObject]@{ Ok = $true; Detail = if ($resolvedLine) { $resolvedLine.ToString().Trim() } else { "PASS" } }
        }
        return [PSCustomObject]@{ Ok = $false; Detail = "test_x64_loader failed (rc=$rc): $($out -join ' ')" }
    } catch {
        return [PSCustomObject]@{ Ok = $false; Detail = $_.Exception.Message }
    } finally {
        Pop-Location
        $ErrorActionPreference = $prevEap
    }
}

function Test-NdeAbiCompatible([string]$StockNdePath, [string]$OurNdePath) {
    $stockExp = Get-PeExportSummary -Path $StockNdePath
    $ourExp = Get-PeExportSummary -Path $OurNdePath
    if (-not $stockExp -or -not $ourExp) {
        return [PSCustomObject]@{ Ok = $true; Detail = "PE summary unavailable" }
    }
    # Stock WACUP nde.dll should not export any ordinal or more names than our SQLite bridge provides.
    $missingOrds = @()
    if ($stockExp.ActiveOrdinals -and $ourExp.ActiveOrdinals) {
        $ourSet = @{}
        foreach ($o in $ourExp.ActiveOrdinals) { $ourSet[$o] = $true }
        foreach ($o in $stockExp.ActiveOrdinals) {
            if (-not $ourSet.ContainsKey($o)) { $missingOrds += "@$o" }
        }
    }
    if ($stockExp.Arch -ne $ourExp.Arch) {
        return [PSCustomObject]@{
            Ok = $false
            Detail = "NEW WACUP nde.dll architecture mismatch (stock=$($stockExp.Arch) vs bridge=$($ourExp.Arch))."
        }
    }
    if ($missingOrds.Count -gt 0 -or
        $stockExp.NumberOfFunctions -gt $ourExp.NumberOfFunctions -or
        $stockExp.NumberOfNames -gt $ourExp.NumberOfNames) {
        $extraInfo = if ($missingOrds.Count -gt 0) { " Missing ordinals: $($missingOrds -join ', ')." } else { "" }
        return [PSCustomObject]@{
            Ok = $false
            Detail = "NEW WACUP nde.dll has incompatible exports (stock=$($stockExp.ActiveOrdinals.Count) active / $($stockExp.NumberOfFunctions)f / $($stockExp.NumberOfNames)n vs bridge=$($ourExp.ActiveOrdinals.Count) active / $($ourExp.NumberOfFunctions)f / $($ourExp.NumberOfNames)n).$extraInfo Rebuild nde.dll before overwriting."
        }
    }
    $bridgeStride = if ($ourExp.Arch -eq "x64") { 0xF0 } else { 0x80 }
    if ($stockExp.ItemRecordStride -gt 0 -and $stockExp.ItemRecordStride -ne $bridgeStride) {
        return [PSCustomObject]@{
            Ok = $false
            Detail = ("NEW WACUP nde.dll itemRecordW stride mismatch (stock=0x{0:X} vs bridge=0x{1:X}). Rebuild nde.dll & plugins before overwriting." -f $stockExp.ItemRecordStride, $bridgeStride)
        }
    }
    $recInfo = if ($stockExp.ItemRecordStride -gt 0) { ", rec=0x{0:X}" -f $stockExp.ItemRecordStride } else { "" }
    return [PSCustomObject]@{
        Ok = $true
        Detail = "ABI OK (stock=$($stockExp.ActiveOrdinals.Count) active / $($stockExp.NumberOfNames)n, bridge=$($ourExp.ActiveOrdinals.Count) active / $($ourExp.NumberOfNames)n$recInfo)"
    }
}

function Show-ProtectionStatus {
    $targets = Get-ActiveTargets
    if ($targets.Count -eq 0) {
        Write-Host "No WACUP installations found in '$WacupX86Dir' or '$WacupX64Dir'."
        return
    }

    foreach ($t in $targets) {
        Write-Host ""
        Write-Host "==================== WACUP [$($t.Arch)] ($($t.Dir)) ===================="
        $winampDll = Join-Path $t.Dir "Winamp.dll"
        if (Test-Path -LiteralPath $winampDll) {
            $wv = (Get-Item -LiteralPath $winampDll).VersionInfo.FileVersion
            Write-Host "  Core Winamp.dll : v$wv"
        }

        $specs = Get-WacupProtectedSpec -TargetArch $t.Arch
        foreach ($sp in $specs) {
            $dst = Join-Path $t.Dir $sp.RelDst
            $src = Resolve-GoldenSource -TargetArch $t.Arch -Name $sp.Name
            if (-not (Test-Path -LiteralPath $dst)) {
                Write-Host ("  {0,-26} : MISSING" -f $sp.RelDst) -ForegroundColor Yellow
                continue
            }

            $locked = Test-WacupFileLocked -Path $dst
            $lockTag = if ($locked) { "LOCKED  " } else { "UNLOCKED" }

            $state = "INSTALLED"
            $color = "Green"
            if ($sp.Kind -eq "Nde" -and (-not (Test-IsOurSqliteNde -Path $dst))) {
                $state = "OVERWRITTEN BY STOCK WACUP!"
                $color = "Red"
            } elseif ($sp.Kind -eq "Loader" -and (-not (Test-IsOurX64Loader -Path $dst))) {
                $state = "OVERWRITTEN BY STOCK WACUP!"
                $color = "Red"
            } elseif ($src) {
                $hSrc = (Get-FileHash -LiteralPath $src -Algorithm SHA256).Hash
                $hDst = (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash
                if ($hSrc -eq $hDst) {
                    $state = "OK (matches latest build)"
                    $color = if ($locked) { "Green" } else { "Cyan" }
                } else {
                    $state = "OUTDATED (differs from latest build)"
                    $color = "Yellow"
                }
            }
            Write-Host ("  {0,-26} : [{1}] {2}" -f $sp.RelDst, $lockTag, $state) -ForegroundColor $color
        }

        if ($t.Arch -eq "x86") {
            foreach ($legacy in @("in_midi.dll", "in_tak.dll")) {
                $lp = Join-Path (Join-Path $t.Dir "Plugins") $legacy
                if (Test-Path -LiteralPath $lp) {
                    Write-Host ("  Legacy conflict            : Plugins\$legacy is PRESENT (re-enabled by update?)" ) -ForegroundColor Yellow
                }
            }
        }
        if ($t.Arch -eq "x64") {
            $abi = Test-X64LoaderAbiHealth -WacupDir $t.Dir
            $col = if ($abi.Ok) { "Green" } else { "Red" }
            Write-Host ("  x64 Loader Winamp.dll ABI  : {0}" -f $abi.Detail) -ForegroundColor $col
        }
    }

    Write-Host ""
    $taskRc = 1
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $null = & schtasks.exe /Query /TN $TaskName 2>&1
        $taskRc = $LASTEXITCODE
    } catch {
        $taskRc = 1
    } finally {
        $ErrorActionPreference = $prevEap
    }
    if ($taskRc -eq 0) {
        Write-Host "  Scheduled Auto-Guard Task  : INSTALLED ($TaskName)" -ForegroundColor Green
    } else {
        Write-Host "  Scheduled Auto-Guard Task  : Not installed (optional: .\protect_wacup.bat -InstallTask)" -ForegroundColor Gray
    }
    Write-Host "  Golden Backup Vault        : $VaultRoot"
}

function Invoke-LockAll {
    $targets = Get-ActiveTargets
    if ($targets.Count -eq 0) {
        throw "No WACUP installations found."
    }

    $manifest = [ordered]@{
        updated_utc = (Get-Date).ToUniversalTime().ToString("o")
        protected = $true
        files = @()
    }

    foreach ($t in $targets) {
        Write-GuardLog "[$($t.Arch)] Enabling NTFS overwrite protection in $($t.Dir)..."
        $specs = Get-WacupProtectedSpec -TargetArch $t.Arch
        foreach ($sp in $specs) {
            $dst = Join-Path $t.Dir $sp.RelDst
            if (-not (Test-Path -LiteralPath $dst)) {
                Write-GuardLog "  [$($t.Arch)] Skip (not installed): $($sp.RelDst)"
                continue
            }
            if ($sp.Kind -eq "Nde" -and (-not (Test-IsOurSqliteNde -Path $dst))) {
                Write-Warning "  [$($t.Arch)] $($sp.RelDst) is STOCK WACUP nde.dll! Refusing to lock stock nde.dll. Run -Restore or install_nde.bat first."
                continue
            }
            if ($sp.Kind -eq "Loader" -and (-not (Test-IsOurX64Loader -Path $dst))) {
                Write-Warning "  [$($t.Arch)] $($sp.RelDst) is STOCK WACUP gen_bigclock! Refusing to lock stock copy. Run -Restore or install_x64_loader.bat first."
                continue
            }

            $hash = (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash
            Save-WacupVaultCopy -TargetArch $t.Arch -Name $sp.Name -SourcePath $dst -VaultRoot $VaultRoot
            $ok = Lock-WacupFile -Path $dst
            if (-not $ok) {
                throw "[$($t.Arch)] Lock verification failed for $dst"
            }
            $manifest.files += [PSCustomObject]@{
                arch = $t.Arch
                name = $sp.Name
                rel = $sp.RelDst
                sha256 = $hash
            }
            Write-GuardLog "  [$($t.Arch)] LOCKED + backed up: $($sp.RelDst) (SHA256=$($hash.Substring(0,12))...)"
        }
    }

    try {
        New-Item -ItemType Directory -Force -Path $VaultRoot | Out-Null
        $manifest | ConvertTo-Json -Depth 4 | Set-Content -Path (Join-Path $VaultRoot "manifest.json") -Encoding UTF8
    } catch {}
    Write-GuardLog "Overwrite protection is ACTIVE. WACUP updates cannot silently overwrite protected DLLs."
}

function Invoke-UnlockAll {
    $targets = Get-ActiveTargets
    foreach ($t in $targets) {
        Write-GuardLog "[$($t.Arch)] Unlocking protected files in $($t.Dir)..."
        $specs = Get-WacupProtectedSpec -TargetArch $t.Arch
        foreach ($sp in $specs) {
            $dst = Join-Path $t.Dir $sp.RelDst
            if (-not (Test-Path -LiteralPath $dst)) { continue }
            if (Test-WacupFileLocked -Path $dst) {
                [void](Unlock-WacupFile -Path $dst)
                Write-GuardLog "  [$($t.Arch)] UNLOCKED: $($sp.RelDst)"
            } else {
                Write-GuardLog "  [$($t.Arch)] Already unlocked: $($sp.RelDst)"
            }
        }
    }
    try {
        $mfPath = Join-Path $VaultRoot "manifest.json"
        if (Test-Path -LiteralPath $mfPath) {
            $mf = Get-Content -Raw -LiteralPath $mfPath | ConvertFrom-Json
            $mf.protected = $false
            $mf | ConvertTo-Json -Depth 4 | Set-Content -Path $mfPath -Encoding UTF8
        }
    } catch {}
}

function Invoke-RestoreAll([switch]$RelockAfter) {
    $running = Get-Process -Name wacup, winamp -ErrorAction SilentlyContinue
    if ($running) {
        if ($Silent) {
            Write-GuardLog "GuardTick skipped: WACUP is currently running."
            return
        }
        throw "WACUP is currently running. Close WACUP completely before running Restore."
    }

    $targets = Get-ActiveTargets
    $repaired = 0
    $warnings = 0

    foreach ($t in $targets) {
        Write-GuardLog "[$($t.Arch)] Checking & restoring plugins in $($t.Dir)..."
        $specs = Get-WacupProtectedSpec -TargetArch $t.Arch

        foreach ($sp in $specs) {
            $dst = Join-Path $t.Dir $sp.RelDst
            $src = Resolve-GoldenSource -TargetArch $t.Arch -Name $sp.Name
            if (-not $src) {
                Write-GuardLog "  [$($t.Arch)] No golden source for $($sp.Name); skipping."
                continue
            }

            $needsRestore = $false
            $reason = ""

            if (-not (Test-Path -LiteralPath $dst)) {
                $needsRestore = $true
                $reason = "missing"
            } elseif ($sp.Kind -eq "Nde" -and (-not (Test-IsOurSqliteNde -Path $dst))) {
                $abi = Test-NdeAbiCompatible -StockNdePath $dst -OurNdePath $src
                if (-not $abi.Ok -and (-not $Force)) {
                    Write-GuardLog "  [$($t.Arch)] WARNING: $($abi.Detail)"
                    $warnings++
                    continue
                }
                # Archive the new stock WACUP nde.dll as nde.orig.dll so rollback always reflects latest WACUP!
                $origBak = Join-Path $t.Dir "nde.orig.dll"
                if (Test-WacupFileLocked -Path $origBak) { [void](Unlock-WacupFile -Path $origBak) }
                Copy-Item -Force -LiteralPath $dst -Destination $origBak
                Write-GuardLog "  [$($t.Arch)] Archived new stock nde.dll -> nde.orig.dll ($($abi.Detail))"
                $needsRestore = $true
                $reason = "overwritten by stock WACUP nde.dll"
            } elseif ($sp.Kind -eq "Loader" -and (-not (Test-IsOurX64Loader -Path $dst))) {
                $abi = Test-X64LoaderAbiHealth -WacupDir $t.Dir
                if (-not $abi.Ok -and (-not $Force)) {
                    Write-GuardLog "  [$($t.Arch)] WARNING: x64 loader ABI check FAILED on updated Winamp.dll ($($abi.Detail)). Refusing to restore gen_bigclock2.dll."
                    $warnings++
                    continue
                }
                Write-GuardLog "  [$($t.Arch)] x64 loader Winamp.dll ABI verified: $($abi.Detail)"
                $needsRestore = $true
                $reason = "overwritten by stock WACUP gen_bigclock"
            } else {
                $hSrc = (Get-FileHash -LiteralPath $src -Algorithm SHA256).Hash
                $hDst = (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash
                if ($hSrc -ne $hDst) {
                    $needsRestore = $true
                    $reason = "outdated / modified"
                }
            }

            if ($needsRestore) {
                $hNew = Copy-WacupProtectedFile -Source $src -Destination $dst -ForceRelock:$RelockAfter
                Save-WacupVaultCopy -TargetArch $t.Arch -Name $sp.Name -SourcePath $src -VaultRoot $VaultRoot
                Write-GuardLog "  [$($t.Arch)] RESTORED $($sp.RelDst) ($reason, SHA256=$($hNew.Substring(0,12))...)"
                $repaired++
            } elseif ($RelockAfter -and (-not (Test-WacupFileLocked -Path $dst))) {
                [void](Lock-WacupFile -Path $dst)
                Write-GuardLog "  [$($t.Arch)] RE-LOCKED $($sp.RelDst)"
            }
        }

        # Re-disable legacy x86 plugins if a WACUP update recreated them alongside our replacements
        if ($t.Arch -eq "x86") {
            $pDir = Join-Path $t.Dir "Plugins"
            $legacyPairs = @(
                @("in_midisynth.dll", "in_midi.dll"),
                @("in_takdeco.dll",   "in_tak.dll")
            )
            foreach ($pair in $legacyPairs) {
                $ours = Join-Path $pDir $pair[0]
                $leg  = Join-Path $pDir $pair[1]
                $off  = Join-Path $pDir ($pair[1] + ".off")
                if ((Test-Path -LiteralPath $ours) -and (Test-Path -LiteralPath $leg)) {
                    if (-not (Test-Path -LiteralPath $off)) {
                        Move-Item -Force -LiteralPath $leg -Destination $off
                        Write-GuardLog "  [x86] Re-disabled recreated legacy $($pair[1]) -> $($pair[1]).off"
                    } else {
                        Remove-Item -Force -LiteralPath $leg
                        Write-GuardLog "  [x86] Removed recreated legacy $($pair[1]) (backup kept in $($pair[1]).off)"
                    }
                    $repaired++
                }
            }
        }
    }

    Write-GuardLog "Restore complete: repaired=$repaired, warnings=$warnings."
}

function Invoke-SafeUpdate {
    if (-not $InstallerPath -or (-not (Test-Path -LiteralPath $InstallerPath))) {
        throw "WACUP installer not found: '$InstallerPath'. Pass -InstallerPath <path_to_WACUP_installer.exe> or drag-and-drop the installer onto protect_wacup.bat."
    }
    $running = Get-Process -Name wacup, winamp -ErrorAction SilentlyContinue
    if ($running) {
        throw "WACUP is currently running. Please close WACUP completely before running SafeUpdate."
    }

    Write-GuardLog "=== SAFE WACUP UPDATE: $InstallerPath ==="
    Write-Host "1/3 Temporarily unlocking protected plugin files so WACUP installer completes cleanly..."
    Invoke-UnlockAll

    Write-Host ""
    Write-Host "2/3 Launching WACUP installer..."
    Write-Host "    IMPORTANT: Uncheck 'Run WACUP' at the end of the installer so SQLite nde.dll & x64 loader are restored BEFORE WACUP launches!" -ForegroundColor Yellow
    $p = Start-Process -FilePath $InstallerPath -Wait -PassThru
    Write-GuardLog "WACUP installer exited with code $($p.ExitCode)."

    # If the user forgot to uncheck 'Run WACUP', stop it gently before restoring nde.dll
    $started = Get-Process -Name wacup, winamp -ErrorAction SilentlyContinue
    if ($started) {
        Write-Warning "WACUP launched after installer finished. Waiting 2s and requesting close so protected plugins can be restored..."
        foreach ($proc in $started) {
            try { [void]$proc.CloseMainWindow() } catch {}
        }
        Start-Sleep -Seconds 2
        $still = Get-Process -Name wacup, winamp -ErrorAction SilentlyContinue
        if ($still) {
            Write-Warning "Please close WACUP now and press Enter to finish restoring plugins..."
            Read-Host | Out-Null
        }
    }

    Write-Host ""
    Write-Host "3/3 Verifying ABI, archiving new stock nde.dll, restoring plugins, and re-locking..."
    Invoke-RestoreAll -RelockAfter
    Write-GuardLog "=== SAFE WACUP UPDATE COMPLETE ==="
}

function Install-GuardScheduledTask {
    $taskCmd = "powershell.exe -NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File `"$ScriptSelf`" -Action GuardTick -Silent"
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $out = & schtasks.exe /Create /F /TN $TaskName /SC ONLOGON /RL HIGHEST /TR $taskCmd 2>&1
        $rc = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEap
    }
    if ($rc -ne 0) {
        throw "Failed to register scheduled task '$TaskName': $($out -join ' ')"
    }
    Write-GuardLog "Registered elevated Logon Auto-Guard scheduled task '$TaskName'."
    Write-GuardLog "At every Windows logon (when WACUP is closed), it verifies nde.dll / gen_bigclock2.dll / plugins and re-locks if needed."
}

function Remove-GuardScheduledTask {
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $null = & schtasks.exe /Delete /F /TN $TaskName 2>&1
        $rc = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEap
    }
    if ($rc -eq 0) {
        Write-GuardLog "Removed scheduled task '$TaskName'."
    } else {
        Write-GuardLog "Scheduled task '$TaskName' was not installed."
    }
}

# ---- Dispatch ----

if ($Action -eq "Status") {
    Show-ProtectionStatus
    exit 0
}

if ($Action -eq "Menu") {
    Show-ProtectionStatus
    Write-Host ""
    Write-Host "Choose action:"
    Write-Host "  [1] Enable overwrite protection (Lock + Vault backup)"
    Write-Host "  [2] Verify & Restore after WACUP update (check ABI + restore + re-lock)"
    Write-Host "  [3] Disable overwrite protection (Unlock all files)"
    Write-Host "  [4] Install Logon Auto-Guard scheduled task"
    Write-Host "  [5] Remove Logon Auto-Guard scheduled task"
    Write-Host "  [0] Exit"
    $choice = Read-Host "Select (0-5)"
    switch ($choice) {
        "1" { $Action = "Lock" }
        "2" { $Action = "Restore" }
        "3" { $Action = "Unlock" }
        "4" { $Action = "InstallTask" }
        "5" { $Action = "RemoveTask" }
        default { exit 0 }
    }
}

if ($Action -in @("Lock", "Unlock", "Restore", "SafeUpdate", "InstallTask", "RemoveTask", "GuardTick")) {
    Invoke-SelfElevate -TargetAction $Action
}

switch ($Action) {
    "Lock"        { Invoke-LockAll }
    "Unlock"      { Invoke-UnlockAll }
    "Restore"     { Invoke-RestoreAll -RelockAfter }
    "GuardTick"   { Invoke-RestoreAll -RelockAfter }
    "SafeUpdate"  { Invoke-SafeUpdate }
    "InstallTask" { Invoke-LockAll; Install-GuardScheduledTask }
    "RemoveTask"  { Remove-GuardScheduledTask }
}
