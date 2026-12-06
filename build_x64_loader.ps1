param(
    [string]$GxxX64Path = "",
    [switch]$SkipTests
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path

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

$GxxPath = Find-X64Compiler $GxxX64Path
$ToolchainBin = Split-Path -Parent $GxxPath
$WindresPath = Join-Path $ToolchainBin "windres.exe"
$origPath = $env:PATH
$env:PATH = "$ToolchainBin;$origPath"

try {
    $BuildDir = Join-Path $Root "build\x64"
    New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

    $LoaderSrc = Join-Path $Root "x64_loader\x64_plugin_loader.cpp"
    $DefFile = Join-Path $Root "x64_loader\gen_bigclock2.def"
    $RcFile = Join-Path $Root "x64_loader\gen_bigclock2.rc"
    $ResObj = Join-Path $BuildDir "gen_bigclock2_res.o"
    $OutDll = Join-Path $BuildDir "gen_bigclock2.dll"

    $ResArgs = @()
    if ((Test-Path $RcFile) -and (Test-Path $WindresPath)) {
        & $WindresPath -F pe-x86-64 -O coff $RcFile $ResObj
        if ($LASTEXITCODE -ne 0) { throw "Failed to compile gen_bigclock2.rc" }
        $ResArgs = @($ResObj)
    }

    $CommonFlags = @(
        "-m64",
        "-std=c++17",
        "-O2",
        "-Wall", "-Wextra",
        "-Wno-unknown-pragmas", "-Wno-comment", "-Wno-cast-function-type",
        "-DUNICODE", "-D_UNICODE", "-DWIN32_LEAN_AND_MEAN", "-DNOMINMAX",
        "-D_WIN32_WINNT=0x0601", "-DWINVER=0x0601",
        "-I$Root",
        "-I$(Join-Path $Root 'sdk\Winamp')",
        "-I$(Join-Path $Root 'x64_loader')"
    )

    $DllArgs = @($CommonFlags) + @("-mwindows", "-s", "-shared", $LoaderSrc) + $ResArgs + @(
        $DefFile,
        "-o", $OutDll,
        "-static", "-static-libgcc", "-static-libstdc++",
        "-lkernel32", "-luser32", "-lgdi32", "-lcomctl32", "-lshell32", "-lversion"
    )

    Write-Host "[x64] Building WACUP x64 3rd-Party Plug-in Loader: $OutDll ..."
    & $GxxPath @DllArgs
    if ($LASTEXITCODE -ne 0) { throw "Failed to build build\x64\gen_bigclock2.dll" }
    Write-Host "[x64] Built: $OutDll ($((Get-Item $OutDll).Length) bytes)"

    if (-not $SkipTests) {
        $TestSrc = Join-Path $Root "x64_loader\test_x64_loader.cpp"
        $OutTest = Join-Path $BuildDir "test_x64_loader.exe"
        $TestArgs = @($CommonFlags) + @(
            "-municode",
            $TestSrc,
            "-o", $OutTest,
            "-static", "-static-libgcc", "-static-libstdc++",
            "-lkernel32", "-luser32"
        )
        Write-Host "[x64] Building x64 loader test suite: $OutTest ..."
        & $GxxPath @TestArgs
        if ($LASTEXITCODE -ne 0) { throw "Failed to build build\x64\test_x64_loader.exe" }
        Write-Host "[x64] Built: $OutTest ($((Get-Item $OutTest).Length) bytes)"
    }
}
finally {
    $env:PATH = $origPath
}
