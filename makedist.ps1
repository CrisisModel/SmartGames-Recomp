param(
    [ValidateSet("sg1", "sg2", "sg3", "sgwp", "sgsj", "all")]
    [string]$Game = "all",
    [string]$OutDir = "dist"
)
$ErrorActionPreference = "Stop"

# Package already-built executables + assets into standalone dist\ folders.
# For building directly from your own game dumps or .iso files, use .\recomp.ps1 instead.
$map = @{
    "sg1"  = @{ Exe = "SmartGamesPC1";         Root = "SmartGames - Puzzle Challenge";   Req = @("SGC1D1.DLL"); CopyDF = $false }
    "sg2"  = @{ Exe = "SmartGamesPC2";         Root = "SmartGames - Puzzle Challenge 2"; Req = @("Sgpc2.ppk", "PC2.ICO"); CopyDF = $true }
    "sg3"  = @{ Exe = "SmartGamesPC3";         Root = "SmartGames - Puzzle Challenge 3"; Req = @("Sgpc3.PPK", "pc3.ico"); CopyDF = $true }
    "sgwp" = @{ Exe = "SmartGamesWordPuzzles"; Root = "SGWordPuzzles";                   Req = @("WPMAIN.DLL", "WPPUZZLE.DLL", "WPSFX.DLL", "WPSTART.DLL", "WPWORDS.DLL", "ANAGRAMS.DAT", "CROSWORD.DAT", "WORDMELT.DAT", "WORDSRCH.DAT"); CopyDF = $false }
    "sgsj" = @{ Exe = "SmartGamesStrataJams";  Root = "SGStrataJams";                    Req = @("SJMAIN.DLL", "SJPUZZLE.DLL", "SJSFX.DLL", "SJSTART.DLL", "SGSJ.PAK"); CopyDF = $false }
}

$targets = if ($Game -eq "all") { @("sg1", "sg2", "sg3", "sgwp", "sgsj") } else { @($Game) }
foreach ($g in $targets) {
    $cfg = $map[$g]
    $exePath = "build\$($cfg.Exe).exe"
    if (!(Test-Path $exePath)) { Write-Warning "[$g] $exePath not built yet; skipping."; continue }
    $pkgDir = Join-Path $OutDir $cfg.Exe
    $dataDir = Join-Path $pkgDir "data"
    New-Item -ItemType Directory -Force -Path $dataDir | Out-Null
    Copy-Item -Force $exePath $pkgDir
    if (Test-Path $cfg.Root) {
        foreach ($req in $cfg.Req) {
            $hit = Get-ChildItem -Path $cfg.Root -Recurse -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -ieq $req } | Select-Object -First 1
            if ($hit) { Copy-Item -Force $hit.FullName $dataDir }
        }
        if ($cfg.CopyDF) {
            Get-ChildItem -Path $cfg.Root -Recurse -File -ErrorAction SilentlyContinue | Where-Object { $_.Extension -ieq ".df" } | ForEach-Object { Copy-Item -Force $_.FullName $dataDir }
        }
    }
    Write-Host "[$g] Packaged -> $((Resolve-Path $pkgDir).Path)"
}
