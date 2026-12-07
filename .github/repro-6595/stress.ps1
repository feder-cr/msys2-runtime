# One stress lane: pins a CPU hog (or several) and a run of bash to one core,
# runs bash through a SIGCHLD storm, and records how each run ended.
param(
  [Parameter(Mandatory)] [string] $Variant,
  [Parameter(Mandatory)] [int] $Lane,
  [Parameter(Mandatory)] [int] $Core,
  [Parameter(Mandatory)] [string] $Profiles,
  [Parameter(Mandatory)] [int] $Runs,
  [Parameter(Mandatory)] [int] $Iters,
  [Parameter(Mandatory)] [int] $RunTimeoutSec,
  [Parameter(Mandatory)] [int] $BudgetMin,
  [Parameter(Mandatory)] [string] $OutDir,
  [string] $BashExe = 'C:\Program Files\Git\usr\bin\bash.exe'
)
$ErrorActionPreference = 'Stop'

# profile name -> hog count, hog process class, hog thread level, bash process
# class, level of bash's main thread, level of its other threads (the signal
# thread).  Effective priority = class base + level offset.
$profileTable = @{
  'none'     = @{ hogs = 0; hogClass = 'Normal';      hogLevel = 'Normal';      bashClass = 'Normal'; mainLevel = 'Normal';  sigLevel = 'Normal' }
  'norm1'    = @{ hogs = 1; hogClass = 'Normal';      hogLevel = 'Normal';      bashClass = 'Normal'; mainLevel = 'Normal';  sigLevel = 'Normal' }
  'mainlow'  = @{ hogs = 1; hogClass = 'BelowNormal'; hogLevel = 'AboveNormal'; bashClass = 'Normal'; mainLevel = 'Lowest';  sigLevel = 'Normal' }
  'mainlow2' = @{ hogs = 2; hogClass = 'BelowNormal'; hogLevel = 'AboveNormal'; bashClass = 'Normal'; mainLevel = 'Lowest';  sigLevel = 'Normal' }
  'mainlowN' = @{ hogs = 1; hogClass = 'Normal';      hogLevel = 'Normal';      bashClass = 'Normal'; mainLevel = 'Lowest';  sigLevel = 'Highest' }
  'mainlowH' = @{ hogs = 1; hogClass = 'Normal';      hogLevel = 'Normal';      bashClass = 'Normal'; mainLevel = 'BelowNormal'; sigLevel = 'AboveNormal' }
}

function Set-ThreadLevels($proc, [string]$mainLevel, [string]$otherLevel) {
  # The main thread is the earliest one; wait briefly for the signal thread.
  $deadline = (Get-Date).AddSeconds(3)
  do {
    $proc.Refresh()
    $ths = @($proc.Threads | Sort-Object StartTime)
    if ($ths.Count -ge 2) { break }
    Start-Sleep -Milliseconds 20
  } while ((Get-Date) -lt $deadline)
  for ($k = 0; $k -lt $ths.Count; $k++) {
    try { $ths[$k].PriorityLevel = $(if ($k -eq 0) { $mainLevel } else { $otherLevel }) } catch { }
  }
}

# The workload: asynchronous children (SIGCHLD while the main thread runs
# bash code) mixed with command and process substitutions, and short bursts
# of shell arithmetic so that the main thread is outside the DLL.
$workloadFile = (Join-Path $PSScriptRoot 'workload.sh').Replace('\', '/')

New-Item -ItemType Directory -Force $OutDir | Out-Null
$csv = Join-Path $OutDir "runs-lane$Lane.csv"
'variant,profile,lane,run,iters_done,exit_hex,class,stackdumps,subfails,secs,ev_a,ev_b,ev_other,ev_handler,ev_nonmain,last_case,signals' |
  Set-Content -Encoding ascii $csv

function Start-Hog([int]$core, [string]$class, [string]$level) {
  $h = Start-Process pwsh -ArgumentList '-NoProfile','-NonInteractive','-Command','while($true){}' `
        -PassThru -WindowStyle Hidden
  $h.ProcessorAffinity = [IntPtr](1 -shl $core)
  $h.PriorityClass = $class
  Start-Sleep -Milliseconds 500
  $h.Refresh()
  foreach ($t in $h.Threads) { try { $t.PriorityLevel = $level } catch { } }
  return $h
}

$deadline = (Get-Date).AddMinutes($BudgetMin)
$mask = [IntPtr](1 -shl $Core)

foreach ($prof in $Profiles.Split(',', [StringSplitOptions]::RemoveEmptyEntries)) {
  $pt = $profileTable[$prof]
  if (-not $pt) { throw "unknown profile $prof" }
  $hogs = @()
  for ($h = 0; $h -lt $pt.hogs; $h++) { $hogs += Start-Hog $Core $pt.hogClass $pt.hogLevel }
  Start-Sleep -Seconds 1
  for ($r = 1; $r -le $Runs; $r++) {
    if ((Get-Date) -gt $deadline) { Write-Host "[$Variant/$prof/L$Lane] budget exhausted before run $r"; break }
    $dir = Join-Path $OutDir "$prof-L$Lane-r$r"
    New-Item -ItemType Directory -Force $dir | Out-Null
    $diag = Join-Path $dir 'tf6595.log'
    $psi = [System.Diagnostics.ProcessStartInfo]::new($BashExe)
    foreach ($a in '--noprofile','--norc',$workloadFile) { $psi.ArgumentList.Add($a) }
    $psi.WorkingDirectory = $dir
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.RedirectStandardInput = $true
    $psi.Environment['N'] = "$Iters"
    $psi.Environment['TF6595_LOG'] = $diag
    $psi.Environment['MSYS'] = 'error_start:disabled'
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $p = [System.Diagnostics.Process]::Start($psi)
    try { $p.ProcessorAffinity = $mask; $p.PriorityClass = $pt.bashClass } catch { }
    Set-ThreadLevels $p $pt.mainLevel $pt.sigLevel
    $p.StandardInput.Close()
    $outT = $p.StandardOutput.ReadToEndAsync()
    $errT = $p.StandardError.ReadToEndAsync()
    $mainPid = $p.Id
    $hang = -not $p.WaitForExit($RunTimeoutSec * 1000)
    if ($hang) { try { $p.Kill($true) } catch { }; $p.WaitForExit(10000) | Out-Null }
    $sw.Stop()
    [void]$outT.Wait(5000); [void]$errT.Wait(5000)
    $out = if ($outT.IsCompleted) { $outT.Result } else { '' }
    $err = if ($errT.IsCompleted) { $errT.Result } else { '' }
    $code = $null; $icode = $null; $hex = ''
    if (-not $hang) {
      $icode = [int]$p.ExitCode
      $code = [BitConverter]::ToUInt32([BitConverter]::GetBytes($icode), 0)
      $hex = '0x{0:X8}' -f $code
    }
    $done = 0
    $pf = Join-Path $dir 'progress'
    if (Test-Path $pf) { $t = (Get-Content $pf -ErrorAction SilentlyContinue | Select-Object -First 1); if ($t -match '^\d+$') { $done = [int]$t } }
    $dumps = @(Get-ChildItem $dir -Filter '*.stackdump' -ErrorAction SilentlyContinue).Count
    $subfails = ([regex]::Matches($err, 'SUBFAIL')).Count
    $segvText = $err -match 'Segmentation fault|Bad system call|Illegal instruction'
    $class =
      if ($hang) { 'hang' }
      elseif ($icode -eq 0x80000004) { 'singlestep' }
      elseif ($icode -in 139, 11, 0xC0000005, 0x8B) { 'sigsegv' }
      elseif ($code -eq 0 -and $out -match 'DONE') { 'clean' }
      elseif ($segvText) { 'sigsegv' }
      else { "other_$hex" }
    $a = 0; $b = 0; $o = 0; $hs = 0; $nm = 0; $last = ''
    if (Test-Path $diag) {
      foreach ($l in Get-Content $diag) {
        if ($l -notmatch '^TF6595 winpid=(\d+) .* case=(\w+) .* handler=(\d)') { continue }
        if ([int]$Matches[1] -ne $mainPid) { $nm++; continue }
        switch ($Matches[2]) { 'a' { $a++ } 'b' { $b++ } default { $o++ } }
        if ($Matches[3] -eq '1') { $hs++ }
        $last = $Matches[2]
      }
    }
    $row = "$Variant,$prof,$Lane,$r,$done,$hex,$class,$dumps,$subfails,$([int]$sw.Elapsed.TotalSeconds),$a,$b,$o,$hs,$nm,$last,0"
    Add-Content -Encoding ascii $csv $row
    Write-Host $row
    if ($class -ne 'clean') { Write-Host ("  stdout: " + $out.Substring(0, [Math]::Min(300, $out.Length))) }
    if ($class -ne 'clean' -and $err) { Write-Host ("  stderr: " + $err.Substring(0, [Math]::Min(300, $err.Length)).Replace("`n", ' | ')) }
  }
  foreach ($h in $hogs) { try { $h.Kill() } catch { } }
}
