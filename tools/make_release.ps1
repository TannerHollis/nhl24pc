# Makes the zip that players download, <repo>\build\nhl24-pc-online-v<version>-windows.zip, from the
# current build: nhl24.exe and launcher.exe (tools\build_nhlport.ps1 and launcher\build_launcher.ps1),
# the launcher's pictures, the Visual C++ runtime, our game patches and a short README.
# No game data, saves, shader cache, logs or accounts are included.
#
# Players may unzip it over an installed copy, so nothing here may replace their settings: the default
# settings go in defaults\, and the launcher copies the ones that are missing to user\.
# user\ itself must be there: without it the game keeps its files in %APPDATA%\shadPS4.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_release.ps1 [-Build ..\build] [-Out ..\build\release] [-Extra SOURCE.txt]
param(
    [string]$Build = (Join-Path $PSScriptRoot '..\build'),
    [string]$Out = '',
    [string[]]$Extra = @()  # more files for the top of the zip, such as CI's SOURCE.txt
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$Build = (Resolve-Path $Build).Path
if (-not $Out) { $Out = Join-Path $Build 'release' }
foreach ($f in 'nhl24.exe', 'launcher.exe') {
    if (-not (Test-Path (Join-Path $Build $f))) { throw "$f missing in $Build - build it first" }
}
$versionLine = Select-String -Path (Join-Path $repo 'src\common\port_version.h') -Pattern '^#define NHLPORT_VERSION "([^"]+)"'
if (-not $versionLine) { throw 'NHLPORT_VERSION not found in src\common\port_version.h' }
$version = $versionLine.Matches[0].Groups[1].Value
$built = (Get-Item (Join-Path $Build 'nhl24.exe')).VersionInfo.ProductVersion
if ($built -ne $version) { throw "nhl24.exe is version $built, but port_version.h says $version - rebuild it" }
# anything left over from before would end up in players' downloads
if ((Test-Path $Out) -and (Get-ChildItem $Out -Force)) { throw "$Out is not empty - delete it first" }
New-Item -ItemType Directory -Force $Out | Out-Null

# binaries and launcher pictures
foreach ($exe in 'nhl24.exe', 'launcher.exe') { Copy-Item (Join-Path $Build $exe) $Out }
foreach ($pic in 'background.png', 'btn.png', 'ps4_pad.png') { Copy-Item (Join-Path $repo "launcher\$pic") $Out }
# Visual C++ runtime (nhl24.exe imports these; a PC without them shows "VCRUNTIME140.dll missing")
$redist = Get-ChildItem 'C:\Program Files*\Microsoft Visual Studio\*\*\VC\Redist\MSVC\*\x64\Microsoft.VC14*.CRT' -Directory -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending | Select-Object -First 1
if (-not $redist) { throw 'Visual C++ redistributable folder not found' }
foreach ($dll in 'msvcp140.dll', 'msvcp140_atomic_wait.dll', 'vcruntime140.dll', 'vcruntime140_1.dll') {
    Copy-Item (Join-Path $redist.FullName $dll) $Out
}
# game patches (replaced on update) and default settings (copied by the launcher when missing)
$patches = Join-Path $Out 'user\patches'
$defaults = Join-Path $Out 'defaults\input_config'
New-Item -ItemType Directory -Force $patches, $defaults | Out-Null
Copy-Item (Join-Path $repo 'game_patches\nhl24.xml') $patches
Copy-Item (Join-Path $repo 'release\user\config.json') (Join-Path $Out 'defaults')
foreach ($ini in 'default.ini', 'global.ini') { Copy-Item (Join-Path $repo "release\user\input_config\$ini") $defaults }
Copy-Item (Join-Path $repo 'LICENSE') (Join-Path $Out 'LICENSE.txt')
foreach ($file in $Extra) { Copy-Item -LiteralPath $file $Out }
# readme
@"
NHL24 PC $version
=================

1. Unzip everything into a folder you can save files in, not Program Files.
   Updating? Unzip it over your old folder. Your game, saves and settings are kept.
2. Open launcher.exe, choose Install PKG and pick your own NHL 24. Then do the same for the 1.60 update.
3. Press Play. The first picture takes about half a minute.

To play online (this is a test version, and you need an invite):
1. In the game, press Home and open the Network tab.
2. Type the server's address, tick Play online and press Restart the game now.
3. Choose Create account and enter your invite code.

Help and questions: https://discord.gg/6hXCbkj7n
Source code: https://github.com/TannerHollis/nhl24pc
Based on NHL24 PC by HajDEO (https://github.com/HajDEO/nhl24pc) and shadPS4.
Not affiliated with EA, the NHL or Sony.
"@ | Out-File -Encoding utf8 (Join-Path $Out 'README.txt')

$zip = Join-Path $Build "nhl24-pc-online-v$version-windows.zip"
# Not Compress-Archive: Windows PowerShell's writes folder names with \, which some unzip tools get wrong.
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
if (Test-Path $zip) { Remove-Item -LiteralPath $zip }
$root = (Resolve-Path $Out).Path.TrimEnd('\') + '\'
$archive = [IO.Compression.ZipFile]::Open($zip, 'Create')
try {
    foreach ($file in Get-ChildItem $root -Recurse -File) {
        $name = $file.FullName.Substring($root.Length).Replace('\', '/')
        [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $file.FullName, $name)
    }
} finally { $archive.Dispose() }
'{0} ({1:N1} MB)' -f $zip, ((Get-Item $zip).Length / 1MB)
