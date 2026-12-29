param(
    [ValidateSet("all", "x86", "x64")]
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
    if ($TargetArch -eq "x86") {
        $candidates = @()
        if ($ToolchainBase) {
            $candidates += "$ToolchainBase\w64devkit\bin\g++.exe"
            $candidates += "$ToolchainBase\x86\w64devkit\bin\g++.exe"
        }
        $candidates += @(
            "C:\w64devkit-x86\bin\g++.exe",
            "C:\w64devkit\bin\g++.exe",
            "C:\msys64\mingw32\bin\g++.exe"
        )
        foreach ($c in $candidates) { if (Test-Path $c) { return $c } }
        $cmd = Get-Command i686-w64-mingw32-g++ -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($cmd) { return $cmd.Source }
    }
    else {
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
    }
    throw "$TargetArch g++.exe not found. Set WACUP_TOOLCHAIN_DIR or pass -GxxX86Path / -GxxX64Path."
}

function Invoke-ArchBuild([string]$TargetArch, [string]$GxxPath) {
    $ToolchainBin = Split-Path -Parent $GxxPath
    $GccPath = Join-Path $ToolchainBin "gcc.exe"
    $WindresPath = Join-Path $ToolchainBin "windres.exe"
    $origPath = $env:PATH
    $env:PATH = "$ToolchainBin;$origPath"

    try {
        $BuildDir = Join-Path $Root "build\$TargetArch"
        New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

        $SrcFiles = @(
            (Join-Path $Root "src\cue_parser.cpp"),
            (Join-Path $Root "src\flac_decoder.cpp"),
            (Join-Path $Root "src\mp3_decoder.cpp"),
            (Join-Path $Root "src\ogg_decoder.cpp"),
            (Join-Path $Root "src\opus_decoder.cpp"),
            (Join-Path $Root "src\wav_decoder.cpp"),
            (Join-Path $Root "src\tta_decoder.cpp"),
            (Join-Path $Root "src\tak_decoder.cpp"),
            (Join-Path $Root "src\wma_decoder.cpp"),
            (Join-Path $Root "src\wv_decoder.cpp"),
            (Join-Path $Root "src\wacup_decoder.cpp"),
            (Join-Path $Root "src\audio_source.cpp"),
            (Join-Path $Root "src\album_art_core.cpp"),
            (Join-Path $Root "src\cue_album_art.cpp"),
            (Join-Path $Root "src\dialogs.cpp"),
            (Join-Path $Root "src\ml_integration.cpp"),
            (Join-Path $Root "src\playlist_hook.cpp"),
            (Join-Path $Root "src\in_cuesheet.cpp")
        )
        $DefFile = Join-Path $Root "src\in_cuesheet.def"
        $RcFile = Join-Path $Root "src\in_cuesheet.rc"
        $ResObj = Join-Path $BuildDir "in_cuesheet_res.o"
        $OutDll = Join-Path $BuildDir "in_cuesheet.dll"
        $MFlag = if ($TargetArch -eq "x64") { "-m64" } else { "-m32" }

        $ResArgs = @()
        if ((Test-Path $RcFile) -and (Test-Path $WindresPath)) {
            $WinTarget = if ($TargetArch -eq "x64") { "pe-x86-64" } else { "pe-i386" }
            & $WindresPath -F $WinTarget -O coff $RcFile $ResObj
            if ($LASTEXITCODE -ne 0) { throw "Failed to compile resources for $TargetArch" }
            $ResArgs = @($ResObj)
        }

        $ArchExtraFlags = if ($TargetArch -eq "x86") {
            # MSVC-built 32-bit WACUP only guarantees 4-byte stack alignment and 8-byte msvcrt malloc alignment.
            # Disable SSE/SSE2 auto-vectorization and force stack realignment on x86 so GCC never emits
            # 16-byte aligned movaps instructions on 4/8-byte aligned stack or heap memory.
            @("-mstackrealign", "-mno-sse", "-mno-sse2")
        } else {
            @()
        }

        # Compile vendored WavPack 5.8.1 decoder C sources into cached static object files
        $WvIncDir = Join-Path $Root "third_party\wavpack\include"
        $WvSrcDir = Join-Path $Root "third_party\wavpack\src"
        $WvObjDir = Join-Path $BuildDir "wv_obj"
        New-Item -ItemType Directory -Force -Path $WvObjDir | Out-Null
        $WvCFiles = @(
            "common_utils.c",
            "decorr_utils.c",
            "entropy_utils.c",
            "open_utils.c",
            "read_words.c",
            "tags.c",
            "unpack.c",
            "unpack_dsd.c",
            "unpack_floats.c",
            "unpack_seek.c",
            "unpack_utils.c",
            "unpack3.c",
            "unpack3_open.c",
            "unpack3_seek.c"
        )
        $WvCFlags = @($MFlag) + $ArchExtraFlags + @(
            "-std=gnu99",
            "-O2",
            "-w",
            "-DHAVE___BUILTIN_CLZ",
            "-DENABLE_DSD",
            "-DENABLE_LEGACY",
            "-I$WvIncDir",
            "-I$WvSrcDir"
        )
        $WvObjs = @()
        foreach ($cf in $WvCFiles) {
            $cpath = Join-Path $WvSrcDir $cf
            $opath = Join-Path $WvObjDir ($cf -replace '\.c$', '.o')
            $needBuild = (-not (Test-Path $opath)) -or ((Get-Item $cpath).LastWriteTimeUtc -gt (Get-Item $opath).LastWriteTimeUtc)
            if ($needBuild) {
                & $GccPath @WvCFlags "-c" $cpath "-o" $opath
                if ($LASTEXITCODE -ne 0) { throw "Failed to compile WavPack $cf for $TargetArch" }
            }
            $WvObjs += $opath
        }

        $CommonFlags = @(
            $MFlag
        ) + $ArchExtraFlags + @(
            "-std=c++17",
            "-O2",
            "-Wall", "-Wextra",
            "-Wno-unknown-pragmas", "-Wno-comment", "-Wno-cast-function-type",
            "-DUNICODE", "-D_UNICODE", "-DWIN32_LEAN_AND_MEAN", "-DNOMINMAX",
            "-I$Root",
            "-I$(Join-Path $Root 'sdk\Winamp')",
            "-I$WvIncDir"
        )

        $LinkExtra = if ($TargetArch -eq "x86") { @("-Wl,--enable-stdcall-fixup") } else { @() }
        $DllArgs = @($CommonFlags) + @("-mwindows", "-s", "-shared") + $SrcFiles + $WvObjs + $ResArgs + @($DefFile, "-o", $OutDll, "-static", "-static-libgcc", "-static-libstdc++") + $LinkExtra + @("-luser32", "-lkernel32", "-lgdi32", "-lcomctl32", "-lcomdlg32", "-lshlwapi", "-lole32", "-lwinmm")

        Write-Host "[$TargetArch] Building WACUP plugin: $OutDll ..."
        & $GxxPath @DllArgs
        if ($LASTEXITCODE -ne 0) { throw "Failed to build $TargetArch in_cuesheet.dll" }
        Write-Host "[$TargetArch] Built: $OutDll ($((Get-Item $OutDll).Length) bytes)"

        $TakSrc = Join-Path $Root "third_party\tak\$TargetArch\tak_deco_lib.dll"
        if (Test-Path $TakSrc) {
            $TakDst = Join-Path $BuildDir "tak_deco_lib.dll"
            Copy-Item -Force $TakSrc $TakDst
            Write-Host "[$TargetArch] Staged: $TakDst ($((Get-Item $TakDst).Length) bytes)"
        }

        if (-not $SkipTests) {
            $TestSrc = @(
                (Join-Path $Root "src\cue_parser.cpp"),
                (Join-Path $Root "src\flac_decoder.cpp"),
                (Join-Path $Root "src\mp3_decoder.cpp"),
                (Join-Path $Root "src\ogg_decoder.cpp"),
                (Join-Path $Root "src\opus_decoder.cpp"),
                (Join-Path $Root "src\wav_decoder.cpp"),
                (Join-Path $Root "src\tta_decoder.cpp"),
                (Join-Path $Root "src\tak_decoder.cpp"),
                (Join-Path $Root "src\wma_decoder.cpp"),
                (Join-Path $Root "src\wv_decoder.cpp"),
                (Join-Path $Root "src\wacup_decoder.cpp"),
                (Join-Path $Root "src\audio_source.cpp"),
                (Join-Path $Root "src\album_art_core.cpp"),
                (Join-Path $Root "src\cue_album_art.cpp"),
                (Join-Path $Root "tests\test_cuesheet.cpp")
            )
            $OutTest = Join-Path $BuildDir "test_cuesheet.exe"
            $TestArgs = @($CommonFlags) + @("-municode") + $TestSrc + $WvObjs + @("-o", $OutTest, "-static", "-static-libgcc", "-static-libstdc++", "-luser32", "-lkernel32", "-lole32")
            Write-Host "[$TargetArch] Building test suite: $OutTest ..."
            & $GxxPath @TestArgs
            if ($LASTEXITCODE -ne 0) { throw "Failed to build $TargetArch test_cuesheet.exe" }
            Write-Host "[$TargetArch] Built: $OutTest ($((Get-Item $OutTest).Length) bytes)"

            $OutLiveTest = Join-Path $BuildDir "test_live_wacup.exe"
            $LiveArgs = @($CommonFlags) + @("-municode", (Join-Path $Root "tests\test_live_wacup.cpp"), "-o", $OutLiveTest, "-static", "-static-libgcc", "-static-libstdc++", "-luser32", "-lkernel32")
            Write-Host "[$TargetArch] Building live WACUP test harness: $OutLiveTest ..."
            & $GxxPath @LiveArgs
            if ($LASTEXITCODE -ne 0) { throw "Failed to build $TargetArch test_live_wacup.exe" }
            Write-Host "[$TargetArch] Built: $OutLiveTest ($((Get-Item $OutLiveTest).Length) bytes)"
        }
    }
    finally {
        $env:PATH = $origPath
    }
}

$targets = if ($Arch -eq "all") { @("x86", "x64") } else { @($Arch) }
foreach ($t in $targets) {
    $gxx = if ($t -eq "x86") { Find-Compiler "x86" $GxxX86Path } else { Find-Compiler "x64" $GxxX64Path }
    Invoke-ArchBuild $t $gxx
}
