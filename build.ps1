param(
    [ValidateSet("sg1", "sg2", "sg3", "sgwp", "sgsj", "all")]
    [string]$Game = "all",
    [string]$InputDir = "",
    [switch]$Regen
)
$ErrorActionPreference = "Stop"

function Find-Python {
    foreach ($cmd in @("python", "python3", "py")) {
        $found = Get-Command $cmd -ErrorAction SilentlyContinue
        if ($found) { return $cmd }
    }
    Write-Error "Python 3 not found on PATH. Install it with: winget install Python.Python.3.12"
    exit 1
}

function Find-FileCI([string]$Root, [string]$FileName) {
    if (!$Root -or !(Test-Path $Root)) { return $null }
    $hit = Get-ChildItem -Path $Root -Recurse -File -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -ieq $FileName } | Select-Object -First 1
    if ($hit) { return $hit.FullName }
    return $null
}

$py = Find-Python

function Build-Win16Game([string]$g, [string]$InDir) {
    $genDir = "src\generated\$g"
    $objDir = "build\obj\$g"
    $exeOut = switch ($g) {
        "sg1"  { "build\SmartGamesPC1.exe" }
        "sgwp" { "build\SmartGamesWordPuzzles.exe" }
        "sgsj" { "build\SmartGamesStrataJams.exe" }
    }
    $icoOut = "build\$g.ico"

    New-Item -ItemType Directory -Force -Path $objDir | Out-Null

    if ($Regen -or !(Test-Path "$genDir\recomp16_tables.c")) {
        Write-Host "[$g] Running static Win16 x86-16 -> C recompiler..."
        $pyArgs = @("tools\recomp16.py", "--game", $g, "--out", $genDir, "--icon-out", $icoOut)
        if ($InDir) { $pyArgs += @("--input", $InDir) }
        & $py @pyArgs
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }

    $resObj = $null
    $icoUse = if (Test-Path $icoOut) { $icoOut } else { $null }
    if ($icoUse -and (Get-Command "llvm-windres" -ErrorAction SilentlyContinue)) {
        $icoAbs = (Resolve-Path $icoUse).Path -replace '\\', '/'
        Set-Content -Path "build\app_$g.rc" -Value "1 ICON `"$icoAbs`""
        & llvm-windres "build\app_$g.rc" -O coff -o "$objDir\app_res.o"
        if ($LASTEXITCODE -eq 0) { $resObj = "$objDir\app_res.o" }
    }

    $rtSrcs = @(Get-ChildItem "src\runtime16\*.c" | ForEach-Object { $_.FullName })
    $rtSrcs += (Resolve-Path "src\runtime\display.c").Path
    $genSrcs = @(Get-ChildItem "$genDir\*.c" | ForEach-Object { $_.FullName })
    $allSrcs = $rtSrcs + $genSrcs

    $objs = @()
    $jobs = @()
    $maxJobs = [Math]::Max(2, [Environment]::ProcessorCount)
    $hdrs = @("src\runtime16\cpu16.h", "src\runtime\display.h")

    Write-Host "[$g] Compiling $($allSrcs.Count) C translation units (up to $maxJobs parallel)..."

    foreach ($src in $allSrcs) {
        $base = [System.IO.Path]::GetFileNameWithoutExtension($src)
        $obj = "$objDir\$base.o"
        $objs += $obj

        $needsBuild = !(Test-Path $obj)
        if (!$needsBuild) {
            $objTime = (Get-Item $obj).LastWriteTime
            if ((Get-Item $src).LastWriteTime -gt $objTime) { $needsBuild = $true }
            else {
                foreach ($h in $hdrs) {
                    if ((Get-Item $h).LastWriteTime -gt $objTime) { $needsBuild = $true; break }
                }
            }
        }
        if (!$needsBuild) { continue }

        $opt = if ($base -eq "recomp16_tables") { "-O0" } else { "-O2" }
        $args = @($opt, "-c", "-DRUNTIME16", "-Wno-unused-label", "-Wno-parentheses-equality", $src, "-o", $obj)
        $p = Start-Process -FilePath "clang" -ArgumentList $args -NoNewWindow -PassThru
        $null = $p.Handle
        $jobs += ,@($p, $base)

        while ($jobs.Count -ge $maxJobs) {
            $still = @()
            foreach ($j in $jobs) {
                if ($j[0].HasExited) {
                    if ($j[0].ExitCode -ne 0) {
                        Write-Error "[$g] Compilation failed for $($j[1]) (exit $($j[0].ExitCode))"
                        exit 1
                    }
                } else {
                    $still += ,$j
                }
            }
            $jobs = $still
            if ($jobs.Count -ge $maxJobs) { Start-Sleep -Milliseconds 50 }
        }
    }

    foreach ($j in $jobs) {
        $j[0].WaitForExit()
        if ($j[0].ExitCode -ne 0) {
            Write-Error "[$g] Compilation failed for $($j[1]) (exit $($j[0].ExitCode))"
            exit 1
        }
    }

    if ($resObj) { $objs += $resObj }

    Write-Host "[$g] Linking $exeOut (64-bit native x86_64)..."
    & clang -O2 $objs -o $exeOut -mwindows -luser32 -lgdi32 -lwinmm -lcomdlg32 -lm
    if ($LASTEXITCODE -ne 0) {
        Write-Error "[$g] Linking failed!"
        exit 1
    }

    $exe = Get-Item $exeOut
    Write-Host "[$g] SUCCESS! Built $($exe.FullName) ($([Math]::Round($exe.Length / 1MB, 2)) MB)"
}

function Build-PE32Game([string]$g, [string]$InDir) {
    $genDir = "src\generated\$g"
    $objDir = "build\obj\$g"
    $exeOut = if ($g -eq "sg3") { "build\SmartGamesPC3.exe" } else { "build\SmartGamesPC2.exe" }
    $icoName = if ($g -eq "sg3") { "pc3.ico" } else { "PC2.ICO" }
    $defaultRoot = if ($g -eq "sg3") { "SmartGames - Puzzle Challenge 3" } else { "SmartGames - Puzzle Challenge 2" }

    New-Item -ItemType Directory -Force -Path $objDir | Out-Null

    if ($Regen -or !(Test-Path "$genDir\recomp_tables.c")) {
        Write-Host "[$g] Running static x86-32 -> C recompiler..."
        $pyArgs = @("tools\recomp.py", "--game", $g, "--out", $genDir)
        if ($InDir) { $pyArgs += @("--input", $InDir) }
        & $py @pyArgs
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }

    $icoPath = $null
    if ($InDir) { $icoPath = Find-FileCI $InDir $icoName }
    if (!$icoPath) { $icoPath = Find-FileCI $defaultRoot $icoName }
    if (!$icoPath) { $icoPath = Find-FileCI "dumps\$g" $icoName }

    $resObj = $null
    if ($icoPath -and (Get-Command "llvm-windres" -ErrorAction SilentlyContinue)) {
        $icoAbs = (Resolve-Path $icoPath).Path -replace '\\', '/'
        Set-Content -Path "build\app_$g.rc" -Value "1 ICON `"$icoAbs`""
        & llvm-windres "build\app_$g.rc" -O coff -o "$objDir\app_res.o"
        if ($LASTEXITCODE -eq 0) { $resObj = "$objDir\app_res.o" }
    }

    $runtimeSrcs = Get-ChildItem "src\runtime\*.c" | ForEach-Object { $_.FullName }
    $genSrcs = Get-ChildItem "$genDir\*.c" | ForEach-Object { $_.FullName }
    $allSrcs = @($runtimeSrcs) + @($genSrcs)

    $objs = @()
    $jobs = @()
    $maxJobs = [Math]::Max(2, [Environment]::ProcessorCount)

    Write-Host "[$g] Compiling $($allSrcs.Count) C translation units (up to $maxJobs parallel)..."

    foreach ($src in $allSrcs) {
        $base = [System.IO.Path]::GetFileNameWithoutExtension($src)
        $obj = "$objDir\$base.o"
        $objs += $obj

        $needsBuild = !(Test-Path $obj)
        if (!$needsBuild) {
            $objTime = (Get-Item $obj).LastWriteTime
            if ((Get-Item $src).LastWriteTime -gt $objTime) { $needsBuild = $true }
            elseif ($src -like "*\runtime\*" -and ((Get-Item "src\runtime\cpu.h").LastWriteTime -gt $objTime -or (Get-Item "src\runtime\display.h").LastWriteTime -gt $objTime -or (Get-Item "src\runtime\audio.h").LastWriteTime -gt $objTime)) {
                $needsBuild = $true
            }
            elseif ($src -like "*\generated\*" -and (Get-Item "src\runtime\cpu.h").LastWriteTime -gt $objTime) {
                $needsBuild = $true
            }
        }
        if (!$needsBuild) { continue }

        $opt = if ($base -eq "recomp_tables") { "-O0" } else { "-O2" }
        $p = Start-Process -FilePath "clang" -ArgumentList @($opt, "-c", "-Wno-unused-label", "-Wno-parentheses-equality", $src, "-o", $obj) -NoNewWindow -PassThru
        $null = $p.Handle
        $jobs += ,@($p, $base)

        while ($jobs.Count -ge $maxJobs) {
            $still = @()
            foreach ($j in $jobs) {
                if ($j[0].HasExited) {
                    if ($j[0].ExitCode -ne 0) {
                        Write-Error "[$g] Compilation failed for $($j[1]) (exit $($j[0].ExitCode))"
                        exit 1
                    }
                } else {
                    $still += ,$j
                }
            }
            $jobs = $still
            if ($jobs.Count -ge $maxJobs) { Start-Sleep -Milliseconds 50 }
        }
    }

    foreach ($j in $jobs) {
        $j[0].WaitForExit()
        if ($j[0].ExitCode -ne 0) {
            Write-Error "[$g] Compilation failed for $($j[1]) (exit $($j[0].ExitCode))"
            exit 1
        }
    }

    if ($resObj) { $objs += $resObj }

    Write-Host "[$g] Linking $exeOut (64-bit native x86_64)..."
    & clang -O2 $objs -o $exeOut -mwindows -luser32 -lgdi32 -lwinmm -lcomdlg32 -lm
    if ($LASTEXITCODE -ne 0) {
        Write-Error "[$g] Linking failed!"
        exit 1
    }

    $exe = Get-Item $exeOut
    Write-Host "[$g] SUCCESS! Built $($exe.FullName) ($([Math]::Round($exe.Length / 1MB, 2)) MB)"
}

if ($Game -eq "all") {
    Build-Win16Game "sg1" $InputDir
    Build-PE32Game "sg2" $InputDir
    Build-PE32Game "sg3" $InputDir
    Build-Win16Game "sgwp" $InputDir
    Build-Win16Game "sgsj" $InputDir
} elseif ($Game -in @("sg1", "sgwp", "sgsj")) {
    Build-Win16Game $Game $InputDir
} else {
    Build-PE32Game $Game $InputDir
}
