param(
    [string]$GxxX64Path = "",
    [string]$OutputExe = ""
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not $OutputExe) {
    $OutputExe = Join-Path $Root "WACUP_Plugins_Setup.exe"
}

function Find-X64Compiler([string]$OverridePath) {
    if ($OverridePath -and (Test-Path $OverridePath)) { return $OverridePath }
    $ToolchainBase = $env:WACUP_TOOLCHAIN_DIR
    $candidates = @()
    if ($ToolchainBase) {
        $candidates += "$ToolchainBase\x64\w64devkit\bin\g++.exe"
    }
    $candidates += @(
        "C:\w64devkit-x64\bin\g++.exe",
        "C:\msys64\mingw64\bin\g++.exe"
    )
    foreach ($c in $candidates) { if (Test-Path $c) { return $c } }
    $cmd = Get-Command x86_64-w64-mingw32-g++ -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($cmd) { return $cmd.Source }
    throw "x64 g++.exe not found. Set WACUP_TOOLCHAIN_DIR or pass -GxxX64Path."
}

# ComponentId enum values must match installer/payload_bundle.h
# 1=CueSheet, 2=SqliteNde, 3=X64Loader, 4=MidiSynth, 5=TakDeco, 6=WmaMf, 7=TakHelper, 8=WacupFix
$Manifest = @(
    @{ Arch = 1; ArchDir = "x86"; Comp = 2; Name = "nde.dll";           RelDst = "nde.dll" },
    @{ Arch = 1; ArchDir = "x86"; Comp = 1; Name = "in_cuesheet.dll";   RelDst = "Plugins\in_cuesheet.dll" },
    @{ Arch = 1; ArchDir = "x86"; Comp = 4; Name = "in_midisynth.dll";  RelDst = "Plugins\in_midisynth.dll" },
    @{ Arch = 1; ArchDir = "x86"; Comp = 5; Name = "in_takdeco.dll";    RelDst = "Plugins\in_takdeco.dll" },
    @{ Arch = 1; ArchDir = "x86"; Comp = 7; Name = "tak_deco_lib.dll";  RelDst = "Plugins\tak_deco_lib.dll" },
    @{ Arch = 1; ArchDir = "x86"; Comp = 6; Name = "in_mfwma.dll";      RelDst = "Plugins\in_mfwma.dll" },
    @{ Arch = 1; ArchDir = "x86"; Comp = 8; Name = "gen_wacupfix.dll";  RelDst = "Plugins\gen_wacupfix.dll" },

    @{ Arch = 2; ArchDir = "x64"; Comp = 3; Name = "gen_bigclock2.dll"; RelDst = "Plugins\gen_bigclock2.dll" },
    @{ Arch = 2; ArchDir = "x64"; Comp = 2; Name = "nde.dll";           RelDst = "nde.dll" },
    @{ Arch = 2; ArchDir = "x64"; Comp = 1; Name = "in_cuesheet.dll";   RelDst = "Plugins\in_cuesheet.dll" },
    @{ Arch = 2; ArchDir = "x64"; Comp = 4; Name = "in_midisynth.dll";  RelDst = "Plugins\in_midisynth.dll" },
    @{ Arch = 2; ArchDir = "x64"; Comp = 5; Name = "in_takdeco.dll";    RelDst = "Plugins\in_takdeco.dll" },
    @{ Arch = 2; ArchDir = "x64"; Comp = 7; Name = "tak_deco_lib.dll";  RelDst = "Plugins\tak_deco_lib.dll" },
    @{ Arch = 2; ArchDir = "x64"; Comp = 6; Name = "in_mfwma.dll";      RelDst = "Plugins\in_mfwma.dll" },
    @{ Arch = 2; ArchDir = "x64"; Comp = 8; Name = "gen_wacupfix.dll";  RelDst = "Plugins\gen_wacupfix.dll" }
)

$StageDir = Join-Path $Root "build\installer"
New-Item -ItemType Directory -Force -Path $StageDir | Out-Null
$PayloadBin = Join-Path $StageDir "payload.bin"

Write-Host "Packing $($Manifest.Count) binaries (DEFLATE Optimal + SHA-256)..."
$sha = [System.Security.Cryptography.SHA256]::Create()
$packedEntries = @()
$totalRaw = 0L
$totalComp = 0L

foreach ($item in $Manifest) {
    $srcPath = Join-Path $Root "build\$($item.ArchDir)\$($item.Name)"
    if (-not (Test-Path -LiteralPath $srcPath)) {
        throw "Required built binary missing: $srcPath"
    }
    $raw = [System.IO.File]::ReadAllBytes($srcPath)
    $hash = $sha.ComputeHash($raw)

    $ms = New-Object System.IO.MemoryStream
    $ds = New-Object System.IO.Compression.DeflateStream($ms, [System.IO.Compression.CompressionLevel]::Optimal, $true)
    $ds.Write($raw, 0, $raw.Length)
    $ds.Close()
    $comp = $ms.ToArray()
    $ms.Dispose()

    $totalRaw += $raw.Length
    $totalComp += $comp.Length
    $packedEntries += [PSCustomObject]@{
        Arch   = [byte]$item.Arch
        Comp   = [byte]$item.Comp
        Name   = [string]$item.Name
        RelDst = [string]$item.RelDst
        RawLen = [uint32]$raw.Length
        Hash   = $hash
        Data   = $comp
    }
    Write-Host ("  [{0}] {1,-20} {2,9} B -> {3,9} B" -f $item.ArchDir, $item.Name, $raw.Length, $comp.Length)
}
$sha.Dispose()

# Write WPK1 bundle: 16-byte header + count * 128-byte entries + compressed blobs
$fs = [System.IO.File]::Create($PayloadBin)
$bw = New-Object System.IO.BinaryWriter $fs
try {
    $bw.Write([System.Text.Encoding]::ASCII.GetBytes("WPK1"))
    $bw.Write([uint32]1)
    $bw.Write([uint32]$packedEntries.Count)
    $bw.Write([uint32]0)

    $dataOffset = [uint32](16 + ($packedEntries.Count * 128))
    foreach ($e in $packedEntries) {
        $bw.Write([byte]$e.Arch)
        $bw.Write([byte]$e.Comp)
        $bw.Write([byte]1)   # bit 0 = raw DEFLATE compressed
        $bw.Write([byte]0)
        $bw.Write([uint32]$dataOffset)
        $bw.Write([uint32]$e.Data.Length)
        $bw.Write([uint32]$e.RawLen)
        $bw.Write($e.Hash)   # 32 bytes

        $nameBuf = New-Object byte[] 32
        $nb = [System.Text.Encoding]::ASCII.GetBytes($e.Name)
        [Array]::Copy($nb, 0, $nameBuf, 0, [Math]::Min($nb.Length, 31))
        $bw.Write($nameBuf)

        $relBuf = New-Object byte[] 48
        $rb = [System.Text.Encoding]::ASCII.GetBytes($e.RelDst)
        [Array]::Copy($rb, 0, $relBuf, 0, [Math]::Min($rb.Length, 47))
        $bw.Write($relBuf)

        $dataOffset += [uint32]$e.Data.Length
    }
    foreach ($e in $packedEntries) {
        $bw.Write($e.Data)
    }
} finally {
    $bw.Flush()
    $bw.Dispose()
    $fs.Dispose()
}

$ratio = [Math]::Round(($totalComp * 100.0) / [Math]::Max($totalRaw, 1L), 1)
Write-Host "Payload bundle: $PayloadBin ($totalRaw B -> $totalComp B, $ratio%)"

$GxxPath = Find-X64Compiler $GxxX64Path
$ToolchainBin = Split-Path -Parent $GxxPath
$WindresPath = Join-Path $ToolchainBin "windres.exe"
$origPath = $env:PATH
$env:PATH = "$ToolchainBin;$origPath"

try {
    $InstDir = Join-Path $Root "installer"
    $RcFile = Join-Path $InstDir "installer.rc"
    $ResObj = Join-Path $StageDir "installer_res.o"

    Write-Host "Compiling Win32 resources ($RcFile)..."
    & $WindresPath -F pe-x86-64 -O coff -I $InstDir $RcFile $ResObj
    if ($LASTEXITCODE -ne 0) { throw "windres failed compiling installer.rc" }

    $GxxArgs = @(
        "-m64",
        "-std=c++17",
        "-O2",
        "-Wall", "-Wextra",
        "-Wno-unknown-pragmas", "-Wno-cast-function-type",
        "-DUNICODE", "-D_UNICODE", "-DWIN32_LEAN_AND_MEAN", "-DNOMINMAX",
        "-D_WIN32_WINNT=0x0601", "-DWINVER=0x0601",
        "-mwindows", "-municode", "-s",
        "-I$Root",
        "-I$InstDir",
        (Join-Path $InstDir "main.cpp"),
        $ResObj,
        "-o", $OutputExe,
        "-static", "-static-libgcc", "-static-libstdc++",
        "-lkernel32", "-luser32", "-lgdi32", "-lcomctl32", "-lcomdlg32",
        "-lshell32", "-lole32", "-luuid", "-ladvapi32", "-lversion", "-lbcrypt", "-lwinhttp"
    )

    Write-Host "Compiling standalone installer: $OutputExe ..."
    & $GxxPath @GxxArgs
    if ($LASTEXITCODE -ne 0) { throw "g++ failed compiling WACUP_Plugins_Setup.exe" }
    $len = (Get-Item -LiteralPath $OutputExe).Length
    Write-Host ("Built standalone installer: {0} ({1:N0} bytes / {2:N2} MB)" -f $OutputExe, $len, ($len / 1MB))
} finally {
    $env:PATH = $origPath
}
