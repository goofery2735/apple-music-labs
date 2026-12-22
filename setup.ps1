. (Join-Path $PSScriptRoot "setup-common.ps1")

Say 'Apple Music Labs: needs .NET 10'
Need-DotNetDesktop 10
$exe = Join-Path $Here 'dist\AppleMusicLabs.Loader\AppleMusicLabs.Loader.exe'
if (-not (Test-Path $exe)) { throw "The loader is missing: $exe. Download the whole repo again (the dist folder is needed)." }
New-Shortcut 'Apple Music Labs' $exe
Start-Process $exe -WorkingDirectory (Split-Path $exe)
Done 'Apple Music (from the Microsoft Store) must be installed for Labs to hook into it.'
