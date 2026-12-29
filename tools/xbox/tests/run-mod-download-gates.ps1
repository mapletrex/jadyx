# SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
# SPDX-License-Identifier: GPL-3.0-or-later
# The mod store's downloads on a PC: parsing, the choice of servers, and the real WinRT transport
# against local servers. -Live also fetches one real mod from GameBanana.
[CmdletBinding()]
param(
    [string]$Json='.cache/cpm/nlohmann_json/v3.12.0/include',
    [string]$Fmt='.cache/cpm/fmt/12.1.0/include',
    [string]$OpenSslInclude='.cache/cpm/openssl/openssl-3.6.2/include;build-uwp/_deps/openssl-build/include',
    [string]$OpenSslLib='build-uwp/_deps/openssl-build/libcrypto.lib',
    [switch]$Live
)
$ErrorActionPreference='Stop'
Set-Location (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)))
$gateVs=& "${env:ProgramFiles(x86)}/Microsoft Visual Studio/Installer/vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if(-not $gateVs){throw 'MSVC not found'}
$out='build-uwp/test-results/mod-downloads'
New-Item -ItemType Directory -Force $out | Out-Null
$includes=(@('src',$Json,$Fmt)+$OpenSslInclude.Split(';') | ForEach-Object { '/I "'+$_+'"' }) -join ' '
$cl="cl /nologo /O2 /EHsc /std:c++20 /utf-8 /MD /W3 /Zc:preprocessor /DNOMINMAX /DWIN32_LEAN_AND_MEAN $includes /Fo:$out/"
$command=@('@echo off',('call "'+$gateVs+'\VC\Auxiliary\Build\vcvarsall.bat" x64'),'if errorlevel 1 exit /b 1',
    "$cl tools/xbox/tests/mirror-download.cpp src/jadyx/network/mirror_download.cpp /Fe:$out/mirror-download.exe",'if errorlevel 1 exit /b 1',
    "$cl tools/xbox/tests/gamebanana-parse.cpp src/jadyx/mods/gamebanana.cpp src/jadyx/mods/cnx_index.cpp /Fe:$out/gamebanana-parse.exe",'if errorlevel 1 exit /b 1',
    ("$cl tools/xbox/tests/mods-http.cpp /Fe:$out/mods-http.exe /link "+'"'+$OpenSslLib+'" WindowsApp.lib user32.lib advapi32.lib crypt32.lib ws2_32.lib'),'if errorlevel 1 exit /b 1')
Set-Content -LiteralPath "$out/run.cmd" -Value $command -Encoding ascii
& "$env:SystemRoot/System32/cmd.exe" /d /c "$out\run.cmd".Replace('/','\')
if($LASTEXITCODE -ne 0){throw 'The harnesses do not build'}
foreach($name in 'mirror-download','gamebanana-parse'){
    & "$out/$name.exe"
    if($LASTEXITCODE -ne 0){throw "$name failed"}
}
& python tools/xbox/tests/mods-http.py "$out/mods-http.exe"
if($LASTEXITCODE -ne 0){throw 'mods-http failed'}
if($Live){
    & "$out/mods-http.exe" live (Join-Path ([IO.Path]::GetTempPath()) 'jadyx-mods-live') 6498
    if($LASTEXITCODE -ne 0){throw 'The live download failed'}
}
