# Runs one job of the manifest on this runner and leaves its public results in $Out\public.
#
#   ./run.ps1 -Manifest manifest.json -Job j003 -Runner windows-2022 [-Out out]
#
# Steps: stage every host combination the job's rows need under C:\cp (a fixed path, so console
# titles and paths are the same on every runner); read each package's conpty.h for the ShowHide
# and Clear declarations; write one line per row; run "conprobe batch", which runs each arm in
# its own process and job object; validate the records against the manifest; filter them for
# publication. The log shows counts and failures only. The job fails at the end if the records
# are incomplete or publication is refused; partial evidence is kept either way.
param(
    [Parameter(Mandatory = $true)][string]$Manifest,
    [Parameter(Mandatory = $true)][string]$Job,
    [Parameter(Mandatory = $true)][string]$Runner,
    [string]$Out = "out"
)
$ErrorActionPreference = "Stop"
$arch = if ($env:PROCESSOR_ARCHITECTURE -eq "ARM64") { "arm64" } else { "x64" }
$feed = "https://api.nuget.org/v3-flatcontainer/microsoft.windows.console.conpty"
$root = "C:\cp"
$repo = $PWD.Path

$m = Get-Content $Manifest -Raw | ConvertFrom-Json
# PowerShell names ignore case: $entry, not $job, or it would overwrite the [string]$Job parameter.
$entry = $m.jobs | Where-Object { $_.id -eq $Job }
if (-not $entry) { throw "job $Job is not in the manifest" }
if ($entry.runner -ne $Runner) { throw "job $Job belongs to $($entry.runner), not $Runner" }

if (Test-Path $root) { Remove-Item -Recurse -Force $root }
foreach ($d in "bin", "packages", "combos", "raw") { New-Item -ItemType Directory -Force (Join-Path $root $d) | Out-Null }
Copy-Item "bin\conprobe.exe", "bin\conchild.exe" (Join-Path $root "bin")
$raw = Join-Path $root "raw"

# ---------- packages, declarations, combinations ----------

$packages = [ordered]@{}
$abi = [ordered]@{}
function Get-Package([string]$v) {
    $dir = Join-Path $root "packages\$v"
    if (-not (Test-Path $dir)) {
        $zip = "$dir.zip"
        Invoke-WebRequest -Uri "$feed/$v/microsoft.windows.console.conpty.$v.nupkg" -OutFile $zip -UseBasicParsing
        $packages[$v] = [ordered]@{
            sha256 = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
            size   = (Get-Item $zip).Length
        }
        Expand-Archive -Path $zip -DestinationPath $dir
        $abi[$v] = Get-Abi $dir
    }
    return $dir
}

# The ShowHide and Clear declarations of the package's own header: "BOOL", "bool", "none"
# (not declared) or "unknown" (declared in a form not recognised; the harness will not call it).
function Get-Abi([string]$dir) {
    $h = Get-ChildItem -Path $dir -Recurse -Filter "conpty.h" -ErrorAction SilentlyContinue | Select-Object -First 1
    $r = [ordered]@{ header = $null; showhide = "none"; clear = "none" }
    if (-not $h) { return $r }
    $r.header = $h.FullName.Substring($dir.Length + 1)
    $text = Get-Content $h.FullName -Raw
    foreach ($fn in "ShowHide", "Clear") {
        if ($text -cmatch "${fn}PseudoConsole\s*\(\s*HPCON\s+\w+\s*,\s*(BOOL|bool)\s+\w+\s*\)") {
            $r[$fn.ToLower()] = $Matches[1]
        } elseif ($text -cmatch "${fn}PseudoConsole\s*\(") {
            $r[$fn.ToLower()] = "unknown"
        }
    }
    return $r
}

$staged = [ordered]@{}
$comboArgs = @{}
$innerArgs = @{}
$needed = @($entry.rows | ForEach-Object { $_.combo; if ($_.inner) { $_.inner } }) | Sort-Object -Unique
foreach ($combo in $needed) {
    if ($combo -eq "inbox") { $comboArgs[$combo] = ""; $innerArgs[$combo] = " inner=inbox"; continue }
    $dllV, $hostV = $combo -split "--", 2
    $dir = Join-Path $root "combos\$combo"
    New-Item -ItemType Directory -Force $dir | Out-Null
    $s = [ordered]@{ ok = $true }
    try {
        $pkg = Get-Package $dllV
        Copy-Item (Join-Path $pkg "runtimes\win-$arch\native\conpty.dll") $dir
        $s.dll_sha256 = (Get-FileHash (Join-Path $dir "conpty.dll") -Algorithm SHA256).Hash.ToLower()
        if ($hostV -ne "none") {
            $hpkg = Get-Package $hostV
            Copy-Item (Join-Path $hpkg "build\native\runtimes\$arch\OpenConsole.exe") $dir
            $s.openconsole_sha256 = (Get-FileHash (Join-Path $dir "OpenConsole.exe") -Algorithm SHA256).Hash.ToLower()
        }
    } catch {
        $s.ok = $false
        $s.error = $_.Exception.Message
    }
    $staged[$combo] = $s
    $sh = if ($abi.Contains($dllV)) { $abi[$dllV].showhide } else { "unknown" }
    $comboArgs[$combo] = " dll=$(Join-Path $dir 'conpty.dll') showhide_abi=$sh"
    # a nested arm's inner pseudoconsole: the same staging, passed as idll and iabi
    $innerArgs[$combo] = " inner=$combo idll=$(Join-Path $dir 'conpty.dll') iabi=$sh"
}

# ---------- run ----------

$rows = foreach ($r in $entry.rows) {
    $wd = if ($r.watchdog_s) { " watchdog=$($r.watchdog_s)" } else { "" }
    $inner = if ($r.inner) { $innerArgs[$r.inner] } else { "" }
    "probe=$($r.probe) arm=$($r.arm) row=$($r.row)$($comboArgs[$r.combo])$inner$wd"
}
$rowsFile = Join-Path $root "rows.txt"
Set-Content -Path $rowsFile -Value $rows -Encoding ascii
$log = Join-Path $raw "batch.log"
$t0 = Get-Date
& (Join-Path $root "bin\conprobe.exe") batch "rows=$rowsFile" "outdir=$raw" "watchdog=$($m.watchdog_s)" > $log
$batchExit = $LASTEXITCODE
$minutes = [math]::Round(((Get-Date) - $t0).TotalMinutes, 1)
Write-Host "batch: $($entry.rows.Count) arms in $minutes min, exit $batchExit; $(Get-Content $log -Tail 1)"

# ---------- provenance ----------

$cv = Get-ItemProperty "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion"
$jobInfo = [ordered]@{
    job             = $Job
    runner          = $Runner
    arch            = $arch
    image_os        = $env:ImageOS
    image_version   = $env:ImageVersion
    workflow_sha    = $env:GITHUB_SHA
    run_id          = $env:GITHUB_RUN_ID
    run_attempt     = $env:GITHUB_RUN_ATTEMPT
    os_build        = $cv.CurrentBuild
    os_ubr          = $cv.UBR
    manifest_sha256 = (Get-FileHash $Manifest -Algorithm SHA256).Hash.ToLower()
    versions        = $m.versions
    packages        = $packages
    abi             = $abi
    staged          = $staged
    rows            = @($entry.rows | ForEach-Object {
            [ordered]@{ row = $_.row; combo = $_.combo; inner = $_.inner; probe = $_.probe; arm = $_.arm; repeat = $_.repeat }
        })
}
$jobInfo | ConvertTo-Json -Depth 6 | Set-Content -Path (Join-Path $raw "job.json") -Encoding utf8

# ---------- validate, publish ----------

Push-Location $repo
python tools\validate.py --manifest $Manifest --job $Job --dir $raw --summary (Join-Path $raw "summary.json")
$validExit = $LASTEXITCODE
$public = Join-Path $Out "public"
python tools\publish.py --raw $raw --out $public
$publishExit = $LASTEXITCODE
Pop-Location

if ($validExit -ne 0) { Write-Host "::error::job $Job has incomplete records (see summary.json)" }
if ($publishExit -ne 0) { Write-Host "::error::publication of job $Job was refused (see publish-report.json)" }
if ($validExit -ne 0 -or $publishExit -ne 0) { exit 1 }
