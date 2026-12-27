<#
.SYNOPSIS
  Run prompt sets through the real forward pass and tabulate the receipts.

.DESCRIPTION
  Each prompt runs as `turn --read --seed 1 --receipt-stdout`. The table shows,
  per prompt: disposition, emitted text, grounding counts (proposed -> eligible),
  the envelope limit that stopped the turn (if any), wall time and DB probes.
  With -Compare, a second engine runs every prompt against the same database and
  rows whose text or disposition differ are marked.

  The tool records observations only. It never decides whether an answer is
  correct; derive expectations from the source data before reading the table.

.EXAMPLE
  pwsh tests/forward-probe.ps1 -Engine laplace -Prompts tests/fixtures/forward-probe-prompts.txt
  pwsh tests/forward-probe.ps1 -Engine ./old/laplace.exe -Compare ./new/laplace.exe -Prompts tests/fixtures/forward-probe-prompts.txt
#>
param(
  [Parameter(Mandatory)][string]$Engine,
  [Parameter(Mandatory)][string]$Prompts,
  [string]$Compare,
  [string]$Conninfo,
  # For a corpus-backed suite known to use indexed reads. A single turn may legitimately do no scans.
  [switch]$RequireScanCounters
)
$ErrorActionPreference = 'Stop'
$limits = @{ 0 = ''; 1 = 'wall'; 2 = 'probes'; 3 = 'rows'; 4 = 'bytes'; 5 = 'hops'; 6 = 'tokens' }

function Invoke-Turn([string]$exe, [string]$prompt) {
  $argv = @('turn')
  if ($Conninfo) { $argv += @('-d', $Conninfo) }
  $argv += @('--read', '--seed', '1', '--receipt-stdout', '--', $prompt)
  $lines = & $exe @argv 2>&1
  $rc = $LASTEXITCODE
  $row = [ordered]@{ rc = $rc; text = ''; disposition = ''; grounding = ''; limit = ''; wall_ms = 0; probes = 0; scans = $null; scanStatus = 'missing' }
  foreach ($l in $lines) {
    $s = "$l".Trim()
    if (-not $s.StartsWith('{')) { continue }
    try { $e = $s | ConvertFrom-Json } catch { continue }
    switch ($e.event) {
      'realize' { $row.text = [string]$e.text; $row.disposition = [string]$e.disposition }
      'grounding' { if (-not $row.grounding) { $row.grounding = "$($e.proposed)->$($e.eligible)" } }
      'work' {
        $row.limit = $limits[[int]$e.exhausted_reason]
        $row.wall_ms = [math]::Round($e.wall_us / 1000)
        $row.probes = $e.db_probes
        if ($e.pg_scan_status) { $row.scanStatus = $e.pg_scan_status }
        if ($row.scanStatus -eq 'measured') {
          foreach ($field in 'pg_gin_scans','pg_postings','pg_heap_visited','pg_exact_pages','pg_lossy_pages') {
            if ($null -eq $e.$field -or $e.$field -lt 0) { throw "Invalid measured $field for $prompt" }
          }
          $row.scans = $e.pg_gin_scans
        }
      }
    }
  }
  if ($rc -ne 0 -and -not $row.disposition) { $row.disposition = "error rc=$rc " + ("$($lines | Select-Object -Last 1)") }
  [pscustomobject]$row
}

function Short([string]$s, [int]$n) { $s = $s -replace "\s+", ' '; if ($s.Length -le $n) { $s.PadRight($n) } else { $s.Substring(0, $n - 1) + '…' } }
function Line([string]$label, $r) {
  $scanLabel = if ($null -ne $r.scans) { $r.scans } else { $r.scanStatus }
  '{0} | {1} | {2} | {3,11} | {4,-6} | {5,6}ms | GIN {6}' -f (Short $label 40), (Short $r.disposition 34), (Short $r.text 60), $r.grounding, $r.limit, $r.wall_ms, $scanLabel
}

$list = Get-Content $Prompts | ForEach-Object { $_.Trim() } | Where-Object { $_ -and -not $_.StartsWith('#') }
$changed = 0
$scans = 0
foreach ($p in $list) {
  $a = Invoke-Turn $Engine $p
  Line $p $a
  if ($RequireScanCounters -and ($a.rc -ne 0 -or $a.scanStatus -ne 'measured')) {
    throw "Expected measured index work for $p, got $($a.scanStatus)"
  }
  $scans += $a.scans
  if ($Compare) {
    $b = Invoke-Turn $Compare $p
    $diff = ($a.text -cne $b.text) -or ($a.disposition -cne $b.disposition)
    if ($diff) { $changed++ }
    Line ('  -> compare' + $(if ($diff) { ' *CHANGED*' } else { '' })) $b
  }
}
if ($RequireScanCounters -and $scans -eq 0) { throw 'No GIN scans measured across the corpus probes' }
if ($Compare) { "$changed of $($list.Count) prompts changed" }
