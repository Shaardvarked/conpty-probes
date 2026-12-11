# Runs the probes for one group of host combinations and writes all results to one JSON-lines
# file. Every probe runs in its own process, so one that hangs or crashes does not lose the others.
#
# Groups:
#   inbox          kernel32's pseudoconsole and the inbox conhost.exe; every probe
#   matched:V      conpty.dll and OpenConsole.exe from release V of the NuGet package
#                  Microsoft.Windows.Console.ConPTY; every probe
#   dll:V          release V's conpty.dll with no OpenConsole.exe (it falls back to the inbox
#                  conhost.exe), then with every other release's OpenConsole.exe; a shorter set
#
# -Versions lists every release (comma-separated); dll:V pairs V's DLL with each of them.
param(
    [string]$Out = "results.jsonl",
    [string]$Group = "inbox",
    [string]$Versions = "",
    [int]$Repeat = 3,
    [int]$TimeoutSeconds = 240
)
$ErrorActionPreference = "Stop"
$arch = if ($env:PROCESSOR_ARCHITECTURE -eq "ARM64") { "arm64" } else { "x64" }
$feed = "https://api.nuget.org/v3-flatcontainer/microsoft.windows.console.conpty"

function Get-Package([string]$v) {
    $dir = Join-Path $PWD "packages\$v"
    if (-not (Test-Path $dir)) {
        $zip = Join-Path $PWD "packages\$v.zip"
        New-Item -ItemType Directory -Force (Split-Path $zip) | Out-Null
        Invoke-WebRequest -Uri "$feed/$v/microsoft.windows.console.conpty.$v.nupkg" -OutFile $zip
        Expand-Archive -Path $zip -DestinationPath $dir
    }
    return $dir
}

# A folder holding release $dllVersion's conpty.dll and, unless $hostVersion is "none", release
# $hostVersion's OpenConsole.exe beside it. Returns the DLL's full path.
function New-Combo([string]$dllVersion, [string]$hostVersion) {
    $dir = Join-Path $PWD "combos\$dllVersion--$hostVersion"
    New-Item -ItemType Directory -Force $dir | Out-Null
    $pkg = Get-Package $dllVersion
    Copy-Item (Join-Path $pkg "runtimes\win-$arch\native\conpty.dll") $dir
    if ($hostVersion -ne "none") {
        $hostPkg = Get-Package $hostVersion
        Copy-Item (Join-Path $hostPkg "build\native\runtimes\$arch\OpenConsole.exe") $dir
    }
    return (Join-Path $dir "conpty.dll")
}

function Invoke-Probes([string[]]$names, [int]$runs, [string]$combo, [string]$dll) {
    if ($dll) { $env:CONPROBE_DLL = $dll } else { Remove-Item Env:CONPROBE_DLL -ErrorAction SilentlyContinue }
    foreach ($name in $names) {
        $n = if ($name -in @("env", "render", "render1", "render1-noanswer", "asuser", "quickexit", "stdio", "leak")) { 1 } else { $runs }
        for ($run = 1; $run -le $n; $run++) {
            $stdout = "out-$name-$run.jsonl"
            $stderr = "err-$name-$run.txt"
            $proc = Start-Process -FilePath "bin\conprobe.exe" -ArgumentList $name -NoNewWindow -PassThru `
                -RedirectStandardOutput $stdout -RedirectStandardError $stderr
            $tail = ',"run":' + $run + ',"combo":"' + $combo + '"}'
            if (-not $proc.WaitForExit($TimeoutSeconds * 1000)) {
                $proc.Kill()
                Add-Content -Path $Out -Value ('{"probe":"' + $name + '","variant":"-","error":"timed out after ' +
                    $TimeoutSeconds + ' s"' + $tail)
            }
            foreach ($line in Get-Content $stdout -ErrorAction SilentlyContinue) {
                if ($line.StartsWith("{")) {
                    Add-Content -Path $Out -Value ($line.Substring(0, $line.Length - 1) + $tail)
                }
            }
            $err = Get-Content $stderr -Raw -ErrorAction SilentlyContinue
            if ($err) { Write-Host "stderr of $name run $run ($combo): $err" }
        }
    }
}

$full = @("env", "eof", "closeinput", "ctrl", "render", "ops", "asuser", "quickexit", "ownerdeath", "stdio", "leak")
$short = @("env", "eof", "closeinput", "ctrl", "render1", "render1-noanswer", "ops", "asuser", "quickexit", "ownerdeath")
Remove-Item -ErrorAction SilentlyContinue $Out
$kind, $version = $Group -split ":", 2
switch ($kind) {
    "inbox" { Invoke-Probes $full $Repeat "inbox" $null }
    "matched" { Invoke-Probes $full $Repeat "$version--$version" (New-Combo $version $version) }
    "dll" {
        $hosts = @("none") + @($Versions -split "," | Where-Object { $_ -and $_ -ne $version })
        foreach ($h in $hosts) { Invoke-Probes $short 1 "$version--$h" (New-Combo $version $h) }
    }
    default { throw "unknown group $Group" }
}
Get-Content $Out
