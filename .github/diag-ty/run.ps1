# Run every probe against one msys-2.0.dll.  A red probe neither stops the
# others nor fails the job.
param([string]$Exes, [string]$Dll, [string]$Label)

$ErrorActionPreference = 'Stop'
reg add "HKLM\SOFTWARE\Microsoft\Windows\Windows Error Reporting" /v Disabled /t REG_DWORD /d 1 /f | Out-Null
reg add "HKLM\SOFTWARE\Microsoft\Windows\Windows Error Reporting" /v DontShowUI /t REG_DWORD /d 1 /f | Out-Null

$root = Join-Path $env:RUNNER_TEMP 'diag-root'
$bin = "$root\usr\bin"
New-Item -ItemType Directory -Force $bin, "$root\tmp", "$root\etc", "$root\work" | Out-Null
Copy-Item "$Exes\*.exe" $bin
Copy-Item $Dll "$bin\msys-2.0.dll"
$env:PATH = "$bin;$env:SystemRoot\System32;$env:SystemRoot"

$version = (Get-Item "$bin\msys-2.0.dll").VersionInfo.FileVersion
$sha = (Get-FileHash -Algorithm SHA256 "$bin\msys-2.0.dll").Hash
$side = "SIDE dll=$Label runner=$env:RUNNER_OS-$env:PROCESSOR_ARCHITECTURE version=$version sha256=$sha"
Write-Host $side
$summary = @("### $Label ($env:PROCESSOR_ARCHITECTURE)", '```', $side)

foreach ($t in 'singlestep-nested-handler', 'signal-fork-handler', 'p-siginfo', 'p-fault', 'p-plain') {
  $out = "$root\work\$t.out"; $err = "$root\work\$t.err"
  $p = Start-Process -FilePath "$bin\$t.exe" -WorkingDirectory "$root\work" -NoNewWindow -PassThru `
    -RedirectStandardOutput $out -RedirectStandardError $err
  $null = $p.Handle
  if ($p.WaitForExit(60000)) { $code = '0x{0:x}' -f $p.ExitCode }
  else { taskkill /T /F /PID $p.Id | Out-Null; $code = 'TIMEOUT' }
  $lines = @(Get-Content $out -ErrorAction SilentlyContinue)
  $lines | ForEach-Object { Write-Host $_ }
  Get-Content $err -ErrorAction SilentlyContinue | Select-Object -First 30 | ForEach-Object { Write-Host "STDERR $t $_" }
  Write-Host "EXIT $t $code"
  $summary += @($lines | Where-Object { $_ -like 'RESULT *' }) + "EXIT $t $code"
}
Get-ChildItem "$root\work" -Filter *.stackdump | ForEach-Object {
  Write-Host "STACKDUMP $($_.Name)"; Get-Content $_.FullName | Select-Object -First 20 | ForEach-Object { Write-Host $_ }
}
Add-Content -Encoding utf8 $env:GITHUB_STEP_SUMMARY ($summary + '```')
exit 0
