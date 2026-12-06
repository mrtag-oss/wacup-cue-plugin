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

function Invoke-NdeBuild([string]$TargetArch, [string]$GxxPath) {
    $ToolchainBin = Split-Path -Parent $GxxPath
    $GccPath = Join-Path $ToolchainBin "gcc.exe"
    $WindresPath = Join-Path $ToolchainBin "windres.exe"
    $origPath = $env:PATH
    $env:PATH = "$ToolchainBin;$origPath"

    try {
        $BuildDir = Join-Path $Root "build\$TargetArch"
        New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

        $SqliteDir = Join-Path $Root "third_party\sqlite"
        $SqliteC = Join-Path $SqliteDir "sqlite3.c"
        if (-not (Test-Path $SqliteC)) {
            throw "SQLite3 amalgamation not found at $SqliteC"
        }

        $MFlag = if ($TargetArch -eq "x64") { "-m64" } else { "-m32" }
        $ArchExtraFlags = if ($TargetArch -eq "x86") {
            # MSVC-built 32-bit WACUP only guarantees 4-byte stack alignment and 8-byte heap alignment.
            @("-mstackrealign", "-mno-sse", "-mno-sse2")
        } else {
            @()
        }

        # 1. Compile vendored SQLite3 amalgamation into cached static object file
        $SqliteObjDir = Join-Path $BuildDir "sqlite_obj"
        New-Item -ItemType Directory -Force -Path $SqliteObjDir | Out-Null
        $SqliteObj = Join-Path $SqliteObjDir "sqlite3.o"
        $needSqlite = (-not (Test-Path $SqliteObj)) -or ((Get-Item $SqliteC).LastWriteTimeUtc -gt (Get-Item $SqliteObj).LastWriteTimeUtc)
        if ($needSqlite) {
            Write-Host "[$TargetArch] Compiling SQLite3 amalgamation -> $SqliteObj ..."
            $SqliteCFlags = @($MFlag) + $ArchExtraFlags + @(
                "-std=gnu99",
                "-O2",
                "-w",
                "-DSQLITE_THREADSAFE=1",
                "-DSQLITE_OMIT_LOAD_EXTENSION",
                "-DSQLITE_DEFAULT_MEMSTATUS=0",
                "-DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1",
                "-DSQLITE_TEMP_STORE=2",
                "-DSQLITE_ENABLE_STAT4=0",
                "-DSQLITE_DQS=0",
                "-D_WIN32_WINNT=0x0601",
                "-DWINVER=0x0601",
                "-I$SqliteDir",
                "-c", $SqliteC,
                "-o", $SqliteObj
            )
            & $GccPath @SqliteCFlags
            if ($LASTEXITCODE -ne 0) { throw "Failed to compile sqlite3.c for $TargetArch" }
        }

        # 2. Compile version resource
        $RcFile = Join-Path $Root "nde_sqlite\nde.rc"
        $ResObj = Join-Path $BuildDir "nde_res.o"
        $ResArgs = @()
        if ((Test-Path $RcFile) -and (Test-Path $WindresPath)) {
            $WinTarget = if ($TargetArch -eq "x64") { "pe-x86-64" } else { "pe-i386" }
            & $WindresPath -F $WinTarget -O coff $RcFile $ResObj
            if ($LASTEXITCODE -ne 0) { throw "Failed to compile nde.rc for $TargetArch" }
            $ResArgs = @($ResObj)
        }

        # 3. Compile & link drop-in nde.dll
        $SrcFiles = @(
            (Join-Path $Root "nde_sqlite\ndestring.cpp"),
            (Join-Path $Root "nde_sqlite\nde_query.cpp"),
            (Join-Path $Root "nde_sqlite\nde_legacy_import.cpp"),
            (Join-Path $Root "nde_sqlite\nde_engine.cpp")
        )
        $DefFile = Join-Path $Root ("nde_sqlite\nde_$TargetArch.def")
        $OutDll = Join-Path $BuildDir "nde.dll"

        $CommonFlags = @($MFlag) + $ArchExtraFlags + @(
            "-std=c++17",
            "-O2",
            "-Wall", "-Wextra",
            "-Wno-unknown-pragmas", "-Wno-cast-function-type",
            "-DUNICODE", "-D_UNICODE", "-DWIN32_LEAN_AND_MEAN", "-DNOMINMAX",
            "-D_WIN32_WINNT=0x0601", "-DWINVER=0x0601",
            "-I$(Join-Path $Root 'nde_sqlite')",
            "-I$SqliteDir"
        )

        $DllArgs = @($CommonFlags) + @("-s", "-shared") + $SrcFiles + @($SqliteObj) + $ResArgs + @(
            $DefFile,
            "-o", $OutDll,
            "-static", "-static-libgcc", "-static-libstdc++",
            "-lkernel32", "-luser32"
        )

        Write-Host "[$TargetArch] Building SQLite NDE bridge: $OutDll ..."
        & $GxxPath @DllArgs
        if ($LASTEXITCODE -ne 0) { throw "Failed to build $TargetArch nde.dll" }
        Write-Host "[$TargetArch] Built: $OutDll ($((Get-Item $OutDll).Length) bytes)"

        # 4. Build standalone test harness
        if (-not $SkipTests) {
            $OutTest = Join-Path $BuildDir "test_nde_sqlite.exe"
            $TestArgs = @($CommonFlags) + @(
                "-municode",
                (Join-Path $Root "nde_sqlite\test_nde_sqlite.cpp"),
                "-o", $OutTest,
                "-static", "-static-libgcc", "-static-libstdc++",
                "-lkernel32", "-luser32"
            )
            Write-Host "[$TargetArch] Building test harness: $OutTest ..."
            & $GxxPath @TestArgs
            if ($LASTEXITCODE -ne 0) { throw "Failed to build $TargetArch test_nde_sqlite.exe" }
            Write-Host "[$TargetArch] Built: $OutTest ($((Get-Item $OutTest).Length) bytes)"
        }
    }
    finally {
        $env:PATH = $origPath
    }
}

$targets = if ($Arch -eq "all") { @("x86", "x64") } else { @($Arch) }
foreach ($t in $targets) {
    $gxx = if ($t -eq "x86") { Find-Compiler "x86" $GxxX86Path } else { Find-Compiler "x64" $GxxX64Path }
    Invoke-NdeBuild $t $gxx
}
