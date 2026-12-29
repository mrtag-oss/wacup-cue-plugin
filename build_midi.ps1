param(
    [ValidateSet("x86", "x64", "all")]
    [string]$Arch = "all",
    [string]$GxxX86Path = "",
    [string]$GxxX64Path = "",
    [switch]$SkipTests
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path

function Find-Compiler([string]$TargetArch, [string]$OverridePath) {
    if ($OverridePath -and (Test-Path $OverridePath)) { return $OverridePath }

    $ToolchainBase = $env:WACUP_TOOLCHAIN_DIR
    $candidates = @()
    if ($TargetArch -eq "x86") {
        if ($ToolchainBase) {
            $candidates += "$ToolchainBase\w64devkit\bin\g++.exe"
            $candidates += "$ToolchainBase\x86\w64devkit\bin\g++.exe"
        }
        $candidates += @(
            "C:\w64devkit\bin\g++.exe",
            "C:\msys64\mingw32\bin\g++.exe"
        )
        foreach ($c in $candidates) { if (Test-Path $c) { return $c } }
        $cmd = Get-Command i686-w64-mingw32-g++ -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($cmd) { return $cmd.Source }
        throw "x86 g++.exe not found. Set WACUP_TOOLCHAIN_DIR or pass -GxxX86Path."
    } else {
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
}

function Invoke-MidiArchBuild([string]$TargetArch, [string]$GxxPath) {
    $ToolchainBin = Split-Path -Parent $GxxPath
    $WindresPath = Join-Path $ToolchainBin "windres.exe"
    $origPath = $env:PATH
    $env:PATH = "$ToolchainBin;$origPath"

    try {
        $BuildDir = Join-Path $Root "build\$TargetArch"
        New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

        $ArchFlag = if ($TargetArch -eq "x86") { "-m32" } else { "-m64" }
        $WindresTarget = if ($TargetArch -eq "x86") { "pe-i386" } else { "pe-x86-64" }

        $MidiDir = Join-Path $Root "midi_plugin"
        $RcFile = Join-Path $MidiDir "in_midisynth.rc"
        $ResObj = Join-Path $BuildDir "in_midisynth_res.o"
        $DefFile = Join-Path $MidiDir "in_midisynth.def"
        $OutDll = Join-Path $BuildDir "in_midisynth.dll"

        $ResArgs = @()
        if ((Test-Path $RcFile) -and (Test-Path $WindresPath)) {
            & $WindresPath -F $WindresTarget -O coff $RcFile $ResObj
            if ($LASTEXITCODE -ne 0) { throw "[$TargetArch] Failed to compile in_midisynth.rc" }
            $ResArgs = @($ResObj)
        }

        $CommonFlags = @(
            $ArchFlag,
            "-std=c++17",
            "-O2",
            "-Wall", "-Wextra",
            "-Wno-unknown-pragmas", "-Wno-comment", "-Wno-cast-function-type",
            "-DUNICODE", "-D_UNICODE", "-DWIN32_LEAN_AND_MEAN", "-DNOMINMAX",
            "-D_WIN32_WINNT=0x0601", "-DWINVER=0x0601",
            "-I$Root",
            "-I$(Join-Path $Root 'sdk\Winamp')",
            "-I$MidiDir",
            "-I$(Join-Path $Root 'third_party\tsf')"
        )

        $CoreSources = @(
            (Join-Path $MidiDir "midi_parser.cpp"),
            (Join-Path $MidiDir "dls_loader.cpp"),
            (Join-Path $MidiDir "synth_engine.cpp"),
            (Join-Path $MidiDir "winmm_midi.cpp")
        )
        $DllSources = $CoreSources + @(
            (Join-Path $MidiDir "midi_dialogs.cpp"),
            (Join-Path $MidiDir "in_midisynth.cpp")
        )

        $DllArgs = @($CommonFlags) + @("-mwindows", "-s", "-shared") + $DllSources + $ResArgs + @(
            $DefFile,
            "-o", $OutDll,
            "-static", "-static-libgcc", "-static-libstdc++",
            "-Wl,--kill-at",
            "-lkernel32", "-luser32", "-lgdi32", "-lcomdlg32", "-lcomctl32", "-lwinmm"
        )

        Write-Host "[$TargetArch] Building WACUP MIDI Synthesizer Plug-in: $OutDll ..."
        & $GxxPath @DllArgs
        if ($LASTEXITCODE -ne 0) { throw "[$TargetArch] Failed to build $OutDll" }
        Write-Host "[$TargetArch] Built: $OutDll ($((Get-Item $OutDll).Length) bytes)"

        if (-not $SkipTests) {
            $OutTest = Join-Path $BuildDir "test_midisynth.exe"
            $TestSources = $CoreSources + @((Join-Path $MidiDir "test_midisynth.cpp"))
            $TestArgs = @($CommonFlags) + @("-municode") + $TestSources + @(
                "-o", $OutTest,
                "-static", "-static-libgcc", "-static-libstdc++",
                "-lkernel32", "-luser32", "-lwinmm"
            )
            Write-Host "[$TargetArch] Building MIDI test suite: $OutTest ..."
            & $GxxPath @TestArgs
            if ($LASTEXITCODE -ne 0) { throw "[$TargetArch] Failed to build $OutTest" }
            Write-Host "[$TargetArch] Built: $OutTest ($((Get-Item $OutTest).Length) bytes)"
        }
    }
    finally {
        $env:PATH = $origPath
    }
}

if ($Arch -eq "x86" -or $Arch -eq "all") {
    $g86 = Find-Compiler "x86" $GxxX86Path
    Invoke-MidiArchBuild "x86" $g86
}
if ($Arch -eq "x64" -or $Arch -eq "all") {
    $g64 = Find-Compiler "x64" $GxxX64Path
    Invoke-MidiArchBuild "x64" $g64
}
