# Builds the camera process: .\build.ps1   ->  build\nikcam.exe (and nikcam.pdb for reading crash dumps)
# .\build.ps1 -Package also updates bin\nikcam.zip, the ready-made copy that setup.ps1 uses. Do that after every change
# to camera\nikcam.cpp: a test checks that the two belong together.
# Needs only Visual Studio with C++ and the Windows SDK: the program uses no Nikon files.
param([switch]$Package)
$ErrorActionPreference = 'Stop'
$vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) { throw 'Visual Studio is not installed' }
$vs = & $vswhere -all -products * -latest -property installationPath
$vars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path $vars)) { throw 'the "Desktop development with C++" workload is not installed' }
$out = Join-Path $PSScriptRoot 'build'
New-Item -ItemType Directory -Force $out | Out-Null
$src = Join-Path $PSScriptRoot 'camera\nikcam.cpp'
$cl = 'cl /nologo /std:c++17 /EHsc /MD /O2 /Zi /W3 /utf-8 /D_CRT_SECURE_NO_WARNINGS /DUNICODE /D_UNICODE "{0}" /Fe:nikcam.exe /Fd:nikcam-obj.pdb /link /DEBUG /PDB:nikcam.pdb /PDBALTPATH:nikcam.pdb /OPT:REF /OPT:ICF' -f $src
$bat = Join-Path $out 'build.cmd'
"@echo off`r`ncall `"$vars`" >nul`r`ncd /d `"$out`"`r`n$cl`r`n" | Set-Content -Encoding ascii $bat
& cmd /c $bat
if ($LASTEXITCODE) { throw "build failed ($LASTEXITCODE)" }
Get-Item (Join-Path $out 'nikcam.exe') | Select-Object FullName, Length, LastWriteTime | Format-List
if ($Package) {
  $text = [IO.File]::ReadAllText($src).Replace("`r`n", "`n")
  $sum = [BitConverter]::ToString([Security.Cryptography.SHA256]::Create().ComputeHash([Text.Encoding]::UTF8.GetBytes($text))).Replace('-', '').ToLower()
  [IO.File]::WriteAllText((Join-Path $out 'nikcam.source.sha256'), $sum)
  New-Item -ItemType Directory -Force (Join-Path $PSScriptRoot 'bin') | Out-Null
  Compress-Archive -Force -DestinationPath (Join-Path $PSScriptRoot 'bin\nikcam.zip') -Path (Join-Path $out 'nikcam.exe'), (Join-Path $out 'nikcam.source.sha256')
  'updated bin\nikcam.zip'
}
