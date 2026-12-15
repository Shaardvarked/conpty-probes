# Runs one job of the manifest on this runner and leaves its public results in $Out\public.
#
#   ./run.ps1 -Manifest manifest.json -Job j003 -Runner windows-2022 [-Kind normal] [-Out out]
#
# Kind: normal runs the batch here; session0 runs it as SYSTEM in session 0 through a scheduled
# task (registered, started, its completion record and result checked, then removed, and any
# leftover process killed); container runs a kernel32-only smoke test and a loader check in
# nanoserver, the smoke test in servercore, then the batch inside a process-isolated servercore
# container with C:\cp mounted at the same path. Environment facts (the job's own identity, the
# task, images, imports, smoke stages, cleanup) go to raw\environment.jsonl.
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
    [string]$Kind = "normal",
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
if (Test-Path "bin\consmoke.exe") { Copy-Item "bin\consmoke.exe" (Join-Path $root "bin") }
# an AppContainer client (probe restrict) must be able to read and run the binaries
icacls (Join-Path $root "bin") /grant "*S-1-15-2-1:(OI)(CI)RX" /T *> $null
$raw = Join-Path $root "raw"

# ---------- environment records ----------

$envFile = Join-Path $raw "environment.jsonl"
$script:envN = 0
function Add-Env([System.Collections.IDictionary]$fields) {
    $script:envN++
    $r = [ordered]@{ schema = 2; rec = "environment"; row = "-"; probe = "environment"; arm = $Kind; n = $script:envN }
    foreach ($k in $fields.Keys) { $r[$k] = $fields[$k] }
    Add-Content -Path $envFile -Value ($r | ConvertTo-Json -Compress -Depth 4) -Encoding utf8
}
function Get-UserKind([string]$sid) {
    if ($sid -eq "S-1-5-18") { return "system" }
    if ($sid -match "^S-1-5-21-.*-(\d+)$") { return "user-rid-$($Matches[1])" }
    return "other"
}
$me = [Security.Principal.WindowsIdentity]::GetCurrent()
$ilSid = (whoami /groups /fo csv | ConvertFrom-Csv | Where-Object { $_.SID -like "S-1-16-*" } | Select-Object -First 1).SID
Add-Env ([ordered]@{
        what          = "creator"
        user_kind     = Get-UserKind $me.User.Value
        integrity_rid = if ($ilSid) { "0x{0:x8}" -f [int]($ilSid -split "-")[-1] } else { $null }
        session       = (Get-Process -Id $PID).SessionId
        process_arch  = $env:PROCESSOR_ARCHITECTURE
        image_file    = (Get-Process -Id $PID).Path
    })

# ---------- packages, declarations, combinations ----------

$packages = [ordered]@{}
$abi = [ordered]@{}
function Get-Package([string]$v) {
    $dir = Join-Path $root "packages\$v"
    if (-not (Test-Path $dir)) {
        $zip = "$dir.zip"
        # a release not on nuget.org comes from the microsoft/terminal GitHub release that carries it
        $urls = if ($env:PACKAGE_URLS) { $env:PACKAGE_URLS | ConvertFrom-Json } else { $null }
        $alt = if ($urls -and $urls.PSObject.Properties[$v]) { $urls.PSObject.Properties[$v].Value } else { $null }
        $uri = if ($alt) { $alt } else { "$feed/$v/microsoft.windows.console.conpty.$v.nupkg" }
        # a download can fail with a passing gateway error (a 504 in run 49035445073): three tries
        $tries = 0
        while ($true) {
            $tries++
            try { Invoke-WebRequest -Uri $uri -OutFile $zip -UseBasicParsing; break }
            catch { if ($tries -ge 3) { throw }; Start-Sleep -Seconds (15 * $tries) }
        }
        $packages[$v] = [ordered]@{
            tries  = $tries
            source = if ($alt) { "github-release" } else { "nuget" }
            sha256 = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
            size   = (Get-Item $zip).Length
        }
        Expand-Archive -Path $zip -DestinationPath $dir
        $abi[$v] = Get-Abi $dir
    }
    return $dir
}

# The OpenConsole.exe of Windows Terminal release $v (combination host "wt$v"), from the release zip for this
# runner's architecture on GitHub: the stable asset name first, then the Preview one. A release with no zip (those
# before 1.17) gives it from its app bundle instead: the bundle holds one package per architecture, and the package
# holds OpenConsole.exe. Nothing else in the zip or the bundle is used.
function Get-WtHost([string]$v) {
    $dir = Join-Path $root "wthosts\$v"
    $exe = Join-Path $dir "OpenConsole.exe"
    if (-not (Test-Path $exe)) {
        New-Item -ItemType Directory -Force $dir | Out-Null
        $zip = "$dir.zip"
        # one release's tag differs from the version in its asset names: Terminal Preview v1.17.1023 holds 1.17.10234.0
        $tag = if ($v -eq "1.17.10234.0") { "v1.17.1023" } else { "v$v" }
        $base = "https://github.com/microsoft/terminal/releases/download/$tag"
        $asset = $null
        $tries = 0
        $errs = @()
        $names = "Microsoft.WindowsTerminal_${v}_$arch.zip", "Microsoft.WindowsTerminalPreview_${v}_$arch.zip"
        foreach ($b in "", "_Win10") {
            foreach ($p in "WindowsTerminal", "WindowsTerminalPreview") { $names += "Microsoft.$p${b}_${v}_8wekyb3d8bbwe.msixbundle" }
        }
        foreach ($name in $names) {
            # a download can fail with a passing gateway error: three tries per name. Only a 404 moves on to the
            # next name; any other failure ends the search with that error.
            $code = 0
            for ($i = 1; $i -le 3 -and -not $asset; $i++) {
                $tries++
                try { Invoke-WebRequest -Uri "$base/$name" -OutFile $zip -UseBasicParsing; $asset = $name }
                catch {
                    $code = 0
                    if ($_.Exception.Response) { $code = [int]$_.Exception.Response.StatusCode }
                    $errs += "${name}: $($_.Exception.Message)"
                    if ($code -eq 404) { break }
                    if ($i -lt 3) { Start-Sleep -Seconds (15 * $i) }
                }
            }
            if ($asset -or $code -ne 404) { break }
        }
        if (-not $asset) {
            Remove-Item -Force -ErrorAction SilentlyContinue $zip
            throw "no Terminal release zip or bundle for $v ($arch): $($errs -join '; ')"
        }
        $inner = $zip
        $pkgMember = $null
        try {
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        if ($asset -like "*.msixbundle") {
            # the bundle's package for this architecture, written beside the bundle and opened in its turn
            $za = [System.IO.Compression.ZipFile]::OpenRead($zip)
            try {
                $e = @($za.Entries | Where-Object { $_.Name -like "*_$arch.msix" })
                if ($e.Count -ne 1) { throw "$asset holds $($e.Count) packages for $arch" }
                $inner = "$dir.msix"
                [System.IO.Compression.ZipFileExtensions]::ExtractToFile($e[0], $inner, $true)
                $pkgMember = $e[0].FullName
            } finally { $za.Dispose() }
        }
        $za = [System.IO.Compression.ZipFile]::OpenRead($inner)
        try {
            $e = @($za.Entries | Where-Object { $_.Name -eq "OpenConsole.exe" })
            if ($e.Count -ne 1) { throw "$asset holds $($e.Count) OpenConsole.exe" }
            # extracted beside the cache name first, so a failed extraction leaves no OpenConsole.exe behind
            [System.IO.Compression.ZipFileExtensions]::ExtractToFile($e[0], "$exe.tmp", $true)
            $member = $e[0].FullName
            if ($pkgMember) { $member = "$pkgMember!$member" }
        } catch {
            Remove-Item -Force -ErrorAction SilentlyContinue "$exe.tmp"
            throw
        } finally { $za.Dispose() }
        Move-Item -Force "$exe.tmp" $exe
        $info = [ordered]@{
            tries  = $tries
            source = "terminal-release"
            asset  = $asset
            member = $member
            sha256 = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
            size   = (Get-Item $zip).Length
        }
        if ($asset -like "*.msixbundle") {
            # an OpenConsole.exe from an app bundle imports the Visual C++ runtime by name (its package depends on
            # the runtime's own package; the x64 one imports VCRUNTIME140_1.dll too): which of those DLLs System32
            # lacks here is recorded, nothing is installed
            $rt = @("MSVCP140.dll", "MSVCP140_1.dll", "VCRUNTIME140.dll")
            if ($arch -eq "x64") { $rt += "VCRUNTIME140_1.dll" }
            $info.runtime_missing = (@($rt | Where-Object { -not (Test-Path (Join-Path $env:SystemRoot "System32\$_")) }) -join ",")
        }
        $packages["wt$v"] = $info
        } finally {
            # the downloads are not kept: only OpenConsole.exe is used
            Remove-Item -Force -ErrorAction SilentlyContinue $zip, "$dir.msix", "$exe.tmp"
        }
    }
    return $exe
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
        if ($hostV -like "wt*") {
            Copy-Item (Get-WtHost $hostV.Substring(2)) $dir
            $s.openconsole_sha256 = (Get-FileHash (Join-Path $dir "OpenConsole.exe") -Algorithm SHA256).Hash.ToLower()
        } elseif ($hostV -ne "none") {
            $hpkg = Get-Package $hostV
            Copy-Item (Join-Path $hpkg "build\native\runtimes\$arch\OpenConsole.exe") $dir
            $s.openconsole_sha256 = (Get-FileHash (Join-Path $dir "OpenConsole.exe") -Algorithm SHA256).Hash.ToLower()
        }
    } catch {
        $s.ok = $false
        $s.error = $_.Exception.Message
        # Without its OpenConsole.exe beside it, conpty.dll starts the inbox conhost.exe instead, and every row
        # would pass as this combination. With the files removed, loading the DLL fails and the rows fail setup.
        Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $dir "conpty.dll"), (Join-Path $dir "OpenConsole.exe")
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
$exe = Join-Path $root "bin\conprobe.exe"
$t0 = Get-Date
if ($Kind -eq "session0") {
    $tok = [guid]::NewGuid().ToString("N").Substring(0, 12)
    $tn = "conprobe-s0-$tok"
    $done = Join-Path $raw "task-done.txt"
    $argline = "/c `"$exe batch rows=$rowsFile outdir=$raw watchdog=$($m.watchdog_s) > $log 2>&1 & echo $tok> $done`""
    $action = New-ScheduledTaskAction -Execute "$env:SystemRoot\System32\cmd.exe" -Argument $argline -WorkingDirectory $root
    $principal = New-ScheduledTaskPrincipal -UserId "NT AUTHORITY\SYSTEM" -LogonType ServiceAccount -RunLevel Highest
    $settings = New-ScheduledTaskSettingsSet -ExecutionTimeLimit (New-TimeSpan -Minutes 45) -AllowStartIfOnBatteries `
        -DontStopIfGoingOnBatteries -MultipleInstances IgnoreNew
    $reg = $null; $started = $false; $hr = 0
    $taskStart = Get-Date
    try { $reg = Register-ScheduledTask -TaskName $tn -Action $action -Principal $principal -Settings $settings -ErrorAction Stop }
    catch { $hr = $_.Exception.HResult }
    if ($reg) {
        try { Start-ScheduledTask -TaskName $tn -ErrorAction Stop; $started = $true } catch { $hr = $_.Exception.HResult }
    }
    $deadline = (Get-Date).AddSeconds([int]$entry.est_s + 900)
    while ($started -and -not (Test-Path $done) -and (Get-Date) -lt $deadline) { Start-Sleep -Seconds 5 }
    $info = if ($reg) { Get-ScheduledTaskInfo -TaskName $tn -ErrorAction SilentlyContinue } else { $null }
    $doneOk = (Test-Path $done) -and ((Get-Content $done -Raw).Trim() -eq $tok)
    if ($reg) {
        Stop-ScheduledTask -TaskName $tn -ErrorAction SilentlyContinue
        Unregister-ScheduledTask -TaskName $tn -Confirm:$false -ErrorAction SilentlyContinue
    }
    $removed = -not (Get-ScheduledTask -TaskName $tn -ErrorAction SilentlyContinue)
    # Only processes the task could have started: session 0, started after registration. The windows-2025 image
    # runs an OpenConsole of its own in the runner's session before the job starts.
    $left = @(Get-Process -Name conprobe, conchild, OpenConsole -ErrorAction SilentlyContinue |
            Where-Object { $_.SessionId -eq 0 -and $_.StartTime -ge $taskStart })
    $leftNames = ($left | ForEach-Object { "{0}:s{1}:{2:o}" -f $_.ProcessName, $_.SessionId, $_.StartTime.ToUniversalTime() }) -join ","
    $left | Stop-Process -Force -ErrorAction SilentlyContinue
    Add-Env ([ordered]@{
            what               = "session0-task"
            registered         = [bool]$reg
            started            = $started
            error_hresult      = "0x{0:x8}" -f [int]$hr
            completion_record  = $doneOk
            last_task_result   = if ($info) { "0x{0:x8}" -f [int]$info.LastTaskResult } else { $null }
            task_removed       = $removed
            leftover_processes = $left.Count
            leftover_names     = $leftNames
        })
    $batchExit = if ($doneOk) { 0 } else { 1 }
} elseif ($Kind -eq "container" -or $Kind -like "hv-*") {
    # container: process isolation, the runner's own LTSC image; hv-TAG: Hyper-V isolation, image tag TAG
    $ErrorActionPreference = "Continue"
    $build = [int](Get-ItemProperty "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion").CurrentBuild
    if ($Kind -like "hv-*") {
        $tag = $Kind.Substring(3)
        $iso = @("--isolation=hyperv", "--memory", "4g", "--cpu-count", "4")
    } else {
        $tag = if ($build -ge 26100) { "ltsc2025" } else { "ltsc2022" }
        $iso = @("--isolation=process")
    }
    $svc = Get-Service docker -ErrorAction SilentlyContinue
    if ($svc -and $svc.Status -ne "Running") { Start-Service docker -ErrorAction SilentlyContinue }
    $images = [ordered]@{ nanoserver = "mcr.microsoft.com/windows/nanoserver:$tag"; servercore = "mcr.microsoft.com/windows/servercore:$tag" }
    foreach ($name in $images.Keys) {
        $t = Measure-Command { docker pull -q $images[$name] *> $null }
        $ok = $LASTEXITCODE -eq 0
        $ver = if ($ok) { docker run --rm @iso $images[$name] cmd /c ver 2>&1 } else { "" }
        Add-Env ([ordered]@{
                what = "image"; image = $name; tag = $tag; isolation = $iso[0].Substring(12); pull_ok = $ok
                pull_s = [math]::Round($t.TotalSeconds, 1)
                container_build = if ("$ver" -match "\[Version ([0-9.]+)\]") { $Matches[1] } else { $null }
                host_build = "$build"
            })
    }
    # which DLLs that OpenConsole.exe imports by name are absent from the servercore image's System32
    $want = "OLEAUT32.dll", "PROPSYS.dll", "USER32.dll", "GDI32.dll", "SHELL32.dll", "WINMM.dll", "IMM32.dll", "USP10.dll",
        "d2d1.dll", "DWrite.dll", "dxgi.dll", "d3d11.dll", "D3DCOMPILER_47.dll", "icu.dll", "UIAutomationCore.dll"
    $probe = "'$($want -join "','")' | Where-Object { -not (Test-Path (Join-Path `$env:SystemRoot\System32 `$_)) }"
    $gone = docker run --rm @iso $images.servercore powershell -NoProfile -Command $probe 2>$null
    Add-Env ([ordered]@{ what = "image-dlls"; image = "servercore"; tag = $tag; checked = $want.Count
            dlls_missing = (@($gone | Where-Object { $_ }) -join ",") })
    foreach ($b in "consmoke", "conprobe", "conchild") {
        $f = Join-Path $repo "bin\$b.imports.txt"
        $dlls = if (Test-Path $f) { @(Get-Content $f | Where-Object { $_ -match "^\s+(\S+\.dll)\s*$" } | ForEach-Object { $Matches[1].ToLower() } | Sort-Object -Unique) } else { @() }
        Add-Env ([ordered]@{ what = "imports"; binary = $b; dlls = ($dlls -join ",") })
    }
    function Invoke-In([string]$image, [string[]]$cmd) {
        docker run --rm @iso -v "${root}:${root}" $image @cmd *> $null
        return $LASTEXITCODE
    }
    foreach ($name in $images.Keys) {
        $sf = Join-Path $raw "smoke-$name.txt"
        $code = Invoke-In $images[$name] @("$root\bin\consmoke.exe", "out=$sf")
        $stages = if (Test-Path $sf) { @(Get-Content $sf | ForEach-Object { $_ | ConvertFrom-Json }) } else { @() }
        foreach ($st in $stages) {
            $f = [ordered]@{ what = "smoke"; image = $name; exit_code = "0x{0:x8}" -f [int]$code }
            foreach ($p in $st.PSObject.Properties) { $f["smoke_" + $p.Name] = $p.Value }
            Add-Env $f
        }
        if (-not $stages) { Add-Env ([ordered]@{ what = "smoke"; image = $name; exit_code = "0x{0:x8}" -f [int]$code; smoke_stage = "none" }) }
        Remove-Item $sf -ErrorAction SilentlyContinue
        # can the probes themselves load here (they import user32)?
        $lf = Join-Path $raw "loader-$name.txt"
        $code = Invoke-In $images[$name] @($exe, "run", "probe=env", "arm=-", "row=loader", "out=$lf")
        Add-Env ([ordered]@{ what = "loader"; image = $name; binary = "conprobe"; exit_code = "0x{0:x8}" -f [int]$code; wrote_records = (Test-Path $lf) })
        Remove-Item $lf -ErrorAction SilentlyContinue
    }
    docker run --rm @iso -v "${root}:${root}" $images.servercore $exe batch "rows=$rowsFile" "outdir=$raw" "watchdog=$($m.watchdog_s)" > $log
    $batchExit = $LASTEXITCODE
    $leftC = @(docker ps -aq).Count
    docker image rm $images.nanoserver $images.servercore *> $null
    Add-Env ([ordered]@{ what = "container-cleanup"; containers_left = $leftC; images_removed = ($LASTEXITCODE -eq 0) })
    $ErrorActionPreference = "Stop"
} else {
    & $exe batch "rows=$rowsFile" "outdir=$raw" "watchdog=$($m.watchdog_s)" > $log
    $batchExit = $LASTEXITCODE
}
$minutes = [math]::Round(((Get-Date) - $t0).TotalMinutes, 1)
Write-Host "batch: $($entry.rows.Count) arms in $minutes min, exit $batchExit; $(Get-Content $log -Tail 1)"

# ---------- provenance ----------

$cv = Get-ItemProperty "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion"
$jobInfo = [ordered]@{
    job             = $Job
    runner          = $Runner
    kind            = $Kind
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
