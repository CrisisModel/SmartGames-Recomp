<#
.SYNOPSIS
    Compiles src\launcher\SmartGamesLauncher.cs into a standalone Windows .exe
    using Windows' built-in .NET Framework 4.x C# compiler (zero external SDKs).
.EXAMPLE
    .\build_launcher.ps1
.EXAMPLE
    .\build_launcher.ps1 -OutExe "dist\SmartGamesLauncher.exe" -Icon "build\sg1.ico"
#>
param(
    [string]$OutExe = "SmartGamesLauncher.exe",
    [string]$Icon = ""
)
$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSCommandPath
if (!$root) { $root = (Get-Location).Path }

$fw = "C:\Windows\Microsoft.NET\Framework64\v4.0.30319"
$csc = Join-Path $fw "csc.exe"
if (!(Test-Path $csc)) {
    $fw = "C:\Windows\Microsoft.NET\Framework\v4.0.30319"
    $csc = Join-Path $fw "csc.exe"
}
if (!(Test-Path $csc)) {
    Write-Error "Could not find built-in .NET Framework 4.x csc.exe on this machine."
    exit 1
}

$wpf = Join-Path $fw "WPF"
$src = Join-Path $root "src\launcher\SmartGamesLauncher.cs"
$outPath = if ([System.IO.Path]::IsPathRooted($OutExe)) { $OutExe } else { Join-Path $root $OutExe }
$outDir = Split-Path -Parent $outPath
if ($outDir -and !(Test-Path $outDir)) { New-Item -ItemType Directory -Force -Path $outDir | Out-Null }

# Pick an icon automatically if user already built one locally
$icoPath = $null
if ($Icon -and (Test-Path $Icon)) {
    $icoPath = (Resolve-Path $Icon).Path
} else {
    foreach ($cand in @("build\sg1.ico", "dist\SmartGamesPC2\data\PC2.ICO", "dist\SmartGamesPC3\data\pc3.ico")) {
        $p = Join-Path $root $cand
        if (Test-Path $p) { $icoPath = $p; break }
    }
}

$cscArgs = @(
    "/nologo",
    "/optimize+",
    "/target:winexe",
    "/platform:x64",
    "/out:$outPath",
    "/r:$(Join-Path $wpf 'PresentationFramework.dll')",
    "/r:$(Join-Path $wpf 'PresentationCore.dll')",
    "/r:$(Join-Path $wpf 'WindowsBase.dll')",
    "/r:$(Join-Path $fw 'System.Xaml.dll')",
    "/r:$(Join-Path $fw 'System.Drawing.dll')",
    "/r:$(Join-Path $fw 'System.Windows.Forms.dll')",
    "/r:$(Join-Path $fw 'System.Web.Extensions.dll')"
)
if ($icoPath) {
    $cscArgs += "/win32icon:$icoPath"
}
$cscArgs += $src

Write-Host "[launcher] Compiling $outPath with built-in .NET csc.exe..."
& $csc @cscArgs
if ($LASTEXITCODE -ne 0) {
    Write-Error "[launcher] Compilation failed (exit $LASTEXITCODE)."
    exit $LASTEXITCODE
}

$exe = Get-Item $outPath
Write-Host "[launcher] SUCCESS! Built $($exe.FullName) ($([Math]::Round($exe.Length / 1KB, 1)) KB)"
