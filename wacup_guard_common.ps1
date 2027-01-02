# Shared NTFS overwrite-protection and PE inspection helpers for WACUP plugins.
# Compatible with Windows PowerShell 5.1 on any Windows locale (uses SID S-1-1-0).

$script:WacupGuardEveryoneSid = "S-1-1-0"
$script:WacupGuardVaultRoot = Join-Path $env:ProgramData "WACUP_PluginGuard"

function Test-WacupIsAdmin {
    return ([Security.Principal.WindowsPrincipal] [Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Test-WacupFileLocked {
    param([Parameter(Mandatory = $true)][string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { return $false }
    try {
        $acl = Get-Acl -LiteralPath $Path
        foreach ($ace in $acl.Access) {
            if ($ace.IsInherited) { continue }
            if ($ace.AccessControlType -ne [System.Security.AccessControl.AccessControlType]::Deny) { continue }
            $sidVal = $null
            try {
                $sidVal = $ace.IdentityReference.Translate([System.Security.Principal.SecurityIdentifier]).Value
            } catch {
                $sidVal = $ace.IdentityReference.Value
            }
            if ($sidVal -eq $script:WacupGuardEveryoneSid) {
                $wd = [System.Security.AccessControl.FileSystemRights]::WriteData
                if (($ace.FileSystemRights -band $wd) -eq $wd) {
                    return $true
                }
            }
        }
    } catch {
        return $false
    }
    return $false
}

function Lock-WacupFile {
    param([Parameter(Mandatory = $true)][string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { return $false }
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $out = & icacls.exe $Path /deny "*S-1-1-0:(WD,AD,WA,WEA,DE)" 2>&1
        $rc = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEap
    }
    if ($rc -ne 0) {
        throw "Failed to lock '$Path' via icacls (exit=$rc): $($out -join ' ')"
    }
    return (Test-WacupFileLocked -Path $Path)
}

function Unlock-WacupFile {
    param([Parameter(Mandatory = $true)][string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { return $true }
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $out = & icacls.exe $Path /remove:d "*S-1-1-0" 2>&1
        $rc = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEap
    }
    if ($rc -ne 0) {
        throw "Failed to unlock '$Path' via icacls (exit=$rc): $($out -join ' ')"
    }
    try {
        $item = Get-Item -LiteralPath $Path -Force -ErrorAction SilentlyContinue
        if ($item -and (($item.Attributes -band [System.IO.FileAttributes]::ReadOnly) -ne 0)) {
            $item.Attributes = $item.Attributes -band (-bnot [System.IO.FileAttributes]::ReadOnly)
        }
    } catch {}
    return (-not (Test-WacupFileLocked -Path $Path))
}

function Copy-WacupProtectedFile {
    param(
        [Parameter(Mandatory = $true)][string]$Source,
        [Parameter(Mandatory = $true)][string]$Destination,
        [switch]$ForceRelock
    )
    if (-not (Test-Path -LiteralPath $Source)) {
        throw "Source file not found: $Source"
    }
    $wasLocked = Test-WacupFileLocked -Path $Destination
    if ($wasLocked) {
        [void](Unlock-WacupFile -Path $Destination)
    }
    $dstParent = Split-Path -Parent $Destination
    if ($dstParent -and (-not (Test-Path -LiteralPath $dstParent))) {
        New-Item -ItemType Directory -Force -Path $dstParent | Out-Null
    }
    Copy-Item -Force -LiteralPath $Source -Destination $Destination
    $srcHash = (Get-FileHash -LiteralPath $Source -Algorithm SHA256).Hash
    $dstHash = (Get-FileHash -LiteralPath $Destination -Algorithm SHA256).Hash
    if ($srcHash -ne $dstHash) {
        if ($wasLocked -or $ForceRelock) { [void](Lock-WacupFile -Path $Destination) }
        throw "SHA256 mismatch after copying '$Source' -> '$Destination'"
    }
    if ($wasLocked -or $ForceRelock) {
        [void](Lock-WacupFile -Path $Destination)
    }
    return $dstHash
}

function Remove-WacupProtectedFile {
    param([Parameter(Mandatory = $true)][string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { return $false }
    if (Test-WacupFileLocked -Path $Path) {
        [void](Unlock-WacupFile -Path $Path)
    }
    Remove-Item -Force -LiteralPath $Path
    return $true
}

function Test-IsOurSqliteNde {
    param([Parameter(Mandatory = $true)][string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { return $false }
    try {
        $vi = (Get-Item -LiteralPath $Path).VersionInfo
        if ($vi.FileDescription -and ($vi.FileDescription -like "*SQLite*")) {
            return $true
        }
    } catch {}
    return $false
}

function Test-IsOurX64Loader {
    param([Parameter(Mandatory = $true)][string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { return $false }
    try {
        $vi = (Get-Item -LiteralPath $Path).VersionInfo
        if ($vi.CompanyName -eq "WACUP") { return $false }
        if ($vi.FileDescription -and ($vi.FileDescription -like "*3rd-Party*" -or $vi.FileDescription -like "*Loader*")) {
            return $true
        }
        return $true
    } catch {}
    return $false
}

# Pure PowerShell PE32 / PE32+ export directory reader (no external tools required).
function Get-PeExportSummary {
    param([Parameter(Mandatory = $true)][string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { return $null }
    try {
        $bytes = [System.IO.File]::ReadAllBytes($Path)
        if ($bytes.Length -lt 0x100) { return $null }
        if ($bytes[0] -ne 0x4D -or $bytes[1] -ne 0x5A) { return $null } # 'MZ'
        $peOff = [BitConverter]::ToInt32($bytes, 0x3C)
        if ($peOff -lt 0 -or ($peOff + 24) -gt $bytes.Length) { return $null }
        if ([BitConverter]::ToUInt32($bytes, $peOff) -ne 0x00004550) { return $null } # 'PE\0\0'

        $machine = [BitConverter]::ToUInt16($bytes, $peOff + 4)
        $numSec = [BitConverter]::ToUInt16($bytes, $peOff + 6)
        $optSize = [BitConverter]::ToUInt16($bytes, $peOff + 20)
        $optOff = $peOff + 24
        $magic = [BitConverter]::ToUInt16($bytes, $optOff)
        $is64 = ($magic -eq 0x20B)
        $ddOff = if ($is64) { $optOff + 112 } else { $optOff + 96 }
        if (($ddOff + 8) -gt $bytes.Length) { return $null }

        $expRva = [BitConverter]::ToUInt32($bytes, $ddOff)
        $expSize = [BitConverter]::ToUInt32($bytes, $ddOff + 4)
        if ($expRva -eq 0 -or $expSize -eq 0) {
            return [PSCustomObject]@{
                Arch = if ($is64) { "x64" } else { "x86" }
                Machine = $machine
                OrdinalBase = 0
                NumberOfFunctions = 0
                NumberOfNames = 0
                ActiveOrdinals = @()
            }
        }

        $secs = @()
        $secOff = $optOff + $optSize
        for ($i = 0; $i -lt $numSec; $i++) {
            $s = $secOff + ($i * 40)
            if (($s + 40) -gt $bytes.Length) { break }
            $secs += [PSCustomObject]@{
                VSize = [BitConverter]::ToUInt32($bytes, $s + 8)
                VAddr = [BitConverter]::ToUInt32($bytes, $s + 12)
                RSize = [BitConverter]::ToUInt32($bytes, $s + 16)
                RPtr  = [BitConverter]::ToUInt32($bytes, $s + 20)
            }
        }
        $rvaToOff = {
            param([uint32]$rva)
            foreach ($sc in $secs) {
                $span = [Math]::Max($sc.VSize, $sc.RSize)
                if ($rva -ge $sc.VAddr -and $rva -lt ($sc.VAddr + $span)) {
                    return [int]($sc.RPtr + ($rva - $sc.VAddr))
                }
            }
            return -1
        }

        $expFileOff = & $rvaToOff $expRva
        if ($expFileOff -lt 0 -or ($expFileOff + 40) -gt $bytes.Length) { return $null }

        $ordBase = [BitConverter]::ToUInt32($bytes, $expFileOff + 16)
        $numFuncs = [BitConverter]::ToUInt32($bytes, $expFileOff + 20)
        $numNames = [BitConverter]::ToUInt32($bytes, $expFileOff + 24)
        $funcsRva = [BitConverter]::ToUInt32($bytes, $expFileOff + 28)
        $funcsOff = & $rvaToOff $funcsRva

        $activeOrds = @()
        $itemRecStride = 0
        if ($funcsOff -ge 0) {
            for ($i = 0; $i -lt $numFuncs; $i++) {
                $pos = $funcsOff + ($i * 4)
                if (($pos + 4) -gt $bytes.Length) { break }
                $fnRva = [BitConverter]::ToUInt32($bytes, $pos)
                if ($fnRva -ne 0) {
                    $ord = [int]($ordBase + $i)
                    $activeOrds += $ord
                    if ($ord -eq 182) {
                        $cOff = & $rvaToOff $fnRva
                        if ($cOff -ge 0 -and $cOff -lt $bytes.Length) {
                            $lim = [Math]::Min($bytes.Length - $cOff, 48)
                            for ($k = 0; $k -lt $lim; $k++) {
                                $p = $cOff + $k
                                $cand = 0
                                if ($is64) {
                                    if ($k + 7 -le $lim -and $bytes[$p] -eq 0x48 -and $bytes[$p + 1] -eq 0x69 -and ($bytes[$p + 2] -eq 0xC9 -or $bytes[$p + 2] -eq 0xC1)) {
                                        $cand = [BitConverter]::ToUInt32($bytes, $p + 3)
                                    } elseif ($k + 4 -le $lim -and $bytes[$p] -eq 0x48 -and $bytes[$p + 1] -eq 0x6B -and ($bytes[$p + 2] -eq 0xC9 -or $bytes[$p + 2] -eq 0xC1) -and $bytes[$p + 3] -lt 128) {
                                        $cand = [uint32]$bytes[$p + 3]
                                    } elseif ($k + 4 -le $lim -and $bytes[$p] -eq 0x48 -and $bytes[$p + 1] -eq 0xC1 -and ($bytes[$p + 2] -eq 0xE1 -or $bytes[$p + 2] -eq 0xE0) -and $bytes[$p + 3] -ge 5 -and $bytes[$p + 3] -le 12) {
                                        $cand = [uint32](1 -shl $bytes[$p + 3])
                                    }
                                } else {
                                    if ($k + 3 -le $lim -and $bytes[$p] -eq 0xC1 -and $bytes[$p + 1] -eq 0xE0 -and $bytes[$p + 2] -ge 5 -and $bytes[$p + 2] -le 12) {
                                        $cand = [uint32](1 -shl $bytes[$p + 2])
                                    } elseif ($k + 6 -le $lim -and $bytes[$p] -eq 0x69 -and $bytes[$p + 1] -eq 0xC0) {
                                        $cand = [BitConverter]::ToUInt32($bytes, $p + 2)
                                    } elseif ($k + 8 -le $lim -and $bytes[$p] -eq 0x69 -and $bytes[$p + 1] -eq 0x44 -and $bytes[$p + 2] -eq 0x24 -and $bytes[$p + 3] -eq 0x04) {
                                        $cand = [BitConverter]::ToUInt32($bytes, $p + 4)
                                    } elseif ($k + 3 -le $lim -and $bytes[$p] -eq 0x6B -and $bytes[$p + 1] -eq 0xC0 -and $bytes[$p + 2] -lt 128) {
                                        $cand = [uint32]$bytes[$p + 2]
                                    } elseif ($k + 5 -le $lim -and $bytes[$p] -eq 0x6B -and $bytes[$p + 1] -eq 0x44 -and $bytes[$p + 2] -eq 0x24 -and $bytes[$p + 3] -eq 0x04 -and $bytes[$p + 4] -lt 128) {
                                        $cand = [uint32]$bytes[$p + 4]
                                    }
                                }
                                if ($cand -ge 64 -and $cand -le 4096 -and ($cand % 8) -eq 0) {
                                    $itemRecStride = [int]$cand
                                    break
                                }
                                if ($bytes[$p] -eq 0xC3 -or $bytes[$p] -eq 0xCC) { break }
                                if ($k + 2 -le $lim -and $bytes[$p] -eq 0xFF -and ($bytes[$p + 1] -eq 0x15 -or $bytes[$p + 1] -eq 0x25)) { break }
                            }
                        }
                    }
                }
            }
        }

        return [PSCustomObject]@{
            Arch = if ($is64) { "x64" } else { "x86" }
            Machine = $machine
            OrdinalBase = $ordBase
            NumberOfFunctions = $numFuncs
            NumberOfNames = $numNames
            ItemRecordStride = $itemRecStride
            ActiveOrdinals = $activeOrds
        }
    } catch {
        return $null
    }
}

function Get-WacupProtectedSpec {
    param([ValidateSet("x86", "x64")][string]$TargetArch)
    $list = @(
        [PSCustomObject]@{ Name = "nde.dll";            RelDst = "nde.dll";                  Kind = "Nde";    Critical = $true  },
        [PSCustomObject]@{ Name = "in_cuesheet.dll";    RelDst = "Plugins\in_cuesheet.dll";  Kind = "Plugin"; Critical = $false },
        [PSCustomObject]@{ Name = "in_midisynth.dll";   RelDst = "Plugins\in_midisynth.dll"; Kind = "Plugin"; Critical = $false },
        [PSCustomObject]@{ Name = "in_takdeco.dll";     RelDst = "Plugins\in_takdeco.dll";   Kind = "Plugin"; Critical = $false },
        [PSCustomObject]@{ Name = "tak_deco_lib.dll";   RelDst = "Plugins\tak_deco_lib.dll"; Kind = "Plugin"; Critical = $false },
        [PSCustomObject]@{ Name = "in_mfwma.dll";       RelDst = "Plugins\in_mfwma.dll";     Kind = "Plugin"; Critical = $false },
        [PSCustomObject]@{ Name = "gen_wacupfix.dll";   RelDst = "Plugins\gen_wacupfix.dll"; Kind = "Plugin"; Critical = $false }
    )
    if ($TargetArch -eq "x64") {
        $list = @(
            [PSCustomObject]@{ Name = "gen_bigclock2.dll"; RelDst = "Plugins\gen_bigclock2.dll"; Kind = "Loader"; Critical = $true }
        ) + $list
    }
    return $list
}

function Save-WacupVaultCopy {
    param(
        [Parameter(Mandatory = $true)][string]$TargetArch,
        [Parameter(Mandatory = $true)][string]$Name,
        [Parameter(Mandatory = $true)][string]$SourcePath,
        [string]$VaultRoot = ""
    )
    if (-not $VaultRoot) { $VaultRoot = $script:WacupGuardVaultRoot }
    if (-not (Test-Path -LiteralPath $SourcePath)) { return }
    try {
        $vDir = Join-Path $VaultRoot $TargetArch
        New-Item -ItemType Directory -Force -Path $vDir | Out-Null
        $vDst = Join-Path $vDir $Name
        Copy-Item -Force -LiteralPath $SourcePath -Destination $vDst
    } catch {
        # Best-effort vault update (e.g. non-admin environments)
    }
}
