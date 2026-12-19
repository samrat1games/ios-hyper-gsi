# tools/ios-hyper/windows/livelog.ps1: iOS's console log on the PC while iOS runs, over the USB cable, without a restart.
#
# How: the loader keeps serving USB on core 0 during an iOS run (payload "usb" entry; run log line "usb: started"), and answers
# "fastboot oem log" with a live copy of the kernel's log (arch/arm64/boot/src/othercore.c compose_live_log: the loader's log,
# "== KERNEL LOG (the kernel is still running) ==", the kernel's first 256 KB, then its 1 MB ring in order), fetched with
# "fastboot get_staged". The ring wraps, so this polls every few seconds and appends only the lines it has not written yet:
# one continuous file instead of a run log whose middle is lost.
#
# Read only: it runs only `fastboot devices`, `getvar product` (must answer xnuloader -- it never talks to the phone maker's
# fastboot or to Android), `oem log` and `get_staged`. Never reboot/stop/run/download; nothing is written to the phone. The
# file stays on this PC; identity= values are blanked as they are written.
#
# Needs: fastboot (Google's platform-tools) and the cable in BEFORE iOS starts (re-plugging during an iOS run has reset the
# phone). Each fetch is ~1.3 MB; core 0 does not serve storage while it sends (~40 ms), hence the default 5 s between fetches.
#
#   .\livelog.ps1 -Tag run1                              # follow until Ctrl+C, into .\live-run1.txt
#   .\livelog.ps1 -Tag run1 -Show 'panic|compile failed' # also print new lines matching a pattern
#   .\livelog.ps1 -Tag run1 -Once                        # one fetch, then stop
#   -OutDir FOLDER      where live-TAG.txt goes (default: the current folder)
#   -Fastboot PATH      fastboot.exe when it is not on PATH
param(
  [Parameter(Mandatory = $true)][string]$Tag,
  [int]$Every = 5,
  [string]$Show = '',
  [switch]$Once,
  [string]$OutDir = '.',
  [string]$Fastboot = 'fastboot'
)
$ErrorActionPreference = 'Stop'
$Marker = '== KERNEL LOG (the kernel is still running) =='

function Invoke-Fastboot { param([string[]]$A, [int]$Seconds = 20)
  $out = [IO.Path]::GetTempFileName(); $err = [IO.Path]::GetTempFileName()
  # (Start-Process joins its arguments with spaces: a path with a space is quoted)
  $A = $A | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }
  $p = Start-Process -FilePath $Fastboot -ArgumentList $A -NoNewWindow -PassThru -RedirectStandardOutput $out -RedirectStandardError $err
  if (-not $p.WaitForExit($Seconds * 1000)) { try { $p.Kill() } catch {}; $text = "TIMEOUT after $Seconds s" }
  else { $text = (Get-Content $out -Raw) + (Get-Content $err -Raw) }
  Remove-Item $out, $err -ErrorAction SilentlyContinue
  return "$text"
}

function Test-Loader {
  if ((Invoke-Fastboot @('devices') 10) -notmatch 'fastboot') { return $false }
  return ((Invoke-Fastboot @('getvar', 'product') 10) -match 'product:\s*xnuloader')
}

# The kernel part of one fetch, as lines (NULs dropped, identity= blanked).
function Get-KernelLines {
  param([string]$Staged)
  $t = ([IO.File]::ReadAllText($Staged, [Text.Encoding]::UTF8)) -replace "`0", ''
  $at = $t.IndexOf($Marker)
  if ($at -lt 0) { return $null }
  $t = $t.Substring($at + $Marker.Length)
  $t = $t -replace '(identity=)[0-9A-Fa-f]+', '$1(blanked)'
  return ($t -split "`r?`n")
}

# What of $New comes after the last lines already written ($Tail): the last $K written lines, found as a run inside New. $null when no overlap (the ring wrapped past them).
function Get-NewLines {
  param([string[]]$Tail, [string[]]$New, [int]$Want = 24)
  if ($Tail.Count -eq 0) { return ,$New }
  $k = [Math]::Min($Want, $Tail.Count)
  $anchor = $Tail[($Tail.Count - $k)..($Tail.Count - 1)]
  # (from the start: if the anchor occurs twice, a few lines written twice beat lines lost)
  for ($i = 0; $i -le $New.Count - $k; $i++) {
    $ok = $true
    for ($j = 0; $j -lt $k; $j++) { if ($New[$i + $j] -ne $anchor[$j]) { $ok = $false; break } }
    if ($ok) {
      $from = $i + $k
      if ($from -ge $New.Count) { return ,@() }
      return ,$New[$from..($New.Count - 1)]
    }
  }
  return $null
}

New-Item -ItemType Directory -Force $OutDir | Out-Null
# (a full path: .NET's file calls do not follow PowerShell's current folder)
$file = Join-Path (Get-Item -LiteralPath $OutDir).FullName "live-$Tag.txt"
$staged = Join-Path $env:TEMP "livelog-$Tag.bin"
$tail = @()
$fetches = 0
Write-Host "livelog: writing $file (Ctrl+C to stop)"
while ($true) {
  if (-not (Test-Loader)) {
    Write-Host "livelog: no loader on USB (fastboot product xnuloader) -- is iOS running from slot b with the cable in since it started?"
    if ($Once) { exit 1 }
    Start-Sleep $Every; continue
  }
  if ((Invoke-Fastboot @('oem', 'log') 20) -notmatch 'OKAY') { Write-Host 'livelog: oem log refused'; Start-Sleep $Every; continue }
  Remove-Item $staged -ErrorAction SilentlyContinue
  Invoke-Fastboot @('get_staged', $staged) 60 | Out-Null
  if (-not (Test-Path $staged)) { Write-Host 'livelog: get_staged gave nothing'; Start-Sleep $Every; continue }
  $lines = Get-KernelLines $staged
  Remove-Item $staged -ErrorAction SilentlyContinue
  if ($null -eq $lines) { Write-Host 'livelog: no kernel part in the fetch (iOS not running?)'; Start-Sleep $Every; continue }
  # (the last line may still be growing: keep it for the next fetch)
  if ($lines.Count -gt 1) { $lines = $lines[0..($lines.Count - 2)] }
  $add = Get-NewLines $tail $lines
  if ($null -eq $add) {
    $add = @("=== livelog: lines lost here (the 1 MB ring wrapped between two fetches; try a shorter -Every) ===") + $lines
  }
  if ($add.Count -gt 0) {
    [IO.File]::AppendAllText($file, (($add -join "`n") + "`n"), (New-Object Text.UTF8Encoding($false)))
    if ($Show) { $add | Where-Object { $_ -match $Show } | ForEach-Object { Write-Host $_ } }
    $tail = $lines[([Math]::Max(0, $lines.Count - 64))..($lines.Count - 1)]
  }
  $fetches++
  Write-Host ("livelog: fetch {0}: +{1} lines" -f $fetches, $add.Count)
  if ($Once) { break }
  Start-Sleep $Every
}
