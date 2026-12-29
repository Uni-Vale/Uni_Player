#Requires -Version 5.1
<#
.SYNOPSIS
    Builds UNI Audio (uni_audio_backend.exe + uni_audio_ui.exe) for Windows x64 / MSVC.

.DESCRIPTION
    One-shot Windows build:
      1. finds Visual Studio (C++ workload) and CMake,
      2. prepares third-party dependencies in -DepsDir:
           FFmpeg 7.1  - prebuilt shared build (GyanD/codexffmpeg), copied next to the exes
           PortAudio   - built from source (static, WASAPI/WDMKS/MME)
           TagLib 2.0  - built from source (static), utfcpp downloaded for it
      3. configures and builds this CMake project with the Visual Studio generator,
      4. deploys the Qt runtime with windeployqt into -DistDir.

    Qt itself is *not* installed by this script unless -DownloadQt is given: pass -QtDir
    pointing at a Qt 6.5+ MSVC 2022 64-bit installation (it must contain bin/windeployqt.exe
    and lib/cmake/Qt6/Qt6Config.cmake).

.PARAMETER QtDir
    Qt installation for MSVC 2022 x64, e.g. C:\Qt\6.8.2\msvc2022_64.
    Default: -DepsDir\qt when it looks like Qt, otherwise auto-detected from C:\Qt\6.*\msvc*.

.PARAMETER DownloadQt
    Download Qt 6.8.2 (qtbase/qtdeclarative/qtquickcontrols2/qtsvg/qttools + Qt5Compat,
    ShaderTools, ImageFormats) from download.qt.io into -DepsDir\qt and use it.

.PARAMETER DepsDir
    Where dependencies live (default: <repo>\.deps). Reused between runs.

.PARAMETER BuildDir / DistDir
    Build tree (default <repo>\build) and deployment folder (default <repo>\dist).

.PARAMETER Config
    Release (default) or Debug.

.PARAMETER Tests
    Also build the uni_tests target (-DUNI_BUILD_TESTS=ON).

.PARAMETER SkipDeps
    Skip the dependency step (deps already prepared).

.PARAMETER Clean
    Delete the build tree first (dependencies are kept).

.PARAMETER NoDeploy
    Build only; do not populate -DistDir.

.EXAMPLE
    .\build_windows.ps1 -QtDir C:\Qt\6.8.2\msvc2022_64

.EXAMPLE
    .\build_windows.ps1 -DownloadQt -Tests
#>
[CmdletBinding()]
param(
    [string]$QtDir = "",
    [switch]$DownloadQt,
    [string]$QtVersion = "6.8.2",
    [string]$DepsDir = "",
    [string]$BuildDir = "",
    [string]$DistDir = "",
    [ValidateSet("Release", "Debug")]
    [string]$Config = "Release",
    [switch]$Tests,
    [switch]$SkipDeps,
    [switch]$Clean,
    [switch]$NoDeploy
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not $DepsDir)  { $DepsDir  = Join-Path $RepoRoot ".deps" }
if (-not $BuildDir) { $BuildDir = Join-Path $RepoRoot "build" }
if (-not $DistDir)  { $DistDir  = Join-Path $RepoRoot "dist" }
$DepsDir = [IO.Path]::GetFullPath($DepsDir)
$BuildDir = [IO.Path]::GetFullPath($BuildDir)
$DistDir = [IO.Path]::GetFullPath($DistDir)
$DownloadDir = Join-Path $DepsDir "dl"
$SrcDir = Join-Path $DepsDir "src"
$PrefixDir = Join-Path $DepsDir "prefix"

$script:StepNo = 0
function Step([string]$text) {
    $script:StepNo++
    Write-Host ""
    Write-Host ("== {0}. {1}" -f $script:StepNo, $text) -ForegroundColor Cyan
}
function Info([string]$text) { Write-Host "   $text" }
function Warn([string]$text) { Write-Host "   [warn] $text" -ForegroundColor Yellow }
function Fail([string]$text) {
    Write-Host ""
    Write-Host "ERROR: $text" -ForegroundColor Red
    exit 1
}

# ---------------------------------------------------------------------------------------------
# Tool discovery
# ---------------------------------------------------------------------------------------------
function Get-VisualStudio {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) {
        Fail "vswhere.exe not found. Install Visual Studio 2022 (or newer) with the 'Desktop development with C++' workload."
    }
    $path = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $path) { $path = & $vswhere -latest -products * -property installationPath }
    if (-not $path) { Fail "No Visual Studio installation with the C++ workload found (vswhere)." }
    $version = & $vswhere -latest -products * -property installationVersion
    return [pscustomobject]@{ Path = $path.Trim(); Version = $version.Trim() }
}

function Get-CMakeExe([string]$VsPath) {
    $inPath = Get-Command cmake.exe -ErrorAction SilentlyContinue
    if ($inPath) { return $inPath.Source }
    $candidates = @(
        (Join-Path $VsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"),
        (Join-Path ${env:ProgramFiles} "CMake\bin\cmake.exe")
    )
    foreach ($c in $candidates) { if (Test-Path $c) { return $c } }
    Fail "cmake.exe not found. Install CMake 3.21+ (or the VS 'C++ CMake tools' component)."
}

function Get-Generator([string]$CmakeExe, [string]$VsVersion) {
    $help = & $CmakeExe --help 2>&1 | Out-String
    $major = 0
    if ($VsVersion -match '^(\d+)\.') { $major = [int]$Matches[1] }
    if ($major -ge 18 -and $help -match "Visual Studio 18 2026") { return "Visual Studio 18 2026" }
    if ($help -match "Visual Studio 17 2022") { return "Visual Studio 17 2022" }
    Fail "This CMake has no Visual Studio 2022/2026 generator."
}

function Test-QtDir([string]$dir) {
    if (-not $dir) { return $false }
    return (Test-Path (Join-Path $dir "lib\cmake\Qt6\Qt6Config.cmake")) -and
           (Test-Path (Join-Path $dir "bin\windeployqt.exe"))
}

function Find-Qt([string]$explicit) {
    if ($explicit) {
        if (-not (Test-QtDir $explicit)) { Fail "Qt not found in '$explicit' (expected bin\windeployqt.exe and lib\cmake\Qt6\Qt6Config.cmake)." }
        return $explicit
    }
    $local = Join-Path $DepsDir "qt"
    if (Test-Path $local) {
        foreach ($ver in (Get-ChildItem $local -Directory -ErrorAction SilentlyContinue)) {
            foreach ($abi in (Get-ChildItem $ver.FullName -Directory -ErrorAction SilentlyContinue)) {
                if (Test-QtDir $abi.FullName) { return $abi.FullName }
            }
        }
    }
    if (Test-QtDir $local) { return $local }
    $found = @()
    foreach ($base in @("C:\Qt", "D:\Qt", (Join-Path $env:USERPROFILE "Qt"))) {
        if (-not (Test-Path $base)) { continue }
        foreach ($ver in (Get-ChildItem $base -Directory -ErrorAction SilentlyContinue | Sort-Object Name -Descending)) {
            foreach ($abi in (Get-ChildItem $ver.FullName -Directory -Filter "msvc*" -ErrorAction SilentlyContinue)) {
                if (Test-QtDir $abi.FullName) { $found += $abi.FullName }
            }
        }
    }
    if ($found.Count -gt 0) {
        $pick = $found[0]
        Warn "QtDir not given, using $pick"
        return $pick
    }
    Fail "Qt 6.5+ (MSVC 2022 x64) not found. Pass -QtDir <path> or -DownloadQt."
}

# ---------------------------------------------------------------------------------------------
# Network / archives
# ---------------------------------------------------------------------------------------------
function Download-File([string]$url, [string]$dest) {
    if ((Test-Path $dest) -and ((Get-Item $dest).Length -gt 0)) {
        Info "cached $(Split-Path -Leaf $dest)"
        return
    }
    New-Item -ItemType Directory -Force (Split-Path -Parent $dest) | Out-Null
    $partial = "$dest.part"
    Remove-Item $partial -Force -ErrorAction SilentlyContinue
    Info "downloading $url"
    $curl = Get-Command curl.exe -ErrorAction SilentlyContinue
    if ($curl) {
        & $curl.Source -L --fail --retry 3 --retry-delay 2 -o $partial $url
        if ($LASTEXITCODE -ne 0) {
            Remove-Item $partial -Force -ErrorAction SilentlyContinue
            Fail "curl failed ($LASTEXITCODE) downloading $url"
        }
    } else {
        $old = $ProgressPreference
        $ProgressPreference = "SilentlyContinue"
        try { Invoke-WebRequest -Uri $url -OutFile $partial -UseBasicParsing }
        catch { Remove-Item $partial -Force -ErrorAction SilentlyContinue; Fail "download failed: $_" }
        finally { $ProgressPreference = $old }
    }
    if (-not (Test-Path $partial) -or (Get-Item $partial).Length -eq 0) { Fail "empty download: $url" }
    Move-Item $partial $dest -Force
}

function Expand-ArchiveTo([string]$archive, [string]$dest) {
    New-Item -ItemType Directory -Force $dest | Out-Null
    if (Get-Command tar.exe -ErrorAction SilentlyContinue) {
        & tar.exe -xf $archive -C $dest
        if ($LASTEXITCODE -ne 0) { Fail "tar.exe could not extract $archive" }
        return
    }
    $sevenZip = Get-Command 7z.exe -ErrorAction SilentlyContinue
    if ($sevenZip) {
        & $sevenZip.Source x -y "-o$dest" $archive | Out-Null
        if ($LASTEXITCODE -ne 0) { Fail "7z.exe could not extract $archive" }
        return
    }
    Fail "Neither tar.exe nor 7z.exe is available to extract $archive"
}

function Invoke-CMake([string[]]$arguments) {
    & $script:Cmake @arguments
    if ($LASTEXITCODE -ne 0) { Fail "cmake $($arguments -join ' ') failed (exit $LASTEXITCODE)" }
}

# ---------------------------------------------------------------------------------------------
# Qt download (online repository, same binaries as the Qt online installer)
# ---------------------------------------------------------------------------------------------
function Install-QtOnline([string]$version) {
    $target = Join-Path $DepsDir "qt\$version\msvc2022_64"
    if (Test-QtDir $target) { Info "Qt $version already present in $target"; return $target }

    $verDigits = ($version -split '\.') -join ''
    $repo = "https://download.qt.io/online/qtsdkrepository/windows_x86/desktop/qt6_$verDigits/qt6_$verDigits/"
    $updates = Join-Path $DownloadDir "Updates-$version.xml"
    Download-File ($repo + "Updates.xml") $updates
    [xml]$xml = Get-Content $updates -Raw
    $packages = @{}
    foreach ($p in $xml.Updates.PackageUpdate) { $packages[$p.Name] = $p }

    $wanted = @(
        "qt.qt6.$verDigits.win64_msvc2022_64",
        "qt.qt6.$verDigits.addons.qt5compat.win64_msvc2022_64",
        "qt.qt6.$verDigits.addons.qtshadertools.win64_msvc2022_64",
        "qt.qt6.$verDigits.addons.qtimageformats.win64_msvc2022_64"
    )
    New-Item -ItemType Directory -Force $target | Out-Null
    foreach ($name in $wanted) {
        if (-not $packages.ContainsKey($name)) { Warn "Qt package $name not in the repository, skipped"; continue }
        $pkg = $packages[$name]
        $versionTag = $pkg.Version
        foreach ($archive in ($pkg.DownloadableArchives -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ })) {
            $file = Join-Path $DownloadDir $archive
            Download-File ("$repo$name/$versionTag$archive") $file
            Info "extracting $archive"
            Expand-ArchiveTo $file $target
        }
    }
    if (-not (Test-QtDir $target)) { Fail "Qt extraction did not produce a usable installation in $target" }
    return $target
}

# ---------------------------------------------------------------------------------------------
# Dependencies
# ---------------------------------------------------------------------------------------------
function Install-Ffmpeg {
    $root = Join-Path $DepsDir "ffmpeg"
    if (Test-Path (Join-Path $root "include\libavcodec\avcodec.h")) { Info "FFmpeg: ready"; return }
    $archive = Join-Path $DownloadDir "ffmpeg-7.1-full_build-shared.7z"
    Download-File "https://github.com/GyanD/codexffmpeg/releases/download/7.1/ffmpeg-7.1-full_build-shared.7z" $archive
    $tmp = Join-Path $DepsDir "tmp\ffmpeg-extract"
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
    Expand-ArchiveTo $archive $tmp
    $top = Get-ChildItem $tmp -Directory | Select-Object -First 1
    if (-not $top) { Fail "unexpected FFmpeg archive layout" }
    New-Item -ItemType Directory -Force $root | Out-Null
    Get-ChildItem $top.FullName -Force | Move-Item -Destination $root -Force
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
    if (-not (Test-Path (Join-Path $root "include\libavcodec\avcodec.h"))) { Fail "FFmpeg extraction failed" }
    Info "FFmpeg 7.1 shared: $root"
}

function Install-PortAudio([string]$generator) {
    if (Test-Path (Join-Path $PrefixDir "lib\portaudio_static.lib")) { Info "PortAudio: ready"; return }
    $archive = Join-Path $DownloadDir "portaudio-19.7.0.tar.gz"
    Download-File "https://codeload.github.com/PortAudio/portaudio/tar.gz/refs/tags/v19.7.0" $archive
    Expand-ArchiveTo $archive $SrcDir
    $src = Join-Path $SrcDir "portaudio-19.7.0"
    if (-not (Test-Path $src)) { Fail "PortAudio source not extracted" }

    # PortAudio still declares cmake_minimum_required(VERSION 2.8); CMake 4 refuses that.
    $cml = Join-Path $src "CMakeLists.txt"
    $text = Get-Content $cml -Raw
    $patched = $text -replace 'CMAKE_MINIMUM_REQUIRED\(VERSION [0-9.]+\)', 'CMAKE_MINIMUM_REQUIRED(VERSION 3.5)'
    if ($patched -ne $text) { Set-Content -Path $cml -Value $patched -Encoding ASCII }

    $bdir = Join-Path $BuildDir "deps\portaudio"
    Invoke-CMake @("-S", $src, "-B", $bdir, "-G", $generator, "-A", "x64",
                   "-DPA_BUILD_SHARED=OFF", "-DPA_BUILD_STATIC=ON", "-DPA_USE_ASIO=OFF",
                   "-DPA_DLL_LINK_WITH_STATIC_RUNTIME=OFF")   # use /MD like the rest of the app
    Invoke-CMake @("--build", $bdir, "--config", "Release")
    $lib = Get-ChildItem (Join-Path $bdir "Release") -Filter "portaudio_static*.lib" | Select-Object -First 1
    if (-not $lib) { Fail "PortAudio library was not produced" }
    New-Item -ItemType Directory -Force (Join-Path $PrefixDir "lib") | Out-Null
    New-Item -ItemType Directory -Force (Join-Path $PrefixDir "include") | Out-Null
    Copy-Item $lib.FullName (Join-Path $PrefixDir "lib\portaudio_static.lib") -Force
    Copy-Item (Join-Path $src "include\*.h") (Join-Path $PrefixDir "include") -Force
    Info "PortAudio static: $($lib.Name)"
}

function Install-TagLib([string]$generator) {
    if (Test-Path (Join-Path $PrefixDir "lib\tag.lib")) { Info "TagLib: ready"; return }
    $archive = Join-Path $DownloadDir "taglib-2.0.2.tar.gz"
    Download-File "https://codeload.github.com/taglib/taglib/tar.gz/refs/tags/v2.0.2" $archive
    Expand-ArchiveTo $archive $SrcDir
    $src = Join-Path $SrcDir "taglib-2.0.2"
    if (-not (Test-Path $src)) { Fail "TagLib source not extracted" }

    # TagLib 2.x needs utfcpp; the release tarball does not carry the git submodule.
    $utfArchive = Join-Path $DownloadDir "utfcpp-4.0.6.tar.gz"
    Download-File "https://codeload.github.com/nemtrif/utfcpp/tar.gz/refs/tags/v4.0.6" $utfArchive
    Expand-ArchiveTo $utfArchive $SrcDir
    $utfSrc = Join-Path $SrcDir "utfcpp-4.0.6\source"
    if (-not (Test-Path (Join-Path $utfSrc "utf8.h"))) { Fail "utfcpp source not extracted" }

    $bdir = Join-Path $BuildDir "deps\taglib"
    Invoke-CMake @("-S", $src, "-B", $bdir, "-G", $generator, "-A", "x64",
                   "-DCMAKE_INSTALL_PREFIX=$PrefixDir",
                   "-Dutf8cpp_INCLUDE_DIR=$utfSrc",
                   "-DBUILD_SHARED_LIBS=OFF",
                   "-DTAGLIB_ENABLE_TESTS=OFF",
                   "-DTAGLIB_BUILD_EXAMPLES=OFF",
                   "-DBUILD_TESTING=OFF")
    Invoke-CMake @("--build", $bdir, "--config", "Release", "--target", "install")
    if (-not (Test-Path (Join-Path $PrefixDir "lib\tag.lib"))) { Fail "TagLib install failed" }
    Info "TagLib static: $PrefixDir"
}

# ---------------------------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------------------------
Write-Host "UNI Audio - Windows build" -ForegroundColor Green
Write-Host "  repo   : $RepoRoot"
Write-Host "  deps   : $DepsDir"
Write-Host "  build  : $BuildDir ($Config)"
Write-Host "  dist   : $DistDir"

Step "Checking the toolchain"
$vs = Get-VisualStudio
Info "Visual Studio: $($vs.Path) ($($vs.Version))"
$script:Cmake = Get-CMakeExe $vs.Path
Info "CMake: $($script:Cmake)"
$generator = Get-Generator $script:Cmake $vs.Version
Info "Generator: $generator"
foreach ($d in @($DepsDir, $DownloadDir, $SrcDir, $PrefixDir)) { New-Item -ItemType Directory -Force $d | Out-Null }

# Qt tools (and QProcess users such as windeployqt) need a writable scratch directory; the
# inherited TEMP is not always usable (long paths, redirected profiles, CI agents).
$Scratch = Join-Path $DepsDir "tmp"
New-Item -ItemType Directory -Force $Scratch | Out-Null
$env:TMP = $Scratch
$env:TEMP = $Scratch

Step "Locating Qt"
if ($DownloadQt) {
    $QtDir = Install-QtOnline $QtVersion
} else {
    $QtDir = Find-Qt $QtDir
}
Info "Qt: $QtDir"

if (-not $SkipDeps) {
    Step "Preparing FFmpeg 7.1 (prebuilt shared)"
    Install-Ffmpeg
    Step "Building PortAudio 19.7 (static)"
    Install-PortAudio $generator
    Step "Building TagLib 2.0.2 (static)"
    Install-TagLib $generator
} else {
    Step "Skipping dependencies (-SkipDeps)"
    if (-not (Test-Path (Join-Path $DepsDir "ffmpeg\include\libavcodec\avcodec.h"))) { Fail "FFmpeg missing from $DepsDir\ffmpeg" }
    if (-not (Test-Path (Join-Path $PrefixDir "lib\portaudio_static.lib"))) { Fail "PortAudio missing from $PrefixDir" }
    if (-not (Test-Path (Join-Path $PrefixDir "lib\tag.lib"))) { Fail "TagLib missing from $PrefixDir" }
}

if ($Clean -and (Test-Path $BuildDir)) {
    Step "Cleaning the build tree"
    Remove-Item $BuildDir -Recurse -Force
}

Step "Configuring"
$cfgArgs = @("-S", $RepoRoot, "-B", $BuildDir, "-G", $generator, "-A", "x64",
             "-DCMAKE_PREFIX_PATH=$QtDir",
             "-DUNI_DEPS_DIR=$DepsDir",
             "-DUNI_BUILD_TESTS=$(if ($Tests) { 'ON' } else { 'OFF' })")
if ($Config -eq "Debug") { $cfgArgs += "-DCMAKE_BUILD_TYPE=Debug" } else { $cfgArgs += "-DCMAKE_BUILD_TYPE=Release" }
Invoke-CMake $cfgArgs

Step "Building ($Config)"
$targets = @("uni_audio_backend", "uni_audio_ui")
if ($Tests) { $targets += "uni_tests" }
foreach ($t in $targets) { Invoke-CMake @("--build", $BuildDir, "--config", $Config, "--target", $t) }

$backendExe = Get-ChildItem (Join-Path $BuildDir "src\backend") -Recurse -Filter "uni_audio_backend.exe" |
              Where-Object { $_.FullName -match "\\$Config\\" } | Select-Object -First 1
$uiExe = Get-ChildItem (Join-Path $BuildDir "src\ui") -Recurse -Filter "uni_audio_ui.exe" |
         Where-Object { $_.FullName -match "\\$Config\\" } | Select-Object -First 1
if (-not $backendExe -or -not $uiExe) { Fail "built executables were not found under $BuildDir" }
Info "backend: $($backendExe.FullName)"
Info "ui     : $($uiExe.FullName)"

if (-not $NoDeploy) {
    Step "Deploying to $DistDir"
    if (Test-Path $DistDir) { Remove-Item $DistDir -Recurse -Force }
    New-Item -ItemType Directory -Force $DistDir | Out-Null
    Copy-Item $backendExe.FullName (Join-Path $DistDir "uni_audio_backend.exe") -Force
    Copy-Item $uiExe.FullName (Join-Path $DistDir "uni_audio_ui.exe") -Force

    $windeployqt = Join-Path $QtDir "bin\windeployqt.exe"
    # Both executables are deployed: the UI pulls in Quick/Controls/Effects, the backend pulls in
    # Widgets (tray icon).  --compiler-runtime keeps the MSVC runtime app-local.
    $uniGuiQml = (Get-Content (Join-Path $BuildDir "uni_gui_qml_dir.txt") -Raw).Trim()
    & $windeployqt --release --no-translations --compiler-runtime --qmldir (Join-Path $RepoRoot "qml") `
                   --qmldir $uniGuiQml `
                   --dir $DistDir (Join-Path $DistDir "uni_audio_ui.exe")
    if ($LASTEXITCODE -ne 0) { Fail "windeployqt failed for uni_audio_ui.exe (exit $LASTEXITCODE)" }
    & $windeployqt --release --no-translations --compiler-runtime `
                   --dir $DistDir (Join-Path $DistDir "uni_audio_backend.exe")
    if ($LASTEXITCODE -ne 0) { Fail "windeployqt failed for uni_audio_backend.exe (exit $LASTEXITCODE)" }

    Get-ChildItem (Join-Path $DepsDir "ffmpeg\bin") -Filter "*.dll" | ForEach-Object {
        Copy-Item $_.FullName $DistDir -Force
    }
    foreach ($f in @("README.md", "PORTING_NOTES.md")) {
        $src = Join-Path $RepoRoot $f
        if (Test-Path $src) { Copy-Item $src $DistDir -Force }
    }
    $dlls = (Get-ChildItem $DistDir -Filter "*.dll" | Measure-Object).Count
    Info "deployed: $(Get-ChildItem $DistDir -File | Measure-Object | Select-Object -ExpandProperty Count) files, $dlls DLLs"
}

Write-Host ""
Write-Host "Done." -ForegroundColor Green
if (-not $NoDeploy) { Write-Host "Run: $(Join-Path $DistDir 'uni_audio_ui.exe')" }
exit 0
