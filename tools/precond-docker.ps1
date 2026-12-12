# Preconditions for container probes, on the x64 runners: whether a Windows
# Docker daemon runs here with process isolation, how long the matching LTSC images take to pull,
# and the disk headroom left. Writes chosen fields only (docker info also carries the machine
# name, which is never written) to $Out\public\precond-docker.json, and removes what it pulled.
param([Parameter(Mandatory = $true)][string]$Runner, [string]$Out = "out")
$ErrorActionPreference = "Continue"
$public = Join-Path $Out "public"
New-Item -ItemType Directory -Force $public | Out-Null
$cv = Get-ItemProperty "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion"
$tag = if ([int]$cv.CurrentBuild -ge 26100) { "ltsc2025" } else { "ltsc2022" }
$r = [ordered]@{
    runner        = $Runner
    image_version = $env:ImageVersion
    os_build      = $cv.CurrentBuild
    os_ubr        = $cv.UBR
    elevated      = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)
    tag           = $tag
}
function Free-GB { [ordered]@{ C = [math]::Round((Get-PSDrive C).Free / 1GB, 1); D = if (Get-PSDrive D -ErrorAction SilentlyContinue) { [math]::Round((Get-PSDrive D).Free / 1GB, 1) } else { $null } } }
$r.free_gb_before = Free-GB
$docker = Get-Command docker -ErrorAction SilentlyContinue
$r.docker_on_path = [bool]$docker
if ($docker) {
    $info = docker info --format "{{json .}}" 2>$null | ConvertFrom-Json -ErrorAction SilentlyContinue
    $r.daemon_running = [bool]$info
    if ($info) {
        $r.server_version = $info.ServerVersion
        $r.os_type = $info.OSType
        $r.isolation = $info.Isolation
        $r.storage_driver = $info.Driver
        $r.images_present = $info.Images
        $r.docker_root_drive = if ($info.DockerRootDir) { $info.DockerRootDir.Substring(0, 1) } else { $null }
    }
    foreach ($image in "mcr.microsoft.com/windows/nanoserver:$tag", "mcr.microsoft.com/windows/servercore:$tag") {
        $name = ($image -split "/")[-1] -replace ":", "_"
        $t = Measure-Command { docker pull -q $image *> $null }
        $r["pull_${name}_ok"] = ($LASTEXITCODE -eq 0)
        $r["pull_${name}_s"] = [math]::Round($t.TotalSeconds, 1)
    }
    $t = Measure-Command { $ver = docker run --rm --isolation=process "mcr.microsoft.com/windows/nanoserver:$tag" cmd /c ver 2>&1 }
    $r.run_process_isolation_ok = ($LASTEXITCODE -eq 0)
    $r.run_process_isolation_s = [math]::Round($t.TotalSeconds, 1)
    $r.run_container_build = if ("$ver" -match "\[Version ([0-9.]+)\]") { $Matches[1] } else { $null }
    $r.free_gb_after_pull = Free-GB
    docker image rm "mcr.microsoft.com/windows/nanoserver:$tag" "mcr.microsoft.com/windows/servercore:$tag" *> $null
}
$r | ConvertTo-Json -Depth 4 | Set-Content -Path (Join-Path $public "precond-docker.json") -Encoding utf8
Write-Host "docker: on path $($r.docker_on_path), daemon $($r.daemon_running), process isolation $($r.run_process_isolation_ok)"
exit 0
