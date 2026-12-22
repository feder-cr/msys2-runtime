# Run one stress test of winsup/testsuite/stress/cygstress many times against
# several cygwin1.dll in turn, on the same machine.
param([string]$Root, [string]$Dlls, [string]$Test, [int]$Rounds)

$ErrorActionPreference = 'Stop'
$names = Get-ChildItem $Dlls -Directory | Sort-Object Name | ForEach-Object Name
$script = (Resolve-Path .github\diag-ty\cygstress).Path -replace '\\', '/'
New-Item -ItemType Directory -Force logs | Out-Null
$env:PATH = "$Root\bin;$env:SystemRoot\System32;$env:SystemRoot"
$ok = @{}; $bad = @{}; $lines = @()
foreach ($n in $names) { $ok[$n] = 0; $bad[$n] = 0 }
foreach ($round in 1..$Rounds) {
  foreach ($n in $names) {
    for ($i = 0; ; $i++) {
      try { Copy-Item "$Dlls\$n\cygwin1.dll" "$Root\bin\cygwin1.dll" -Force; break }
      catch { if ($i -ge 40) { throw }; Start-Sleep -Milliseconds 500 }
    }
    $log = "logs\$Test-$n-$round.txt"
    cmd /c "`"$Root\bin\bash.exe`" --noprofile --norc -o igncr $script $Test > $log 2>&1"
    Start-Sleep -Milliseconds 1200  # the watchdog of cygstress is still leaving
    $txt = @(Get-Content $log)
    $fail = @($txt | Where-Object { $_ -match "^>>> FAILURE: \S+ $Test " })
    $fatal = @($txt | Where-Object { $_ -match 'fatal error|\*\*\*' } | ForEach-Object { $_.Trim() } | Select-Object -First 3)
    if ($fail) { $bad[$n]++; $r = "FAIL " + ($fail[0] -replace '^[^(]*', '') }
    elseif ($txt -match '^>>> SUCCESS') { $ok[$n]++; $r = 'ok' }
    else { $bad[$n]++; $r = 'NO RESULT' }
    $l = "RES $Test dll=$n round=$round $r $($fatal -join ' | ')"
    Write-Host $l
    if ($r -ne 'ok') { $lines += $l }
  }
}
foreach ($n in $names) { $lines += "SUM $Test dll=$n ok=$($ok[$n]) bad=$($bad[$n])" }
$lines | Where-Object { $_ -like 'SUM *' } | ForEach-Object { Write-Host $_ }
Add-Content -Encoding utf8 $env:GITHUB_STEP_SUMMARY (@("### $Test $env:PROCESSOR_ARCHITECTURE", '```') + $lines + '```')
exit 0
