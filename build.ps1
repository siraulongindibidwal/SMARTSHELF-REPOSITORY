<#
Builds SmartShelf on Windows (VS 2026 Build Tools).

  .\build.ps1 -FetchDeps            download Qt, OpenCV, OpenVINO into C:\SmartShelfSDK, then build
  .\build.ps1                       build using SDKs already in C:\SmartShelfSDK
  .\build.ps1 -QtDir C:\Qt\6.8.3\msvc2022_64 -OpenCVDir C:\opencv -OpenVINODir C:\openvino
  .\build.ps1 -AppFiles C:\SmartShelf   also copy the model folder, config and token from there

Output: build\Release\SmartShelf.exe with all the DLLs next to it
#>
param(
    [switch]$FetchDeps,
    [string]$QtVersion = '6.8.3',
    [string]$QtDir = '',
    [string]$OpenCVDir = '',
    [string]$OpenVINODir = '',
    [string]$OpenCVUrl = 'https://github.com/opencv/opencv/releases/download/4.12.0/opencv-4.12.0-windows.exe',
    # if this link moves, grab the current "Archive" link from
    # https://storage.openvinotoolkit.org/repositories/openvino/packages/
    [string]$OpenVINOUrl = 'https://storage.openvinotoolkit.org/repositories/openvino/packages/2025.2/windows/openvino_toolkit_windows_2025.2.0.19140.c01cd93e24d_x86_64.zip',
    [string]$AppFiles = '',
    # keep this short, the Qt/OpenVINO archives hit the 260 char path limit
    [string]$DepsDir = 'C:\SmartShelfSDK',
    [ValidateSet('Release', 'Debug')][string]$Config = 'Release'
)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$third = $DepsDir
New-Item -ItemType Directory -Force $third | Out-Null

function Find-Tool($name, $relative) {
    $cmd = Get-Command $name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products * -property installationPath
    $path = Join-Path $vs $relative
    if (Test-Path $path) { return $path }
    throw "$name not found. Install the 'Desktop development with C++' workload of Visual Studio Build Tools."
}
$cmake = Find-Tool 'cmake' 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'

if ($FetchDeps) {
    # Qt from the official mirrors via aqtinstall (no Qt account needed)
    if (-not (Test-Path "$third\Qt\$QtVersion\msvc2022_64\bin\qmake.exe")) {
        Write-Host "Downloading Qt $QtVersion (msvc2022_64 + qtserialport)..."
        python -m pip install --user --upgrade aqtinstall
        python -m aqt install-qt windows desktop $QtVersion win64_msvc2022_64 -m qtserialport -O "$third\Qt"
    }
    if (-not (Test-Path "$third\opencv\build\OpenCVConfig.cmake")) {
        Write-Host 'Downloading OpenCV...'
        $exe = "$third\opencv-windows.exe"
        Invoke-WebRequest $OpenCVUrl -OutFile $exe
        & $exe -o"$third" -y | Out-Null   # self-extracting 7z -> $DepsDir\opencv
        Remove-Item $exe
    }
    if (-not (Get-ChildItem "$third\openvino*" -Directory -ErrorAction SilentlyContinue)) {
        Write-Host 'Downloading OpenVINO runtime...'
        $zip = "$third\openvino.zip"
        if (-not (Test-Path $zip)) { Invoke-WebRequest $OpenVINOUrl -OutFile $zip }
        tar -xf $zip -C $third
        if ($LASTEXITCODE) { throw 'OpenVINO archive extraction failed' }
        Remove-Item $zip
    }
}

if (-not $QtDir) { $QtDir = "$third\Qt\$QtVersion\msvc2022_64" }
if (-not $OpenCVDir) { $OpenCVDir = "$third\opencv" }
if (-not $OpenVINODir) {
    $found = Get-ChildItem "$third\openvino*" -Directory -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($found) { $OpenVINODir = $found.FullName }
}
foreach ($check in @(@($QtDir, 'lib\cmake\Qt6\Qt6Config.cmake', 'Qt'),
                     @($OpenCVDir, 'build\OpenCVConfig.cmake', 'OpenCV'),
                     @($OpenVINODir, 'runtime\cmake\OpenVINOConfig.cmake', 'OpenVINO'))) {
    if (-not $check[0] -or -not (Test-Path (Join-Path $check[0] $check[1]))) {
        throw "$($check[2]) SDK not found at '$($check[0])'. Run .\build.ps1 -FetchDeps or pass -$($check[2])Dir."
    }
}

$ovBin = Join-Path $OpenVINODir 'runtime\bin\intel64\Release'
$ovTbb = Join-Path $OpenVINODir 'runtime\3rdparty\tbb\bin'
$build = Join-Path $root 'build'
& $cmake -S $root -B $build -G 'Visual Studio 18 2026' -A x64 `
    "-DCMAKE_PREFIX_PATH=$QtDir" `
    "-DOpenCV_DIR=$OpenCVDir\build" `
    "-DOpenCV_ARCH=x64" "-DOpenCV_RUNTIME=vc16" `
    "-DOpenVINO_DIR=$OpenVINODir\runtime\cmake" `
    "-DOPENVINO_BIN_DIR=$ovBin" `
    "-DOPENVINO_TBB_DIR=$ovTbb"
if ($LASTEXITCODE) { throw 'CMake configure failed' }
& $cmake --build $build --config $Config --parallel
if ($LASTEXITCODE) { throw 'Build failed' }

$out = Join-Path $build $Config
if ($AppFiles) {
    foreach ($item in 'smartshelf_best_openvino_model', 'smartshelf_object_check', 'smartshelf_config.json', 'smartshelf_publish_token.txt') {
        $src = Join-Path $AppFiles $item
        if (Test-Path $src) { Copy-Item $src $out -Recurse -Force; Write-Host "Copied $item" }
    }
}
Write-Host "`nBuilt: $out\SmartShelf.exe"
& "$out\SmartShelf.exe" --check-runtime
