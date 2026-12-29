param(
    [ValidateSet("x86", "x64", "all")]
    [string]$Arch = "all",
    [string]$GxxX86Path = "",
    [string]$GxxX64Path = "",
    [string]$TakSdkDir = "C:\Users\selen\Downloads\TAK_2.3.3",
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

function Invoke-TakArchBuild([string]$TargetArch, [string]$GxxPath) {
    $ToolchainBin = Split-Path -Parent $GxxPath
    $WindresPath = Join-Path $ToolchainBin "windres.exe"
    $origPath = $env:PATH
    $env:PATH = "$ToolchainBin;$origPath"

    try {
        $BuildDir = Join-Path $Root "build\$TargetArch"
        New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

        # Stage tak_deco_lib.dll if not already present in build\<arch>
        $DstDeco = Join-Path $BuildDir "tak_deco_lib.dll"
        if (-not (Test-Path $DstDeco)) {
            $SdkDeco = Join-Path $TakSdkDir "Deco_Lib\$TargetArch\tak_deco_lib.dll"
            if (Test-Path $SdkDeco) {
                Copy-Item -Force $SdkDeco $DstDeco
                Write-Host "[$TargetArch] Staged tak_deco_lib.dll from SDK"
            }
        }

        $ArchFlag = if ($TargetArch -eq "x86") { "-m32" } else { "-m64" }
        $WindresTarget = if ($TargetArch -eq "x86") { "pe-i386" } else { "pe-x86-64" }

        $TakDir = Join-Path $Root "tak_plugin"
        $RcFile = Join-Path $TakDir "in_takdeco.rc"
        $ResObj = Join-Path $BuildDir "in_takdeco_res.o"
        $DefFile = Join-Path $TakDir "in_takdeco.def"
        $OutDll = Join-Path $BuildDir "in_takdeco.dll"

        $ResArgs = @()
        if ((Test-Path $RcFile) -and (Test-Path $WindresPath)) {
            & $WindresPath -F $WindresTarget -O coff $RcFile $ResObj
            if ($LASTEXITCODE -ne 0) { throw "[$TargetArch] Failed to compile in_takdeco.rc" }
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
            "-I$TakDir"
        )

        $CoreSources = @(
            (Join-Path $TakDir "tak_api.cpp"),
            (Join-Path $TakDir "apev2_tag.cpp"),
            (Join-Path $TakDir "tak_player.cpp")
        )
        $DllSources = $CoreSources + @(
            (Join-Path $Root "src\album_art_core.cpp"),
            (Join-Path $TakDir "tak_dialogs.cpp"),
            (Join-Path $TakDir "in_takdeco.cpp")
        )

        $DllArgs = @($CommonFlags) + @("-mwindows", "-s", "-shared") + $DllSources + $ResArgs + @(
            $DefFile,
            "-o", $OutDll,
            "-static", "-static-libgcc", "-static-libstdc++",
            "-Wl,--kill-at",
            "-lkernel32", "-luser32", "-lgdi32"
        )

        Write-Host "[$TargetArch] Building WACUP TAK Audio Decoder Plug-in: $OutDll ..."
        & $GxxPath @DllArgs
        if ($LASTEXITCODE -ne 0) { throw "[$TargetArch] Failed to build $OutDll" }
        Write-Host "[$TargetArch] Built: $OutDll ($((Get-Item $OutDll).Length) bytes)"

        if (-not $SkipTests) {
            $OutTest = Join-Path $BuildDir "test_takdeco.exe"
            $TestSources = $CoreSources + @((Join-Path $TakDir "test_takdeco.cpp"))
            $TestArgs = @($CommonFlags) + @("-municode") + $TestSources + @(
                "-o", $OutTest,
                "-static", "-static-libgcc", "-static-libstdc++",
                "-lkernel32", "-luser32"
            )
            Write-Host "[$TargetArch] Building TAK test suite: $OutTest ..."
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
    Invoke-TakArchBuild "x86" $g86
}
if ($Arch -eq "x64" -or $Arch -eq "all") {
    $g64 = Find-Compiler "x64" $GxxX64Path
    Invoke-TakArchBuild "x64" $g64
}
