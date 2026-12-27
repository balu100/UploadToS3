param(
    [switch]$Clean,
    [switch]$Test,
    [string]$OutputPath
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$buildDir = Join-Path $repoRoot ".build"
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$vs) { throw 'MSVC x64 build tools not found' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$outputExe = if ($OutputPath) { [IO.Path]::GetFullPath((Join-Path $repoRoot $OutputPath)) } else { Join-Path $repoRoot "UploadToS3.exe" }
$workspacePrefix = [IO.Path]::GetFullPath($repoRoot).TrimEnd('\') + '\'

if (-not $outputExe.StartsWith($workspacePrefix, [StringComparison]::OrdinalIgnoreCase)) {
    throw "OutputPath must stay within $repoRoot"
}

if (-not (Test-Path -LiteralPath $vcvars)) {
    throw "Missing vcvars64.bat at $vcvars"
}

if ($PSVersionTable.PSVersion.Major -lt 7) { throw 'Use PowerShell 7 or newer (pwsh).' }

if ($Clean -and (Test-Path -LiteralPath $buildDir)) {
    if ([IO.Path]::GetFullPath($buildDir) -ne ($workspacePrefix + '.build')) {
        throw "Refusing to clean a directory outside the build workspace."
    }
    Remove-Item -LiteralPath $buildDir -Recurse -Force
}

New-Item -ItemType Directory -Force -Path $buildDir | Out-Null
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $outputExe) | Out-Null

$transfer = Join-Path $repoRoot 'transfer\Transfer.csproj'
$runtime = Join-Path (Split-Path -Parent $outputExe) 'runtime'
dotnet restore $transfer --locked-mode
if ($LASTEXITCODE) { throw 'SDK restore failed' }
dotnet publish $transfer -c Release --no-restore -o $runtime -p:DebugType=None
if ($LASTEXITCODE) { throw 'Transfer build failed' }

$cmdScript = @"
@echo off
set "PATH=%SystemRoot%\System32;%SystemRoot%;%SystemRoot%\System32\Wbem;%SystemRoot%\System32\WindowsPowerShell\v1.0"
call "$vcvars" >nul
if errorlevel 1 exit /b 1
cd /d "$repoRoot"
cl /nologo /std:c++20 /EHsc /O1 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_WIN32_WINNT=0x0A00 src\pack.cpp /Fo".build\pack.obj" /Fe".build\pack.exe" /link /SUBSYSTEM:CONSOLE advapi32.lib user32.lib gdi32.lib oleaut32.lib uuid.lib
if errorlevel 1 exit /b 1
".build\pack.exe" "$buildDir"
if errorlevel 1 exit /b 1
"$PSHOME\pwsh.exe" -NoProfile -File "src\sign.ps1" "$buildDir"
if errorlevel 1 exit /b 1
rc /nologo /fo "$buildDir\UploadToS3.res" "src\UploadToS3.rc"
if errorlevel 1 exit /b 1
cl /nologo /std:c++20 /EHsc /W4 /O1 /GL /Gw /Gy /Oi /GS /permissive- /Zc:__cplusplus /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX /DNDEBUG /D_WIN32_WINNT=0x0A00 /c "src\UploadToS3.cpp" /Fo"$buildDir\UploadToS3.obj"
if errorlevel 1 exit /b 1
link /nologo /SUBSYSTEM:WINDOWS /OPT:REF /OPT:ICF /LTCG /RELEASE /INCREMENTAL:NO /OUT:"$outputExe" /MANIFEST:NO "$buildDir\UploadToS3.obj" "$buildDir\UploadToS3.res" comctl32.lib crypt32.lib dwmapi.lib ole32.lib shell32.lib shlwapi.lib advapi32.lib user32.lib gdi32.lib oleaut32.lib uuid.lib
if errorlevel 1 exit /b 1
"@

if ($Test) {
    $cmdScript += @"

cl /nologo /std:c++20 /EHsc /W4 /O1 /GS /permissive- /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_WIN32_WINNT=0x0A00 "tests\UploadToS3Tests.cpp" "$buildDir\UploadToS3.res" /Fo"$buildDir\UploadToS3Tests.obj" /Fe"$buildDir\UploadToS3Tests.exe" /link /SUBSYSTEM:CONSOLE advapi32.lib user32.lib gdi32.lib oleaut32.lib uuid.lib
if errorlevel 1 exit /b 1
"$buildDir\UploadToS3Tests.exe"
if errorlevel 1 exit /b 1
"@
}

$tempCmd = Join-Path $buildDir ("build-{0}.cmd" -f ([Guid]::NewGuid().ToString("N")))

try {
    Set-Content -LiteralPath $tempCmd -Value $cmdScript -Encoding ASCII

    & $tempCmd
    if ($LASTEXITCODE -ne 0) {
        throw "Build failed with exit code $LASTEXITCODE"
    }
}
finally {
    Remove-Item -LiteralPath $tempCmd -Force -ErrorAction SilentlyContinue
}

Write-Host "Built $outputExe"
