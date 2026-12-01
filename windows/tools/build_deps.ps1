# SPDX-FileCopyrightText: 2026 7yunluo
# SPDX-License-Identifier: GPL-3.0-or-later
# Build static /MT dependencies for ZheGuang Windows (zlib, glog, yaml-cpp, snappy, leveldb, marisa, opencc, librime + librime-octagram).

param(
    [string]$Prefix = "C:/deps",
    [string]$WorkDir = "",
    [string]$LibrimeVersion = "1.17.0",
    [string]$BoostVersion = "1.92.0",
    [string]$SnappyVersion = "1.2.2",
    [string]$ZlibVersion = "1.3.1"
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"

$RequiredLibs = @(
    "zlibstatic.lib",
    "glog.lib",
    "yaml-cpp.lib",
    "snappy.lib",
    "leveldb.lib",
    "marisa.lib",
    "opencc.lib"
)
$AllCached = ($RequiredLibs | ForEach-Object { Test-Path "$Prefix\lib\$_" } | Where-Object { -not $_ }).Count -eq 0
$HasRime = (Test-Path "$Prefix\lib\rime.lib") -or (Test-Path "$Prefix\lib\librime.lib")
if ($AllCached -and $HasRime) {
    Write-Host "== Windows static /MT dependencies already cached at $Prefix =="
    exit 0
}

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
if (-not $WorkDir) {
    $WorkDir = Join-Path $RepoRoot "windows\build\deps-work"
}
$SrcDir = Join-Path $WorkDir "src"
$BuildDir = Join-Path $WorkDir "build"

New-Item -ItemType Directory -Force -Path $SrcDir, $BuildDir, "$Prefix\include", "$Prefix\lib" | Out-Null

function Invoke-Checked {
    param([scriptblock]$Cmd)
    & $Cmd
    if ($LASTEXITCODE -ne 0) {
        throw "Command failed with exit code $LASTEXITCODE"
    }
}

# 1. Fetch sources
if (-not (Test-Path "$SrcDir\zlib")) {
    Write-Host "== Cloning zlib $ZlibVersion =="
    Invoke-Checked { git clone --depth 1 --branch "v$ZlibVersion" https://github.com/madler/zlib.git "$SrcDir\zlib" }
}
if (-not (Test-Path "$SrcDir\librime")) {
    Write-Host "== Cloning librime $LibrimeVersion =="
    Invoke-Checked { git clone --depth 1 --branch $LibrimeVersion --recurse-submodules --shallow-submodules https://github.com/rime/librime.git "$SrcDir\librime" }
}
if (-not (Test-Path "$SrcDir\librime\plugins\librime-octagram")) {
    Write-Host "== Cloning librime-octagram =="
    Invoke-Checked { git clone --depth 1 https://github.com/lotem/librime-octagram.git "$SrcDir\librime\plugins\librime-octagram" }
}
if (-not (Test-Path "$SrcDir\snappy")) {
    Write-Host "== Cloning snappy $SnappyVersion =="
    Invoke-Checked { git clone --depth 1 --branch $SnappyVersion https://github.com/google/snappy.git "$SrcDir\snappy" }
}
$BoostSrc = "$SrcDir\boost-$BoostVersion"
if (-not (Test-Path $BoostSrc)) {
    $Archive = "$SrcDir\boost-$BoostVersion-cmake.tar.xz"
    $BoostUrl = "https://github.com/boostorg/boost/releases/download/boost-$BoostVersion/boost-$BoostVersion-cmake.tar.xz"
    if (-not (Test-Path $Archive)) {
        Write-Host "== Downloading Boost $BoostVersion headers =="
        Invoke-Checked { curl.exe -fSL --retry 3 --retry-delay 5 --connect-timeout 30 --max-time 600 -o $Archive $BoostUrl }
    }
    Write-Host "== Extracting Boost $BoostVersion headers =="
    Push-Location $SrcDir
    try {
        Invoke-Checked { cmake -E tar xf $Archive }
    } finally {
        Pop-Location
    }
}

# Apply engine-native librime patches
$PatchDir = Join-Path $RepoRoot "engine-native\patches"
if (Test-Path $PatchDir) {
    Get-ChildItem -Path $PatchDir -Filter "*.patch" | Sort-Object Name | ForEach-Object {
        $patchFile = $_.FullName
        git -C "$SrcDir\librime" apply --check $patchFile 2>$null
        if ($LASTEXITCODE -eq 0) {
            Write-Host "== Applying patch $($_.Name) =="
            Invoke-Checked { git -C "$SrcDir\librime" apply $patchFile }
        }
    }
}

# Prepare merged Boost header directory
$BoostInc = Join-Path $WorkDir "boost-include"
if (-not (Test-Path "$BoostInc\.complete")) {
    Write-Host "== Preparing Boost headers =="
    New-Item -ItemType Directory -Force -Path $BoostInc | Out-Null
    Get-ChildItem -Path "$BoostSrc\libs" -Directory | ForEach-Object {
        $inc = Join-Path $_.FullName "include"
        if (Test-Path $inc) {
            Copy-Item -Path "$inc\*" -Destination $BoostInc -Recurse -Force
        }
    }
    New-Item -ItemType File -Force -Path "$BoostInc\.complete" | Out-Null
}

function Build-Dep {
    param(
        [string]$Name,
        [string]$Source,
        [string[]]$ExtraArgs = @()
    )
    $bdir = Join-Path $BuildDir $Name
    Write-Host "== Windows (x64 /MT): $Name =="
    $cmakeArgs = @(
        "-S", $Source,
        "-B", $bdir,
        "-G", "Visual Studio 17 2022",
        "-A", "x64",
        "-DCMAKE_POLICY_DEFAULT_CMP0091=NEW",
        "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded",
        "-DCMAKE_INSTALL_PREFIX=$Prefix",
        "-DCMAKE_PREFIX_PATH=$Prefix",
        "-DCMAKE_INCLUDE_PATH=$Prefix/include",
        "-DCMAKE_LIBRARY_PATH=$Prefix/lib",
        "-DCMAKE_CXX_STANDARD_INCLUDE_DIRECTORIES=$Prefix/include",
        "-DCMAKE_C_STANDARD_INCLUDE_DIRECTORIES=$Prefix/include",
        "-DCMAKE_EXE_LINKER_FLAGS_INIT=/LIBPATH:$Prefix/lib",
        "-DCMAKE_SHARED_LINKER_FLAGS_INIT=/LIBPATH:$Prefix/lib"
    ) + $ExtraArgs
    Invoke-Checked { cmake @cmakeArgs }
    Invoke-Checked { cmake --build $bdir --config Release --target install --parallel }
}

if (-not (Test-Path "$Prefix\lib\zlibstatic.lib")) {
    Build-Dep "zlib" "$SrcDir\zlib" @(
        "-DZLIB_BUILD_EXAMPLES=OFF",
        "-DBUILD_SHARED_LIBS=OFF"
    )
    Remove-Item -Force -ErrorAction SilentlyContinue "$Prefix\lib\zlib.lib", "$Prefix\bin\zlib.dll"
}
if (-not (Test-Path "$Prefix\lib\glog.lib")) {
    Build-Dep "glog" "$SrcDir\librime\deps\glog" @(
        "-DBUILD_SHARED_LIBS=OFF",
        "-DBUILD_TESTING=OFF",
        "-DWITH_GFLAGS=OFF",
        "-DWITH_UNWIND=OFF"
    )
}
if (-not (Test-Path "$Prefix\lib\yaml-cpp.lib")) {
    Build-Dep "yaml-cpp" "$SrcDir\librime\deps\yaml-cpp" @(
        "-DBUILD_SHARED_LIBS=OFF",
        "-DMSVC_SHARED_RT=OFF",
        "-DYAML_MSVC_SHARED_RT=OFF",
        "-DYAML_CPP_BUILD_TESTS=OFF",
        "-DYAML_CPP_BUILD_TOOLS=OFF",
        "-DYAML_CPP_BUILD_CONTRIB=OFF",
        "-DYAML_CPP_DISABLE_UNINSTALL=ON"
    )
}
if (-not (Test-Path "$Prefix\lib\snappy.lib")) {
    Build-Dep "snappy" "$SrcDir\snappy" @(
        "-DBUILD_SHARED_LIBS=OFF",
        "-DSNAPPY_BUILD_TESTS=OFF",
        "-DSNAPPY_BUILD_BENCHMARKS=OFF"
    )
}
if (-not (Test-Path "$Prefix\lib\leveldb.lib")) {
    Build-Dep "leveldb" "$SrcDir\librime\deps\leveldb" @(
        "-DBUILD_SHARED_LIBS=OFF",
        "-DLEVELDB_BUILD_TESTS=OFF",
        "-DLEVELDB_BUILD_BENCHMARKS=OFF",
        "-DHAVE_SNAPPY=ON"
    )
}
if (-not (Test-Path "$Prefix\lib\marisa.lib")) {
    Build-Dep "marisa" "$SrcDir\librime\deps\marisa-trie" @(
        "-DBUILD_SHARED_LIBS=OFF",
        "-DBUILD_TESTING=OFF",
        "-DENABLE_TOOLS=OFF"
    )
}
if (-not (Test-Path "$Prefix\lib\opencc.lib")) {
    $pyExe = (Get-Command python -ErrorAction SilentlyContinue).Source
    $openccArgs = @(
        "-DCMAKE_CXX_STANDARD=17",
        "-DCMAKE_CXX_STANDARD_REQUIRED=ON",
        "-DBUILD_SHARED_LIBS=OFF",
        "-DENABLE_GTEST=OFF",
        "-DENABLE_BENCHMARK=OFF",
        "-DUSE_SYSTEM_MARISA=ON",
        "-DLIBMARISA=$Prefix/lib/marisa.lib"
    )
    if ($pyExe) {
        $openccArgs += "-DPYTHON_EXECUTABLE=$pyExe"
    }
    Build-Dep "opencc" "$SrcDir\librime\deps\opencc" $openccArgs
}
if (-not ((Test-Path "$Prefix\lib\rime.lib") -or (Test-Path "$Prefix\lib\librime.lib"))) {
    Build-Dep "librime" "$SrcDir\librime" @(
        "-DBoost_NO_BOOST_CMAKE=ON",
        "-DBoost_NO_SYSTEM_PATHS=ON",
        "-DBOOST_ROOT=$BoostInc",
        "-DBoost_INCLUDE_DIR=$BoostInc",
        "-DBUILD_SHARED_LIBS=OFF",
        "-DBUILD_STATIC=ON",
        "-DBUILD_TEST=OFF",
        "-DBUILD_MERGED_PLUGINS=ON",
        "-DBUILD_TOOLS=OFF",
        "-DENABLE_LOGGING=ON",
        "-DENABLE_THREADING=ON"
    )
}

Write-Host "== Windows static /MT dependencies ready at $Prefix =="
