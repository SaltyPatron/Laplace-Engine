#Requires -Version 7
<#
  Single-head ablation of the forward pass (the recipe schema's validation: one operator alone, then all of them).
  For each prompt: one turn with every head (the firmware as it is), then one turn per head with `only predicate HEAD`.
  Records, per run: the heads that responded, the senses the forks chose, the answer, and the time. Read-only (--read).
    pwsh -File tools/ablate.ps1 [-Heads nmod,amod,...] [-Prompts "...","..."] [-Exe path\to\laplace.exe]
  The runs go to $LAPLACE_WORK\logs\ablate-<time>.
#>
param([string]$Exe = '', [string[]]$Heads = @(), [string[]]$Prompts = @('the bank of the river', 'I put my money in the bank', 'a dog barked at the cat', 'what is a dog'))
$ErrorActionPreference = 'Stop'
$exe = if ($Exe) { $Exe } else {
    $cmd = Get-Command laplace -ErrorAction SilentlyContinue
    if ($cmd) { $cmd.Source } else { 'laplace' }
}
$where = & $exe --where | ConvertFrom-Json
$work = if ($where.work) { $where.work } elseif ($env:LAPLACE_WORK) { $env:LAPLACE_WORK } else { [IO.Path]::GetTempPath() }
$base = Get-Content (Join-Path $PSScriptRoot '..\firmware\program.firmware') -Raw
$out = Join-Path $work ("logs\ablate-" + (Get-Date).ToString('yyyyMMddTHHmmss')); New-Item -ItemType Directory -Force $out | Out-Null

function Run([string]$label, [string]$fwText, [string]$prompt) {
    $fw = Join-Path $out ("$label.firmware"); Set-Content -Path $fw -Value $fwText -NoNewline
    $t = Get-Date; $lines = & $exe turn --read --times --firmware $fw $prompt 2>&1 | ForEach-Object { "$_" }; $ms = ((Get-Date) - $t).TotalMilliseconds
    $lines | Set-Content (Join-Path $out ("$label--" + ($prompt -replace '\W', '_') + '.txt'))
    $heads = ($lines | Where-Object { $_ -match '^\s+heads: (\d+) relations' } | Select-Object -First 1) -replace '.*heads: (\d+) relations.*', '$1'
    $picks = ($lines | Where-Object { $_ -match '^fork: \* ' } | ForEach-Object { ($_ -replace '^fork: \* ', '').Substring(0, [Math]::Min(48, ($_ -replace '^fork: \* ', '').Length)).Trim() }) -join ' | '
    $answer = ($lines | Where-Object { $_ -match '^REALIZE' } | Select-Object -First 1) -replace '^REALIZE\s+', ''
    [pscustomobject]@{ run = $label; prompt = $prompt; heads = $heads; seconds = [math]::Round($ms / 1000, 1); senses = $picks; answer = $answer }
}

$rows = foreach ($p in $Prompts) {
    Run 'all' $base $p
    $hs = $Heads
    if (-not $hs.Count) {                     # the heads this prompt's own trace names, strongest first
        $trace = Get-Content (Join-Path $out ('all--' + ($p -replace '\W', '_') + '.txt'))
        $line = $trace | Where-Object { $_ -match '^\s+heads: \d+ relations respond ' } | Select-Object -First 1
        if (!$line) { throw 'No relation handle trace was returned.' }
        $hs = [regex]::Matches($line, ' ([0-9a-f]{32})\(\d+ strands') | ForEach-Object { '@id:' + $_.Groups[1].Value } | Select-Object -First 6
    }
    foreach ($h in $hs) { Run ("only-" + ($h -replace '\W', '_')) ($base + "`n  only predicate $h`n") $p }
}
$rows | Export-Csv (Join-Path $out 'ablation.csv') -NoTypeInformation
$rows | Format-Table -AutoSize -Wrap | Out-String -Width 240
"results in $out"
