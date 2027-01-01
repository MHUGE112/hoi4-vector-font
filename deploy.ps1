param(
    [string]$GameDir = "",
    [switch]$Uninstall
)

$ErrorActionPreference = "Stop"

function Find-Hoi4InstallDir {
    $candidates = @()

    try {
        $steamReg = Get-ItemProperty -Path "HKLM:\SOFTWARE\WOW6432Node\Valve\Steam" -Name "InstallPath" -ErrorAction SilentlyContinue
        if ($steamReg -and $steamReg.InstallPath) {
            $steamRoot = $steamReg.InstallPath
            $candidates += (Join-Path $steamRoot "steamapps\common\Hearts of Iron IV")

            $vdf = Join-Path $steamRoot "steamapps\libraryfolders.vdf"
            if (Test-Path -LiteralPath $vdf) {
                $content = Get-Content -LiteralPath $vdf -Raw
                foreach ($m in [regex]::Matches($content, '"path"\s+"([^"]+)"')) {
                    $lib = $m.Groups[1].Value -replace '\\\\', '\'
                    $candidates += (Join-Path $lib "steamapps\common\Hearts of Iron IV")
                }
            }
        }
    } catch {}

    $candidates += "C:\Program Files (x86)\Steam\steamapps\common\Hearts of Iron IV"

    foreach ($dir in ($candidates | Select-Object -Unique)) {
        if (Test-Path -LiteralPath (Join-Path $dir "hoi4.exe")) {
            return $dir
        }
    }
    return $null
}

if ([string]::IsNullOrWhiteSpace($GameDir)) {
    $GameDir = Find-Hoi4InstallDir
    if (-not $GameDir) {
        throw "Could not auto-detect Hearts of Iron IV. Please pass -GameDir '<path-to-hoi4-folder>'."
    }
}

$target = Join-Path $GameDir "xinput1_3.dll"
$src = Join-Path $PSScriptRoot "build\xinput1_3.dll"

if (Get-Process hoi4 -ErrorAction SilentlyContinue) {
    throw "hoi4.exe is currently running! Please close Hearts of Iron IV before deploying/uninstalling."
}

if ($Uninstall) {
    if (Test-Path -LiteralPath $target) {
        Remove-Item -LiteralPath $target -Force
        Write-Host "[OK] Removed $target"
    } else {
        Write-Host "[INFO] Not installed: $target"
    }
    exit 0
}

if (-not (Test-Path -LiteralPath $src)) {
    throw "Build output not found: $src"
}
if (-not (Test-Path -LiteralPath (Join-Path $GameDir "hoi4.exe"))) {
    throw "hoi4.exe not found in: $GameDir"
}

Copy-Item -LiteralPath $src -Destination $target -Force
Write-Host "[OK] Deployed $src -> $target"
Write-Host "[INFO] Launch HOI4 and press F9 to open the live font selector overlay."
