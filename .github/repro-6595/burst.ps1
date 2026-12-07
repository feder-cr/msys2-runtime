# Burst lane: bash spins in shell arithmetic with its main thread on core 1 at
# the lowest priority and its signal thread on core 2.  A hog pinned to core 1
# is released K times; 100 ms after each release one SIGUSR1 is sent from a
# sender on core 0.  The main thread therefore gets signals while it is
# starved, so that the 10 ms wait of interrupt_now can time out.
param(
  [Parameter(Mandatory)] [string] $Variant,
  [Parameter(Mandatory)] [int] $Runs,
  [Parameter(Mandatory)] [int] $K,
  [Parameter(Mandatory)] [int] $BusyMs,
  [Parameter(Mandatory)] [int] $RunTimeoutSec,
  [Parameter(Mandatory)] [string] $OutDir,
  [int] $Lane = 1,
  [string] $BashExe = 'C:\Program Files\Git\usr\bin\bash.exe'
)
$ErrorActionPreference = 'Stop'
if ([Environment]::ProcessorCount -lt 3) { throw 'burst needs at least 3 cores' }
$workloadFile = (Join-Path $PSScriptRoot 'workload-burst.sh').Replace('\', '/')

New-Item -ItemType Directory -Force $OutDir | Out-Null
$csv = Join-Path $OutDir "runs-lane$Lane.csv"
'variant,profile,lane,run,iters_done,exit_hex,class,stackdumps,subfails,secs,ev_a,ev_b,ev_other,ev_handler,ev_nonmain,last_case,signals,winpid' |
  Set-Content -Encoding ascii $csv

# Keep this controller away from cores 1 and 2.
try {
  $ctl = [System.Diagnostics.Process]::GetCurrentProcess()
  $ctl.ProcessorAffinity = [IntPtr]($(if ([Environment]::ProcessorCount -gt 3) { 0x9 } else { 0x1 }))
} catch { Write-Host "controller affinity not set: $_" }

function Start-Piped([string[]]$argv, [string]$dir, [bool]$stdin, [string]$diagLog = '') {
  $psi = [System.Diagnostics.ProcessStartInfo]::new($BashExe)
  foreach ($a in $argv) { $psi.ArgumentList.Add($a) }
  $psi.WorkingDirectory = $dir
  $psi.UseShellExecute = $false
  $psi.RedirectStandardOutput = $true
  $psi.RedirectStandardError = $true
  $psi.RedirectStandardInput = $true
  $psi.Environment['MSYS'] = 'error_start:disabled'
  # The instrumented DLL appends its events here; other DLLs ignore it.
  if ($diagLog) { $psi.Environment['TF6595_LOG'] = $diagLog }
  $p = [System.Diagnostics.Process]::Start($psi)
  if (-not $stdin) { $p.StandardInput.Close() }
  return $p
}

for ($r = 1; $r -le $Runs; $r++) {
  $dir = Join-Path $OutDir "burst-L$Lane-r$r"
  New-Item -ItemType Directory -Force $dir | Out-Null
  $evName = "tf6595-$Variant-L$Lane-r$r-$PID"
  $ev = [System.Threading.EventWaitHandle]::new($false, [System.Threading.EventResetMode]::AutoReset, $evName)
  $hog = $null; $sender = $null
  $sw = [Diagnostics.Stopwatch]::StartNew()
  $p = Start-Piped @('--noprofile', '--norc', $workloadFile) $dir $false (Join-Path $dir 'tf6595.log')
  $winPid = $p.Id
  try { $p.ProcessorAffinity = [IntPtr]0x6 } catch { Write-Host "bash affinity: $_" }
  $outT = $p.StandardOutput.ReadToEndAsync()
  $errT = $p.StandardError.ReadToEndAsync()
  $note = ''
  $senderExit = $null
  $pidFile = Join-Path $dir 'pid'
  $posixPid = $null
  $until = (Get-Date).AddSeconds(10)
  while ((Get-Date) -lt $until -and -not $p.HasExited) {
    if (Test-Path $pidFile) {
      $t = (Get-Content $pidFile -ErrorAction SilentlyContinue | Select-Object -First 1)
      if ($t -match '^\d+$') { $posixPid = $t; break }
    }
    Start-Sleep -Milliseconds 20
  }
  if (-not $posixPid) {
    $note = 'no pid file'
  } else {
    # Main thread (earliest) -> core 1, lowest; every other thread -> core 2, highest.
    $until = (Get-Date).AddSeconds(3)
    do {
      $p.Refresh()
      $ths = @($p.Threads | Sort-Object StartTime)
      if ($ths.Count -ge 2) { break }
      Start-Sleep -Milliseconds 20
    } while ((Get-Date) -lt $until)
    for ($k = 0; $k -lt $ths.Count; $k++) {
      try {
        if ($k -eq 0) { $ths[$k].ProcessorAffinity = [IntPtr]0x2; $ths[$k].PriorityLevel = 'Lowest' }
        else { $ths[$k].ProcessorAffinity = [IntPtr]0x4; $ths[$k].PriorityLevel = 'Highest' }
      } catch { Write-Host "thread $k setup: $_" }
    }
    # The hog: pinned to core 1, normal class and level, spins BusyMs per release.
    $ready = Join-Path $dir 'hogready'
    $hogScript = @"
`$e = [System.Threading.EventWaitHandle]::new(`$false, [System.Threading.EventResetMode]::AutoReset, '$evName')
Set-Content -Path '$ready' -Value 1
while (`$true) {
  [void]`$e.WaitOne()
  `$s = [System.Diagnostics.Stopwatch]::StartNew()
  while (`$s.ElapsedMilliseconds -lt $BusyMs) { }
}
"@
    $enc = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($hogScript))
    $hog = Start-Process pwsh -ArgumentList '-NoProfile', '-NonInteractive', '-EncodedCommand', $enc -PassThru -WindowStyle Hidden
    try { $hog.ProcessorAffinity = [IntPtr]0x2; $hog.PriorityClass = 'Normal' } catch { Write-Host "hog setup: $_" }
    $until = (Get-Date).AddSeconds(30)
    while (-not (Test-Path $ready) -and (Get-Date) -lt $until) { Start-Sleep -Milliseconds 50 }
    Start-Sleep -Milliseconds 300
    $hog.Refresh()
    foreach ($t in $hog.Threads) { try { $t.PriorityLevel = 'Normal' } catch { } }
    # The sender: a bash on core 0 sending one SIGUSR1 per input line.
    $sender = Start-Piped @('--noprofile', '--norc', '-c', "while read -r x; do kill -USR1 $posixPid || exit 3; done") $dir $true
    try { $sender.ProcessorAffinity = [IntPtr]0x1 } catch { Write-Host "sender affinity: $_" }
    $sOutT = $sender.StandardOutput.ReadToEndAsync()
    $sErrT = $sender.StandardError.ReadToEndAsync()
    $sender.StandardInput.AutoFlush = $true
    Start-Sleep -Milliseconds 500
    for ($c = 1; $c -le $K; $c++) {
      if ($p.HasExited) { $note = "bash exited before burst $c"; break }
      [void]$ev.Set()
      Start-Sleep -Milliseconds 100
      try { $sender.StandardInput.WriteLine('x') } catch { $note = "sender stdin closed at burst $c"; break }
      Start-Sleep -Milliseconds ($BusyMs + 400)
    }
  }
  New-Item -ItemType File -Force (Join-Path $dir 'stop') | Out-Null
  if ($sender) { try { $sender.StandardInput.Close() } catch { } }
  $hang = -not $p.WaitForExit($RunTimeoutSec * 1000)
  if ($hang) { try { $p.Kill($true) } catch { }; $p.WaitForExit(10000) | Out-Null }
  $sw.Stop()
  if ($sender) {
    if ($sender.WaitForExit(5000)) { $senderExit = $sender.ExitCode } else { try { $sender.Kill($true) } catch { } }
  }
  if ($hog) { try { $hog.Kill($true) } catch { } }
  $ev.Dispose()
  [void]$outT.Wait(5000); [void]$errT.Wait(5000)
  $out = if ($outT.IsCompleted) { $outT.Result } else { '' }
  $err = if ($errT.IsCompleted) { $errT.Result } else { '' }
  $code = $null; $icode = $null; $hex = ''
  if (-not $hang) {
    $icode = [int]$p.ExitCode
    $code = [BitConverter]::ToUInt32([BitConverter]::GetBytes($icode), 0)
    $hex = '0x{0:X8}' -f $code
  }
  Set-Content -Encoding utf8 (Join-Path $dir 'stdout.txt') $out
  Set-Content -Encoding utf8 (Join-Path $dir 'stderr.txt') $err
  $iters = 0; $sig = 0
  if ($out -match 'DONE i=(\d+) n=(\d+)') { $iters = [int64]$Matches[1]; $sig = [int]$Matches[2] }
  $dumps = @(Get-ChildItem $dir -Filter '*.stackdump' -ErrorAction SilentlyContinue).Count
  $segvText = $err -match 'Segmentation fault|Bad system call|Illegal instruction'
  $class =
    if ($hang) { 'hang' }
    elseif ($icode -eq 0x80000004) { 'singlestep' }
    elseif ($icode -in 139, 11, 0xC0000005, 0x8B) { 'sigsegv' }
    elseif ($code -eq 0 -and $out -match 'DONE') { 'clean' }
    elseif ($segvText) { 'sigsegv' }
    else { "other_$hex" }
  # Events of the instrumented DLL: those of the target bash itself and those of its children.
  $ea = 0; $eb = 0; $eo = 0; $eh = 0; $en = 0; $last = ''
  $diag = Join-Path $dir 'tf6595.log'
  if (Test-Path $diag) {
    foreach ($l in Get-Content $diag) {
      if ($l -notmatch '^TF6595 winpid=(\d+) .* case=(\w+) .* handler=(\d)') { continue }
      if ([int]$Matches[1] -ne $winPid) { $en++; continue }
      switch ($Matches[2]) { 'a' { $ea++ } 'b' { $eb++ } default { $eo++ } }
      if ($Matches[3] -eq '1') { $eh++ }
      $last = $Matches[2]
    }
  }
  $row = "$Variant,burst,$Lane,$r,$iters,$hex,$class,$dumps,0,$([int]$sw.Elapsed.TotalSeconds),$ea,$eb,$eo,$eh,$en,$last,$sig,$winPid"
  Add-Content -Encoding ascii $csv $row
  Write-Host $row
  if ($note -or ($null -ne $senderExit -and $senderExit -ne 0)) { Write-Host "  note: $note sender_exit=$senderExit" }
  if ($class -ne 'clean') { Write-Host ("  stdout: " + $out.Substring(0, [Math]::Min(300, $out.Length))) }
  if ($class -ne 'clean' -and $err) { Write-Host ("  stderr: " + $err.Substring(0, [Math]::Min(300, $err.Length)).Replace("`n", ' | ')) }
}
