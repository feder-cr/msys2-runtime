# Run the latency probe against every DLL in turn, five rounds on one machine.
param([string]$Exe, [string]$Dlls)

$ErrorActionPreference = 'Stop'
$names = Get-ChildItem $Dlls -Directory | Sort-Object Name | ForEach-Object Name
$path = $env:PATH
foreach ($n in $names) {
  $bin = Join-Path $env:RUNNER_TEMP "lat\$n\usr\bin"
  New-Item -ItemType Directory -Force $bin | Out-Null
  Copy-Item $Exe $bin
  Copy-Item "$Dlls\$n\msys-2.0.dll" $bin
}
$summary = @("### $env:PROCESSOR_ARCHITECTURE", '```')
foreach ($round in 1..5) {
  foreach ($n in $names) {
    $bin = Join-Path $env:RUNNER_TEMP "lat\$n\usr\bin"
    $env:PATH = "$bin;$env:SystemRoot\System32;$env:SystemRoot"
    $out = "$bin\out.txt"
    $p = Start-Process -FilePath "$bin\p-latency.exe" -WorkingDirectory $bin -NoNewWindow -PassThru -RedirectStandardOutput $out
    $null = $p.Handle
    if (-not $p.WaitForExit(60000)) { taskkill /T /F /PID $p.Id | Out-Null; Write-Host "TIMEOUT $n round $round" }
    Get-Content $out | ForEach-Object {
      if ($_ -like 'LAT *' -or $_ -like 'END *' -or $round -eq 1) { $l = "$n round=$round $_"; Write-Host $l; $summary += $l }
    }
  }
}
$env:PATH = $path
Add-Content -Encoding utf8 $env:GITHUB_STEP_SUMMARY ($summary + '```')
