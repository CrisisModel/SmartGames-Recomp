<#
.SYNOPSIS
    Turnkey Smart Games (PC1/PC2/PC3/Word Puzzles/StrataJams) Recompiler & Packager.
.DESCRIPTION
    Builds native 64-bit Windows executables and ready-to-play portable folders
    directly from your own legitimate game dumps (extracted folder, mounted CD-ROM
    drive, or .iso image file).
.EXAMPLE
    .\recomp.ps1 -Source "C:\Games\SmartGames3.iso"
.EXAMPLE
    .\recomp.ps1 -Source "D:\"
.EXAMPLE
    .\recomp.ps1 -Game sgwp -Source "C:\Dumps\SGWordPuzzles.iso" -OutDir "C:\Games"
.EXAMPLE
    .\recomp.ps1
    (Auto-discovers dumps/ISOs in .\dumps\ or workspace dump folders)
#>
param(
    [ValidateSet("auto", "sg1", "sg2", "sg3", "sgwp", "sgsj")]
    [string]$Game = "auto",
    [string]$Source = "",
    [string]$OutDir = "dist",
    [switch]$SkipVerify
)
$ErrorActionPreference = "Stop"

# ---------------- Prerequisite Check ----------------
$py = $null
foreach ($cmd in @("python", "python3", "py")) {
    if (Get-Command $cmd -ErrorAction SilentlyContinue) { $py = $cmd; break }
}
if (!$py) {
    Write-Error "Python 3 is required. Install it with: winget install Python.Python.3.12"
    exit 1
}
if (!(Get-Command "clang" -ErrorAction SilentlyContinue)) {
    Write-Error "LLVM-MinGW Clang (x86_64-w64-windows-gnu) is required. Install it with: winget install MartinStorsjo.LLVM-MinGW.UCRT"
    exit 1
}

function Find-FileCI([string]$Root, [string]$FileName) {
    $hit = Get-ChildItem -Path $Root -Recurse -File -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -ieq $FileName } | Select-Object -First 1
    if ($hit) { return $hit.FullName }
    return $null
}

function Detect-Game([string]$Dir) {
    if (Find-FileCI $Dir "sgpc3.exe") { return "sg3" }
    if (Find-FileCI $Dir "Sgpc2.exe") { return "sg2" }
    if (Find-FileCI $Dir "SGC1.EXE")  { return "sg1" }
    if (Find-FileCI $Dir "SGWP1.EXE") { return "sgwp" }
    if (Find-FileCI $Dir "SGSJ.EXE")  { return "sgsj" }
    return $null
}

function Process-Dump([string]$SrcPath, [string]$RequestedGame) {
    $absSrc = (Resolve-Path $SrcPath).Path
    $workDir = $absSrc
    $tempExtract = $null

    if ((Test-Path $absSrc -PathType Leaf) -and ($absSrc -imatch '\.iso$')) {
        $tempExtract = Join-Path "build\iso_tmp" ([System.IO.Path]::GetFileNameWithoutExtension($absSrc) + "_" + [Guid]::NewGuid().ToString("N").Substring(0, 8))
        New-Item -ItemType Directory -Force -Path $tempExtract | Out-Null
        Write-Host "Extracting ISO image: $absSrc ..."
        & $py "tools\extract_iso.py" $absSrc $tempExtract
        if ($LASTEXITCODE -ne 0) {
            Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $tempExtract
            exit $LASTEXITCODE
        }
        $workDir = $tempExtract
    } elseif (!(Test-Path $absSrc -PathType Container)) {
        Write-Error "Source must be a directory, CD-ROM drive, or .iso file: $absSrc"
        exit 1
    }

    try {
        $g = if ($RequestedGame -eq "auto") { Detect-Game $workDir } else { $RequestedGame }
        if (!$g) {
            Write-Error "Could not identify a supported Smart Games title inside '$absSrc' (expected SGC1.EXE, Sgpc2.exe, sgpc3.exe, SGWP1.EXE, or SGSJ.EXE)."
            exit 1
        }
        Write-Host "`n============================================================"
        Write-Host " Building $($g.ToUpper()) from: $absSrc"
        Write-Host "============================================================"

        & powershell -NoProfile -ExecutionPolicy Bypass -File "build.ps1" -Game $g -InputDir $workDir -Regen
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

        # Package ready-to-play portable folder
        $pkgName = switch ($g) {
            "sg1"  { "SmartGamesPC1" }
            "sg2"  { "SmartGamesPC2" }
            "sg3"  { "SmartGamesPC3" }
            "sgwp" { "SmartGamesWordPuzzles" }
            "sgsj" { "SmartGamesStrataJams" }
        }
        $exeSrc = "build\$pkgName.exe"
        $pkgDir = Join-Path $OutDir $pkgName
        $dataDir = Join-Path $pkgDir "data"
        New-Item -ItemType Directory -Force -Path $dataDir | Out-Null
        Copy-Item -Force $exeSrc $pkgDir

        $copied = @()
        if ($g -eq "sg1") {
            $dll = Find-FileCI $workDir "SGC1D1.DLL"
            if (!$dll) { Write-Error "[sg1] Missing required asset SGC1D1.DLL in dump!"; exit 1 }
            Copy-Item -Force $dll $dataDir
            $copied += (Split-Path $dll -Leaf)
        } elseif ($g -eq "sgwp") {
            foreach ($req in @("WPMAIN.DLL", "WPPUZZLE.DLL", "WPSFX.DLL", "WPSTART.DLL", "WPWORDS.DLL", "ANAGRAMS.DAT", "CROSWORD.DAT", "WORDMELT.DAT", "WORDSRCH.DAT")) {
                $f = Find-FileCI $workDir $req
                if (!$f) { Write-Error "[sgwp] Missing required asset $req in dump!"; exit 1 }
                Copy-Item -Force $f $dataDir
                $copied += (Split-Path $f -Leaf)
            }
        } elseif ($g -eq "sgsj") {
            foreach ($req in @("SJMAIN.DLL", "SJPUZZLE.DLL", "SJSFX.DLL", "SJSTART.DLL", "SGSJ.PAK")) {
                $f = Find-FileCI $workDir $req
                if (!$f) { Write-Error "[sgsj] Missing required asset $req in dump!"; exit 1 }
                Copy-Item -Force $f $dataDir
                $copied += (Split-Path $f -Leaf)
            }
        } elseif ($g -eq "sg2") {
            foreach ($req in @("Sgpc2.ppk", "PC2.ICO")) {
                $f = Find-FileCI $workDir $req
                if ($f) { Copy-Item -Force $f $dataDir; $copied += (Split-Path $f -Leaf) }
                elseif ($req -ieq "Sgpc2.ppk") { Write-Error "[sg2] Missing required asset Sgpc2.ppk in dump!"; exit 1 }
            }
            $dfs = Get-ChildItem -Path $workDir -Recurse -File -ErrorAction SilentlyContinue | Where-Object { $_.Extension -ieq ".df" }
            foreach ($df in $dfs) { Copy-Item -Force $df.FullName $dataDir; $copied += $df.Name }
        } elseif ($g -eq "sg3") {
            foreach ($req in @("Sgpc3.PPK", "pc3.ico")) {
                $f = Find-FileCI $workDir $req
                if ($f) { Copy-Item -Force $f $dataDir; $copied += (Split-Path $f -Leaf) }
                elseif ($req -ieq "Sgpc3.PPK") { Write-Error "[sg3] Missing required asset Sgpc3.PPK in dump!"; exit 1 }
            }
            $dfs = Get-ChildItem -Path $workDir -Recurse -File -ErrorAction SilentlyContinue | Where-Object { $_.Extension -ieq ".df" }
            foreach ($df in $dfs) { Copy-Item -Force $df.FullName $dataDir; $copied += $df.Name }
        }

        Write-Host "[$g] Packaged portable game -> $((Resolve-Path $pkgDir).Path)"
        Write-Host "[$g] Copied $($copied.Count) runtime data file(s) into data\: $($copied -join ', ')"

        if (!$SkipVerify -and ($g -eq "sg2" -or $g -eq "sg3")) {
            $pkgExe = Join-Path $pkgDir "$pkgName.exe"
            Write-Host "[$g] Running 20-module PDL attach self-test..."
            $p = Start-Process -FilePath $pkgExe -ArgumentList "--test-pdls" -RedirectStandardOutput "build\verify_out.txt" -RedirectStandardError "build\verify_err.txt" -PassThru
            $null = $p.Handle
            $ok = $p.WaitForExit(15000)
            if (!$ok -or $p.ExitCode -ne 0) {
                if (!$ok) { $p.Kill() }
                Get-Content "build\verify_err.txt" -ErrorAction SilentlyContinue
                Write-Error "[$g] Self-test failed (exit $($p.ExitCode))"
                exit 1
            }
            $last = Get-Content "build\verify_out.txt" | Select-Object -Last 1
            Write-Host "[$g] Self-test PASSED: $last"
            Remove-Item -Force -ErrorAction SilentlyContinue "build\verify_out.txt", "build\verify_err.txt"
        }

        Write-Host "[$g] READY TO PLAY! Run: $(Join-Path $pkgDir "$pkgName.exe")"
    } finally {
        if ($tempExtract -and (Test-Path $tempExtract)) {
            Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $tempExtract
        }
    }
}

# ---------------- Main Dispatch ----------------
if ($Source) {
    Process-Dump $Source $Game
} else {
    # Auto-discover dumps in .\dumps\ (subfolders or .iso files), or fallback to .\SmartGames - Puzzle Challenge*\
    $candidates = @()
    if (Test-Path "dumps") {
        $candidates += Get-ChildItem "dumps" | Where-Object { $_.PSIsContainer -or $_.Extension -ieq ".iso" } | ForEach-Object { $_.FullName }
    }
    if ($candidates.Count -eq 0) {
        foreach ($d in @("SmartGames - Puzzle Challenge", "SmartGames - Puzzle Challenge 2", "SmartGames - Puzzle Challenge 3", "SGWordPuzzles", "SGStrataJams")) {
            if (Test-Path $d) { $candidates += (Resolve-Path $d).Path }
        }
    }
    if ($candidates.Count -eq 0) {
        Write-Host "No game dumps found automatically."
        Write-Host ""
        Write-Host "Usage:"
        Write-Host "  .\recomp.ps1 -Source `"C:\path\to\game_folder_or_cd_drive_or_file.iso`""
        Write-Host "  Or place your game folders or .iso dumps inside .\dumps\ and run .\recomp.ps1"
        exit 1
    }

    $built = 0
    foreach ($c in $candidates) {
        if ($Game -ne "auto") {
            # Filter if user asked for a specific game while scanning dumps
            $isIso = (Test-Path $c -PathType Leaf) -and ($c -imatch '\.iso$')
            if (!$isIso) {
                $det = Detect-Game $c
                if ($det -ne $Game) { continue }
            }
        }
        Process-Dump $c $Game
        $built++
    }
    if ($built -eq 0) {
        Write-Error "No dump matching -Game $Game was found."
        exit 1
    }
}
