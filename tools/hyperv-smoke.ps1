# Whether Hyper-V isolated Windows containers run on this hosted runner, and which older nanoserver
# images (Windows 10 / Server 1809 to 20H2) start under it. Where one starts, the kernel32-only smoke
# test (bin\consmoke.exe) runs inside it, so its inbox conhost hosts a pseudoconsole. Writes chosen
# fields only to $Out\public\hyperv-smoke.json (error text has the machine and user names removed),
# and removes what it pulled.
param([Parameter(Mandatory = $true)][string]$Runner, [string]$Out = "out")
$ErrorActionPreference = "Continue"
$public = Join-Path $Out "public"
$raw = Join-Path $Out "raw"
New-Item -ItemType Directory -Force $public, $raw | Out-Null
$root = (Resolve-Path ".").Path
$cv = Get-ItemProperty "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion"
$own = if ([int]$cv.CurrentBuild -ge 26100) { "ltsc2025" } else { "ltsc2022" }

function Clean([string]$s) {
    if (-not $s) { return $null }
    $s = $s -replace [regex]::Escape($env:COMPUTERNAME), "<machine>" -replace [regex]::Escape($env:USERNAME), "<user>"
    $s = ($s -replace "\s+", " ").Trim()
    if ($s.Length -gt 300) { $s = $s.Substring(0, 300) }
    return $s
}

$r = [ordered]@{
    runner        = $Runner
    image_version = $env:ImageVersion
    os_build      = $cv.CurrentBuild
    os_ubr        = $cv.UBR
}
$cs = Get-CimInstance Win32_ComputerSystem
$cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
$r.hypervisor_present = [bool]$cs.HypervisorPresent
$r.cpu_virtualization_firmware = $cpu.VirtualizationFirmwareEnabled
$r.cpu_vm_monitor_extensions = $cpu.VMMonitorModeExtensions
$r.cpu_slat = $cpu.SecondLevelAddressTranslationExtensions
foreach ($f in "Hyper-V", "Containers") {
    $feat = Get-WindowsFeature -Name $f -ErrorAction SilentlyContinue
    $r["feature_$($f -replace '-', '')"] = if ($feat) { "$($feat.InstallState)" } else { $null }
}
$svc = Get-Service docker -ErrorAction SilentlyContinue
if ($svc -and $svc.Status -ne "Running") { Start-Service docker -ErrorAction SilentlyContinue }
$info = docker info --format "{{json .}}" 2>$null | ConvertFrom-Json -ErrorAction SilentlyContinue
$r.docker_server = if ($info) { $info.ServerVersion } else { $null }
$r.docker_default_isolation = if ($info) { $info.Isolation } else { $null }

$images = @()
foreach ($tag in "1809", "1903", "1909", "2004", "20H2", $own) {
    $image = "mcr.microsoft.com/windows/nanoserver:$tag"
    $e = [ordered]@{ tag = $tag }
    $t = Measure-Command { $pull = docker pull -q $image 2>&1 }
    $e.pull_ok = ($LASTEXITCODE -eq 0)
    $e.pull_s = [math]::Round($t.TotalSeconds, 1)
    if (-not $e.pull_ok) { $e.pull_error = Clean "$pull" }
    if ($e.pull_ok) {
        foreach ($iso in "hyperv", "process") {
            $t = Measure-Command { $ver = docker run --rm "--isolation=$iso" $image cmd /c ver 2>&1 }
            $e["${iso}_ok"] = ($LASTEXITCODE -eq 0)
            $e["${iso}_s"] = [math]::Round($t.TotalSeconds, 1)
            if ("$ver" -match "\[Version ([0-9.]+)\]") { $e["${iso}_build"] = $Matches[1] }
            elseif (-not $e["${iso}_ok"]) { $e["${iso}_error"] = Clean "$ver" }
        }
        foreach ($iso in "hyperv", "process") {
            if (-not $e["${iso}_ok"]) { continue }
            $sf = "smoke-$tag-$iso.txt"
            Remove-Item (Join-Path $raw $sf) -ErrorAction SilentlyContinue
            $t = Measure-Command {
                docker run --rm "--isolation=$iso" -v "${root}:C:\w" $image "C:\w\bin\consmoke.exe" "out=C:\w\out\raw\$sf" *> $null
            }
            $e["${iso}_smoke_exit"] = $LASTEXITCODE
            $e["${iso}_smoke_s"] = [math]::Round($t.TotalSeconds, 1)
            $p = Join-Path $raw $sf
            $e["${iso}_smoke_stages"] = if (Test-Path $p) { @(Get-Content $p | ForEach-Object { $_ | ConvertFrom-Json }) } else { @() }
        }
        docker image rm $image *> $null
    }
    $images += $e
}
$r.images = $images
$r | ConvertTo-Json -Depth 6 | Set-Content -Encoding utf8 (Join-Path $public "hyperv-smoke.json")
Get-Content (Join-Path $public "hyperv-smoke.json")
