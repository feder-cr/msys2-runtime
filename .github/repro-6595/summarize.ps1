# Aggregates runs-lane*.csv files found under -Root into markdown tables.
param([Parameter(Mandatory)] [string] $Root)
$rows = Get-ChildItem $Root -Recurse -Filter 'runs-lane*.csv' | ForEach-Object { Import-Csv $_.FullName }
if (-not $rows) { '_no results_'; return }
$md = [System.Text.StringBuilder]::new()
function Add-Md([string]$s) { [void]$md.AppendLine($s) }

Add-Md '### Crashes per variant (all shards)'
Add-Md ''
Add-Md '| variant | runs | 0x80000004 | SIGSEGV | other | hang | clean | stackdumps | signals handled |'
Add-Md '|---|---:|---:|---:|---:|---:|---:|---:|---:|'
function Line($name, $set) {
  $set = @($set)
  $n = $set.Count
  $ss = @($set | Where-Object class -eq 'singlestep').Count
  $sg = @($set | Where-Object class -eq 'sigsegv').Count
  $ot = @($set | Where-Object { $_.class -like 'other_*' }).Count
  $hg = @($set | Where-Object class -eq 'hang').Count
  $cl = @($set | Where-Object class -eq 'clean').Count
  $sd = ($set | ForEach-Object { [int]$_.stackdumps } | Measure-Object -Sum).Sum
  $sig = ($set | ForEach-Object { [int]$_.signals } | Measure-Object -Sum).Sum
  "| $name | $n | $ss | $sg | $ot | $hg | $cl | $sd | $sig |"
}
foreach ($v in ($rows | Group-Object variant | Sort-Object Name)) { Add-Md (Line $v.Name $v.Group) }
$shardsOf = ($rows | Group-Object variant | ForEach-Object { "$($_.Name): " + (($_.Group | Group-Object lane | Sort-Object { [int]$_.Name } | ForEach-Object { "shard $($_.Name) x$($_.Count)" }) -join ', ') }) -join '; '
Add-Md ''
Add-Md "Runs per shard: $shardsOf"
$others = $rows | Where-Object { $_.class -like 'other_*' } | Group-Object variant, class
if ($others) {
  Add-Md ''
  Add-Md ('Other exit codes: ' + (($others | ForEach-Object { "$($_.Name) x$($_.Count)" }) -join '; '))
}

$diagNames = @($rows | Where-Object { [int]$_.ev_a + [int]$_.ev_b + [int]$_.ev_other + [int]$_.ev_nonmain -gt 0 } | ForEach-Object variant | Select-Object -Unique)
$diag = $rows | Where-Object { $diagNames -contains $_.variant }
if ($diag) {
  Add-Md ''
  Add-Md '### Timeout-path events (variants with the instrumented DLL)'
  Add-Md ''
  Add-Md 'case a = TF still set in the context read after SuspendThread (step not started); case b = TF clear and Rip in ntdll (step taken, exception in flight); other = TF clear and Rip elsewhere; handler = in_singlestep_handler was already true when logged.'
  Add-Md ''
  Add-Md '| variant | profile | runs | events a | events b | events other | of which handler seen | events in child pids | runs with events | crashed runs | crashed, last event a | crashed, last event b | crashed, last event other | crashed, no event | clean runs with an event |'
  Add-Md '|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|'
  function DLine($name, $profile, $set) {
    $set = @($set)
    $ea = ($set | Measure-Object ev_a -Sum).Sum; $eb = ($set | Measure-Object ev_b -Sum).Sum
    $eo = ($set | Measure-Object ev_other -Sum).Sum; $eh = ($set | Measure-Object ev_handler -Sum).Sum
    $en = ($set | Measure-Object ev_nonmain -Sum).Sum
    $withEv = @($set | Where-Object { [int]$_.ev_a + [int]$_.ev_b + [int]$_.ev_other -gt 0 })
    $crashed = @($set | Where-Object { $_.class -eq 'singlestep' -or $_.class -eq 'sigsegv' -or $_.class -like 'other_*' })
    $la = @($crashed | Where-Object last_case -eq 'a').Count
    $lb = @($crashed | Where-Object last_case -eq 'b').Count
    $lo = @($crashed | Where-Object last_case -eq 'other').Count
    $ln = @($crashed | Where-Object { -not $_.last_case }).Count
    $cw = @($withEv | Where-Object class -eq 'clean').Count
    "| $name | $profile | $($set.Count) | $ea | $eb | $eo | $eh | $en | $($withEv.Count) | $($crashed.Count) | $la | $lb | $lo | $ln | $cw |"
  }
  foreach ($v in ($diag | Group-Object variant | Sort-Object Name)) {
    foreach ($p in ($v.Group | Group-Object profile | Sort-Object Name)) { Add-Md (DLine $v.Name $p.Name $p.Group) }
    Add-Md (DLine "**$($v.Name)**" '**all**' $v.Group)
  }
}
$md.ToString()
