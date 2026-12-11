# Runs every probe in its own process, so that one probe that hangs or crashes does not lose
# the others, and writes all results to one JSON-lines file.
param(
    [string]$Out = "results.jsonl",
    [int]$Repeat = 3,
    [int]$TimeoutSeconds = 240
)
$probes = @(
    @{ Name = "env";        Runs = 1 },
    @{ Name = "eof";        Runs = $Repeat },
    @{ Name = "closeinput"; Runs = $Repeat },
    @{ Name = "ctrl";       Runs = $Repeat },
    @{ Name = "render";     Runs = 1 },
    @{ Name = "ownerdeath"; Runs = $Repeat },
    @{ Name = "stdio";      Runs = 1 },
    @{ Name = "leak";       Runs = 1 }
)
Remove-Item -ErrorAction SilentlyContinue $Out
foreach ($p in $probes) {
    for ($run = 1; $run -le $p.Runs; $run++) {
        $stdout = "out-$($p.Name)-$run.jsonl"
        $stderr = "err-$($p.Name)-$run.txt"
        $proc = Start-Process -FilePath "bin\conprobe.exe" -ArgumentList $p.Name -NoNewWindow -PassThru `
            -RedirectStandardOutput $stdout -RedirectStandardError $stderr
        if (-not $proc.WaitForExit($TimeoutSeconds * 1000)) {
            $proc.Kill()
            $line = '{"probe":"' + $p.Name + '","variant":"-","run":' + $run +
                ',"error":"timed out after ' + $TimeoutSeconds + ' s"}'
            Add-Content -Path $Out -Value $line
        }
        foreach ($line in Get-Content $stdout -ErrorAction SilentlyContinue) {
            if ($line.StartsWith("{")) {
                Add-Content -Path $Out -Value ($line.Substring(0, $line.Length - 1) + ',"run":' + $run + '}')
            }
        }
        $err = Get-Content $stderr -Raw -ErrorAction SilentlyContinue
        if ($err) { Write-Host "stderr of $($p.Name) run ${run}: $err" }
    }
}
Get-Content $Out
