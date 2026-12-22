# Builds Apple Music Labs from source.
#
#   .\build.ps1            build everything into build\out (changes nothing you are using)
#   .\build.ps1 -Install   also copy the results into dist
#   .\build.ps1 -Only loader | chain | modes
#
# Needs: Zig 0.17.0 unpacked into tools\zig, and the .NET 10 SDK.
#
# The DLL numbers come from src\loader\MainWindow.xaml.cs. Apple Music locks a DLL while
# it runs, so after changing native code give that DLL the next number there first.
param(
    [switch]$Install,
    [ValidateSet('all', 'chain', 'modes', 'loader')][string]$Only = 'all'
)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$native = Join-Path $root 'src\native'
$third = Join-Path $native 'third_party'
$obj = Join-Path $root 'build\obj'
$out = Join-Path $root 'build\out'
$dist = Join-Path $root 'dist'
New-Item -ItemType Directory -Force $obj, $out | Out-Null

$window = Get-Content (Join-Path $root 'src\loader\MainWindow.xaml.cs') -Raw
function Get-DllName([string]$Kind) {
    $m = [regex]::Match($window, "AppleMusicLabs${Kind}Probe\d+\.dll")
    if (-not $m.Success) { throw "Could not find the $Kind DLL name in MainWindow.xaml.cs" }
    return $m.Value
}
$chainName = Get-DllName 'Chain'
$modesName = Get-DllName 'Modes'

function Invoke-Zig([string[]]$ZigArgs) {
    & $script:zig @ZigArgs
    if ($LASTEXITCODE -ne 0) { throw "zig failed (exit code $LASTEXITCODE)" }
}

function Copy-ToDist([string]$File) {
    $target = Join-Path $dist (Split-Path $File -Leaf)
    try { Copy-Item $File $target -Force }
    catch { throw "Could not replace $target. Close Apple Music first, or give the DLL a new number in MainWindow.xaml.cs. ($($_.Exception.Message))" }
}

if ($Only -ne 'loader') {
    $zig = Get-ChildItem (Join-Path $root 'tools\zig') -Recurse -Filter zig.exe -ErrorAction SilentlyContinue |
        Select-Object -First 1 -ExpandProperty FullName
    if (-not $zig) { throw 'Zig is missing. Unpack Zig 0.17.0 (ziglang.org) into tools\zig.' }

    $mh = Join-Path $third 'minhook-master'
    $fft = Join-Path $third 'FFTConvolver-non-uniform'
    $target = @('-target', 'x86_64-windows-gnu', '-O2')

    Write-Host '== MinHook' -ForegroundColor Cyan
    $hookObjs = foreach ($f in 'buffer.c', 'hook.c', 'trampoline.c', 'hde\hde64.c', 'hde\hde32.c') {
        $o = Join-Path $obj ([IO.Path]::GetFileNameWithoutExtension($f) + '.o')
        Invoke-Zig (@('cc') + $target + @('-c', "$mh\src\$f", '-o', $o, '-I', "$mh\include", '-I', "$mh\src"))
        $o
    }

    if ($Only -in 'all', 'chain') {
        Write-Host "== $chainName" -ForegroundColor Cyan
        $fftObjs = foreach ($f in 'AudioFFT', 'FFTConvolver', 'TwoStageFFTConvolver', 'Utilities') {
            $o = Join-Path $obj "$f.o"
            Invoke-Zig (@('c++') + $target + @('-std=c++17', '-D_USE_MATH_DEFINES', '-c', "$fft\$f.cpp", '-o', $o, '-I', $fft))
            $o
        }
        Invoke-Zig (@('c++') + $target + @('-std=c++17', '-D_USE_MATH_DEFINES', '-shared', '-o', "$out\$chainName", "$native\chain_probe.cpp") +
            $hookObjs + $fftObjs + @(
                '-I', "$mh\include", '-I', $fft,
                '-I', "$third\signalsmith-stretch", '-I', "$third\signalsmith-linear\include",
                '-luser32', '-lole32', '-loleaut32', '-lmfplat', '-lmfuuid'))
        if ($Install) { Copy-ToDist "$out\$chainName" }
    }

    if ($Only -in 'all', 'modes') {
        Write-Host "== $modesName" -ForegroundColor Cyan
        Invoke-Zig (@('c++') + $target + @('-std=c++17', '-shared', '-fno-exceptions', '-fno-rtti', '-o', "$out\$modesName", "$native\modes_probe2.cpp") +
            $hookObjs + @('-I', "$mh\include", '-lkernel32', '-luser32'))
        if ($Install) { Copy-ToDist "$out\$modesName" }
    }
}

if ($Only -in 'all', 'loader') {
    Write-Host '== Loader' -ForegroundColor Cyan
    $loaderOut = Join-Path $out 'AppleMusicLabs.Loader'
    dotnet build (Join-Path $root 'src\loader\AppleMusicLabs.Loader.csproj') -c Release -o $loaderOut
    if ($LASTEXITCODE -ne 0) { throw "dotnet build failed (exit code $LASTEXITCODE)" }
    if ($Install) {
        $loaderDist = Join-Path $dist 'AppleMusicLabs.Loader'
        New-Item -ItemType Directory -Force $loaderDist | Out-Null
        try { Copy-Item "$loaderOut\*" $loaderDist -Recurse -Force }
        catch { throw "Could not replace the loader. Quit Apple Music Labs first. ($($_.Exception.Message))" }
    }
}

Write-Host "`nDone. Output: $out$(if ($Install) { ' (copied to dist)' })" -ForegroundColor Green
