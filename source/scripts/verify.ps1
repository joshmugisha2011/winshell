#requires -Version 7.0
<#
.SYNOPSIS
    Build WinShell and run its lightweight quality checks.

.DESCRIPTION
    Checks the built-in manual coverage, daemon protocol/session self-tests,
    and targeted regressions for corrected parser/applet edge cases. Use -Proof
    to include the Lean model build.

.PARAMETER NoBuild
    Reuse source\build\winshell.exe and winshelld.exe from an earlier build.

.PARAMETER Proof
    Run lake build in source\proof. The matching Lean toolchain must be installed.
#>
[CmdletBinding()]
param(
    [switch]$NoBuild,
    [switch]$Proof
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath (Split-Path -Parent $PSScriptRoot)

function Invoke-Check {
    param(
        [Parameter(Mandatory)][string]$Name,
        [Parameter(Mandatory)][string]$FilePath,
        [string[]]$Arguments = @()
    )

    Write-Host "[verify] $Name" -ForegroundColor Cyan
    & $FilePath @Arguments
    $code = $LASTEXITCODE
    if ($code -ne 0) {
        throw "${Name}: exit code $code"
    }
}

function Invoke-ExpectFailure {
    param(
        [Parameter(Mandatory)][string]$Name,
        [Parameter(Mandatory)][string]$FilePath,
        [Parameter(Mandatory)][string[]]$Arguments
    )
    Write-Host "[verify] $Name" -ForegroundColor Cyan
    & $FilePath @Arguments
    $code = $LASTEXITCODE
    if ($code -eq 0) {
        throw "${Name}: command unexpectedly succeeded"
    }
}

if (-not $NoBuild) {
    Write-Host '[verify] build shell and daemon' -ForegroundColor Cyan
    & (Join-Path $PSScriptRoot '..\build.ps1')
    if (-not $?) { throw 'build.ps1 failed' }
}

$shell = Join-Path (Get-Location) 'build\winshell.exe'
$daemon = Join-Path (Get-Location) 'build\winshelld.exe'
foreach ($binary in @($shell, $daemon)) {
    if (-not (Test-Path -LiteralPath $binary -PathType Leaf)) {
        throw "Required build output is missing: $binary (omit -NoBuild to build it)"
    }
}

Invoke-Check -Name 'manual coverage (man --verify)' -FilePath $shell -Arguments @('-c', 'man --verify')
Invoke-Check -Name 'daemon self-tests' -FilePath $daemon -Arguments @('--selftest')
Invoke-ExpectFailure -Name 'sleep rejects malformed suffix' -FilePath $shell -Arguments @('-c', 'sleep 1sfoo')
Invoke-ExpectFailure -Name 'dd rejects overflowing block size' -FilePath $shell -Arguments @('-c', 'dd bs=18446744073709551615K count=1 if=/dev/null')
Invoke-ExpectFailure -Name 'ANSI-C quote rejects trailing escape' -FilePath $shell -Arguments @('-c', "printf %s `$'trailing\")
Invoke-ExpectFailure -Name 'redirection rejects overflowing descriptor' -FilePath $shell -Arguments @('-c', 'echo unsafe 999999999999999999999999>/dev/null')
$braceOutput = & $shell -c "printf '%s\n' {1..5..2}"
$braceCode = $LASTEXITCODE
if ($braceCode -ne 0 -or (@($braceOutput) -join '|') -ne '1|3|5') {
    throw "brace range smoke check failed (exit=$braceCode; output=$(@($braceOutput) -join '|'))"
}
$hugeVersionOutput = & $shell -c "printf '%s\n' v184467440737095516160 v2 | sort -V"
$hugeVersionCode = $LASTEXITCODE
if ($hugeVersionCode -ne 0 -or (@($hugeVersionOutput) -join '|') -ne 'v2|v184467440737095516160') {
    throw "sort -V large numeric comparison failed (exit=$hugeVersionCode; output=$(@($hugeVersionOutput) -join '|'))"
}
$versionOutput = & $shell -c "printf '%s\n' 1.10 1.2 | sort -V"
$versionCode = $LASTEXITCODE
if ($versionCode -ne 0 -or (@($versionOutput) -join '|') -ne '1.2|1.10') {
    throw "sort -V smoke check failed (exit=$versionCode; output=$(@($versionOutput) -join '|'))"
}
Write-Host '[verify] sort -V numeric comparison' -ForegroundColor Cyan

Write-Host '[verify] chmod x bit gates external execution' -ForegroundColor Cyan
$probeDir = Join-Path $env:TEMP ('winshell-chmod-verify-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $probeDir -Force | Out-Null
try {
    $probe = Join-Path $probeDir 'probe.exe'
    Copy-Item -LiteralPath $shell -Destination $probe
    $probeF = $probe.Replace('\', '/')
    & $shell -c "chmod 644 '$probeF'"
    if ($LASTEXITCODE -ne 0) { throw "chmod 644 on probe failed (exit=$LASTEXITCODE)" }
    & $shell -c "test -x '$probeF'" 2>$null
    if ($LASTEXITCODE -eq 0) { throw 'test -x still true after chmod 644' }
    $deniedOutput = & $shell -c "'$probeF' --version" 2>&1
    $deniedCode = $LASTEXITCODE
    if ($deniedCode -ne 126 -or (($deniedOutput | Out-String) -notmatch 'Permission denied')) {
        throw "chmod 644 did not block execution (exit=$deniedCode; output=$($deniedOutput -join '|'))"
    }
    & $shell -c "chmod +x '$probeF'"
    if ($LASTEXITCODE -ne 0) { throw "chmod +x on probe failed (exit=$LASTEXITCODE)" }
    & $shell -c "test -x '$probeF'"
    if ($LASTEXITCODE -ne 0) { throw 'test -x false after chmod +x' }
    $allowedOutput = & $shell -c "'$probeF' --version" 2>&1
    $allowedCode = $LASTEXITCODE
    if ($allowedCode -ne 0 -or (($allowedOutput | Out-String) -notmatch 'winshell \d+\.\d+\.\d+')) {
        throw "chmod +x did not restore execution (exit=$allowedCode; output=$($allowedOutput -join '|'))"
    }
} finally {
    Remove-Item -LiteralPath $probeDir -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host '[verify] chmod read/write/dir bits gate file operations (1.3.7)' -ForegroundColor Cyan
$permDir = Join-Path $env:TEMP ('winshell-perm-verify-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $permDir -Force | Out-Null
Push-Location $permDir
try {
    function Invoke-WSQuiet([string]$Command) {
        & $shell -c $Command 2>$null | Out-Null
        return $LASTEXITCODE
    }
    function Assert-WSCode([string]$Command, [int]$Expected, [string]$Message) {
        $code = Invoke-WSQuiet $Command
        if ($code -ne $Expected) { throw "$Message (exit=$code, expected=$Expected)" }
    }
    & $shell -c 'printf hi > a.txt' | Out-Null
    if ($LASTEXITCODE -ne 0) { throw 'failed to create permission probe file' }
    & $shell -c 'chmod 000 a.txt' | Out-Null
    $mode000 = (& $shell -c 'stat -c %a a.txt' | Out-String).Trim()
    if ($mode000 -notmatch '^(0|000)$') { throw "chmod 000 was stored as '$mode000'" }
    Assert-WSCode 'test -r a.txt' 1 'test -r true for chmod 000 file'
    Assert-WSCode 'cat a.txt' 1 'cat succeeded on chmod 000 file'
    Assert-WSCode 'echo x > a.txt' 1 'redirection wrote to chmod 000 file'
    & $shell -c 'chmod 444 a.txt' | Out-Null
    Assert-WSCode 'test -w a.txt' 1 'test -w true for chmod 444 file'
    Assert-WSCode 'truncate -s 0 a.txt' 1 'truncate wrote to chmod 444 file'
    Assert-WSCode 'shred -n 1 a.txt' 1 'shred wrote to chmod 444 file'
    Assert-WSCode 'shred -f -n 0 -z -u a.txt' 0 'shred -f did not override read-only mode'
    if (Test-Path -LiteralPath 'a.txt') { throw 'shred -u did not remove the file' }
    & $shell -c 'mkdir -m 555 dd' | Out-Null
    Assert-WSCode 'touch dd/new.txt' 1 'touch created file inside chmod 555 directory'
    Assert-WSCode 'mkdir dd/sub' 1 'mkdir created subdirectory inside chmod 555 directory'
    & $shell -c 'printf hi > f.txt' | Out-Null
    Assert-WSCode 'cp f.txt dd/f.txt' 1 'cp created file inside chmod 555 directory'
    Assert-WSCode 'mv f.txt dd/f.txt' 1 'mv moved file into chmod 555 directory'
    & $shell -c 'chmod 444 dd; chmod u+x dd' | Out-Null
    $dmode = (& $shell -c 'stat -c %a dd' | Out-String).Trim()
    if ($dmode -ne '544') { throw "chmod u+x on 444 directory produced '$dmode' (expected 544)" }
    & $shell -c 'mkdir -m u=rwx,g=rx,o= md' | Out-Null
    $smode = (& $shell -c 'stat -c %a md' | Out-String).Trim()
    if ($smode -ne '750') { throw "mkdir -m symbolic produced '$smode' (expected 750)" }
    & $shell -c 'umask 022; printf abc > src.txt; chmod 777 src.txt; cp src.txt dst.txt' | Out-Null
    $cmode = (& $shell -c 'stat -c %a dst.txt' | Out-String).Trim()
    if ($cmode -ne '755') { throw "cp did not apply umask to new file mode: '$cmode' (expected 755)" }
    & $shell -c 'printf new > dst.txt' | Out-Null
    & $shell -c 'printf n | cp -i src.txt dst.txt' | Out-Null
    if ((& $shell -c 'cat dst.txt' | Out-String) -notmatch 'new') { throw 'cp -i overwrote after n answer' }
    & $shell -c 'printf n | mv -i src.txt dst.txt' | Out-Null
    if (-not (Test-Path -LiteralPath 'src.txt')) { throw 'mv -i moved file after n answer' }
    Assert-WSCode 'chmod 888 src.txt' 1 'chmod accepted invalid octal mode'
    Assert-WSCode 'chmod u+z src.txt' 1 'chmod accepted invalid symbolic mode'
    $tmpName = ((& $shell -c 'mktemp tm.XXXXXX' | Out-String).Trim())
    if (-not $tmpName) { throw 'mktemp produced no name' }
    $tmpMode = (& $shell -c "stat -c %a '$tmpName'" | Out-String).Trim()
    if ($tmpMode -ne '600') { throw "mktemp file mode is '$tmpMode' (expected 600)" }
} finally {
    Pop-Location
    Remove-Item -LiteralPath $permDir -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host '[verify] export -f function export and import (1.3.8)' -ForegroundColor Cyan
$funcOut = & $shell -c 'f() { echo F; }; g() { echo G; }; export -f f; export -f; echo MARK1; declare -F; declare -fx g; echo MARK2; declare -pF g; export -nf f; echo MARK3; declare -F; declare +x -f g; echo MARK4; declare -F' 2>&1
if ($LASTEXITCODE -ne 0) { throw "export -f smoke command failed (exit=$LASTEXITCODE)" }
$funcText = ($funcOut | Out-String)
foreach ($needle in @('declare -fx f', 'declare -fx g', 'declare -f f', 'declare -f g')) {
    if ($funcText -notmatch [regex]::Escape($needle)) { throw "export -f output missing '$needle': $funcText" }
}
if ($funcText -notmatch '(?s)MARK2\s+declare -fx g\s+MARK3') { throw "declare -fx did not mark g exported: $funcText" }
if ($funcText -notmatch '(?s)MARK4\s+declare -f f\s+declare -f g') { throw "export -nf / declare +x -f did not clear export flags: $funcText" }
$childCommand = "f() { echo child-ok; }; export -f f; '$shell' -c 'f'"
$childOut = (& $shell -c $childCommand 2>&1 | Out-String).Trim()
if ($LASTEXITCODE -ne 0 -or $childOut -ne 'child-ok') {
    throw "export -f child propagation failed (exit=$LASTEXITCODE; output=$childOut)"
}
$importOut = & $shell -c 'f() { echo F; }; export -f f; echo MARK; env | grep BASH_FUNC_f; printenv "BASH_FUNC_f%%"' 2>&1
if ($LASTEXITCODE -ne 0 -or (($importOut | Out-String) -notmatch 'BASH_FUNC_f%%=\(\) \{')) {
    throw "env/printenv did not expose exported function: $($importOut -join '|')"
}
${env:BASH_FUNC_imported_probe%%} = '() { echo from-env; }'
try {
    $envImportOut = (& $shell -c 'imported_probe; declare -pF imported_probe; unset -f imported_probe; declare -pF imported_probe' 2>&1 | Out-String)
    $envImportCode = $LASTEXITCODE
} finally {
    Remove-Item -LiteralPath 'Env:BASH_FUNC_imported_probe%%' -ErrorAction SilentlyContinue
}
if ($envImportOut -notmatch 'from-env' -or $envImportOut -notmatch 'declare -fx imported_probe') {
    throw "BASH_FUNC environment import failed: $envImportOut"
}
& $shell -c 'export -f missing_function' 2>$null
if ($LASTEXITCODE -eq 0) { throw 'export -f accepted a missing function' }
& $shell -c 'declare -fx missing_function' 2>$null
if ($LASTEXITCODE -eq 0) { throw 'declare -fx accepted a missing function' }

Write-Host '[verify] negative array subscript and declare +attr edge cases (1.3.9)' -ForegroundColor Cyan
$badSubOut = (& $shell -c 'a=(x y); a[-5]=z; echo after' 2>&1 | Out-String)
$badSubCode = $LASTEXITCODE
if ($badSubCode -eq 0 -or $badSubOut -match 'after') { throw "bad array subscript assignment did not fail: $badSubOut" }
if ($badSubOut -notmatch 'a\[-5\]: bad array subscript') { throw "bad array subscript message missing: $badSubOut" }
$badSubValOut = (& $shell -c 'a=(); ${a[-1]:=v}; echo after' 2>&1 | Out-String)
if ($LASTEXITCODE -eq 0 -or $badSubValOut -match 'after') { throw "bad array subscript := did not abort: $badSubValOut" }
$badSubReadOut = (& $shell -c 'a=(x y); echo ${a[-3]}; echo status=$?' 2>&1 | Out-String)
if ($LASTEXITCODE -ne 0 -or $badSubReadOut -notmatch 'bad array subscript' -or $badSubReadOut -notmatch 'status=0') {
    throw "bad array subscript read behavior changed: $badSubReadOut"
}
$plusAttrOut = (& $shell -c 'declare +nt missing; declare -p missing; declare -n r=ghost; declare +x r; declare -p ghost; declare -p r' 2>&1 | Out-String)
$plusAttrCode = $LASTEXITCODE
if ($plusAttrCode -ne 0 -or $plusAttrOut -notmatch 'declare -- missing' -or
    $plusAttrOut -notmatch 'declare -- ghost' -or $plusAttrOut -notmatch 'declare -n r="ghost"') {
    throw "declare +attr on missing/nameref failed: $plusAttrOut"
}
& $shell -c 'export -n ghost_export' 2>$null
if ($LASTEXITCODE -ne 0) { throw 'export -n missing name failed' }
& $shell -c 'declare -p ghost_export' 2>$null
if ($LASTEXITCODE -eq 0) { throw 'export -n created a missing variable' }
$funcAttrOut = (& $shell -c 'g() { echo G; }; export -f g; declare +fx g; declare -F; declare -F g; declare -pF g; declare -f +x g; declare -F; declare -F g' 2>&1 | Out-String)
if ($LASTEXITCODE -ne 0 -or $funcAttrOut -notmatch '(?s)declare -fx g\s+g\s+declare -fx g\s+declare -f g\s+g') {
    throw "declare +fx / -f +x / -F formatting mismatch: $funcAttrOut"
}

Write-Host '[verify] applet invalid option strictness (1.3.10)' -ForegroundColor Cyan
$invalidOptCases = @(
    @('date -Z', 'date', 1), @('timeout -Z', 'timeout', 125), @('shuf -Z', 'shuf', 1),
    @('env -Z', 'env', 125), @('which -Z', 'which', 1), @('whereis -Z', 'whereis', 1),
    @('strings -Z', 'strings', 1), @('rev -Z', 'rev', 1), @('dos2unix -Z', 'dos2unix', 1),
    @('unix2dos -Z', 'unix2dos', 1), @('cksum -Z', 'cksum', 1), @('uname -Z', 'uname', 1),
    @('seq -Z', 'seq', 1), @('base64 -Z', 'base64', 1), @('factor -Z', 'factor', 1)
)
foreach ($oc in $invalidOptCases) {
    $ocOut = (& $shell -c $oc[0] 2>&1 | Out-String)
    $ocCode = $LASTEXITCODE
    if ($ocCode -ne [int]$oc[2] -or $ocOut -notmatch ([regex]::Escape($oc[1]) + ': invalid option -- ''Z''')) {
        throw "invalid option check failed for '$($oc[0])': exit=$ocCode output=$ocOut"
    }
}
$missingOptCases = @(
    @('date -d', 'date', 1), @('date -r', 'date', 1), @('timeout -s', 'timeout', 125),
    @('timeout -k', 'timeout', 125), @('shuf -n', 'shuf', 1), @('shuf -i', 'shuf', 1),
    @('env -u', 'env', 125), @('strings -n', 'strings', 1), @('seq -s', 'seq', 1),
    @('seq -f', 'seq', 1), @('base64 -w', 'base64', 1)
)
foreach ($mc in $missingOptCases) {
    $mcOut = (& $shell -c $mc[0] 2>&1 | Out-String)
    $mcCode = $LASTEXITCODE
    if ($mcCode -ne [int]$mc[2] -or $mcOut -notmatch ([regex]::Escape($mc[1]) + ': option .*requires an argument')) {
        throw "missing option argument check failed for '$($mc[0])': exit=$mcCode output=$mcOut"
    }
}
$envPrint = (& $shell -c 'env -i FOO=bar FOO=baz' 2>&1 | Out-String)
if ($LASTEXITCODE -ne 0 -or $envPrint -notmatch 'FOO=baz' -or $envPrint -match 'FOO=bar') {
    throw "env -i assignment printing failed: $envPrint"
}
$validOptChecks = @(
    @('date -d "2001-02-03" +%F', '2001-02-03'), @('seq -s, 1 3', '1,2,3'),
    @('timeout 2 echo timeout-ok', 'timeout-ok'), @('printf abc | base64 -w 0', 'YWJj'),
    @('printf hello1234 | strings -a -n 5', 'hello1234'), @('factor 12', '12: 2 2 3')
)
foreach ($vc in $validOptChecks) {
    $vcOut = (& $shell -c $vc[0] 2>&1 | Out-String).Trim()
    if ($LASTEXITCODE -ne 0 -or $vcOut -ne $vc[1]) {
        throw "valid option regression for '$($vc[0])': exit=$LASTEXITCODE output=$vcOut"
    }
}
$envOverride = (& $shell -c 'FOO=old; export FOO; env FOO=new' 2>&1 | Out-String)
if ($LASTEXITCODE -ne 0 -or ([regex]::Matches($envOverride, '(?m)^FOO=')).Count -ne 1 -or $envOverride -notmatch 'FOO=new') {
    throw "env assignment did not override exported variable once: $envOverride"
}

Write-Host '[verify] awk nested arrays and getline targets (1.3.11)' -ForegroundColor Cyan
$awkNestedProg = 'BEGIN { a["x"]["y"] = 1; a["x"]["z"] = 2; print a["x"]["y"], a["x"]["z"], length(a), length(a["x"]); a["x"]["y"] += 4; print a["x"]["y"]; delete a["x"]["y"]; print ("y" in a["x"]), length(a["x"]); t[1][2][3] = "d"; print t[1][2][3], length(t[1][2]); delete t[1][2][3]; print length(t[1][2]); split("p q", a["s"]); match("ab12", /([a-z]+)([0-9]+)/, a["m"]); print length(a["s"]), a["s"][2], a["m"][1], a["m"][2], length(a["m"]); c["k"]["n"] = 1; bump(c["k"]); print c["k"]["n"], c["k"]["z"]; } function bump(arr) { arr["n"] = 42; arr["z"] = "ok"; }'
$awkNestedOut = (& $shell -c "awk '$awkNestedProg'" 2>&1 | Out-String).Trim()
$awkNestedExpected = @('1 2 1 2','5','0 1','d 1','0','2 q ab 12 9','42 ok') -join "`n"
if ($LASTEXITCODE -ne 0 -or ($awkNestedOut -replace "`r`n", "`n") -ne $awkNestedExpected) {
    throw "awk nested array regression failed: exit=$LASTEXITCODE output=$awkNestedOut"
}
$awkNestedFile = Join-Path $env:TEMP ('winshell_awk_nested_' + [guid]::NewGuid().ToString('N') + '.txt')
try {
    [IO.File]::WriteAllText($awkNestedFile, "nested-line`n", (New-Object Text.UTF8Encoding($false)))
    $awkNestedPath = $awkNestedFile -replace '\\', '/'
    $awkGetProg = 'BEGIN { getline a["x"]["y"] < "' + $awkNestedPath + '"; print a["x"]["y"], length(a["x"]); close("' + $awkNestedPath + '") }'
    $awkGetOut = (& $shell -c "awk '$awkGetProg'" 2>&1 | Out-String).Trim()
    if ($LASTEXITCODE -ne 0 -or $awkGetOut -ne 'nested-line 1') {
        throw "awk nested getline regression failed: exit=$LASTEXITCODE output=$awkGetOut"
    }
} finally {
    Remove-Item -LiteralPath $awkNestedFile -Force -ErrorAction SilentlyContinue
}

Write-Host '[verify] awk bidirectional |& coprocesses (1.3.12)' -ForegroundColor Cyan
$awkCoprocProg = 'BEGIN { c1 = "while read x; do echo \"A:$x\"; done"; c2 = "while read x; do echo \"B:$x\"; done"; print "one" |& c1; print "two" |& c2; c2 |& getline r2; print r2; c1 |& getline r1; print r1; print "more" |& c1; c1 |& getline r; print r; print close(c1), close(c2); print "again" |& c1; c1 |& getline r; print r; print close(c1) }'
$awkCoprocOut = (& $shell -c "awk '$awkCoprocProg'" 2>&1 | Out-String).Trim()
$awkCoprocExpected = @('B:two','A:one','A:more','0 0','A:again','0') -join "`n"
if ($LASTEXITCODE -ne 0 -or ($awkCoprocOut -replace "`r`n", "`n") -ne $awkCoprocExpected) {
    throw "awk |& coprocess regression failed: exit=$LASTEXITCODE output=$awkCoprocOut"
}
$awkCoprocEofProg = 'BEGIN { c = "echo hello"; c |& getline x; print "x=" x; print "eof=" (c |& getline y); print close(c) }'
$awkCoprocEofOut = (& $shell -c "awk '$awkCoprocEofProg'" 2>&1 | Out-String).Trim()
if ($LASTEXITCODE -ne 0 -or ($awkCoprocEofOut -replace "`r`n", "`n") -ne "x=hello`neof=0`n0") {
    throw "awk |& coprocess EOF regression failed: exit=$LASTEXITCODE output=$awkCoprocEofOut"
}

Write-Host '[verify] declare -g on shadowed global namerefs (1.3.13)' -ForegroundColor Cyan
$gDeclareCmd = 'x=global; declare -n ref=x; f(){ local x=local; declare -g ref=new; echo "in:$x/$ref"; }; f; echo "out:$x/$ref"; x=global; declare -n ref2=x; f(){ local ref2=localref; declare -g ref2=new; echo "in:$ref2"; }; f; echo "out:$x/$ref2"; declare -n ref3=missing3; f(){ local missing3=local; declare -g ref3=new; echo "in:$missing3"; }; f; echo "out:$missing3/$ref3"; declare -i ix=1; declare -n iref=ix; f(){ local ix=2; declare -g iref=3+4; echo "in:$ix"; }; f; echo "out:$ix/$iref"; x=regular; f(){ local x=local; declare -g x=new; echo "in:$x"; }; f; echo "out:$x"'
$gDeclareOut = (& $shell -c $gDeclareCmd 2>&1 | Out-String).Trim()
$gDeclareExpected = @('in:local/local','out:new/new','in:localref','out:new/new','in:local','out:new/new','in:2','out:7/7','in:local','out:new') -join "`n"
if ($LASTEXITCODE -ne 0 -or ($gDeclareOut -replace "`r`n", "`n") -ne $gDeclareExpected) {
    throw "declare -g shadowed nameref regression failed: exit=$LASTEXITCODE output=$gDeclareOut"
}

Write-Host '[verify] shell coproc + read -u + dynamic fd redirect (1.3.14)' -ForegroundColor Cyan
$coprocCmd = @'
coproc cat
echo hello >&${COPROC[1]}
read -r r <&${COPROC[0]}
echo "r1=$r"
echo again >&${COPROC[1]}
read -u ${COPROC[0]} r
echo "r2=$r"
[ "$COPROC_PID" = "$!" ]; echo "pid=$?"
eval "exec ${COPROC[1]}>&-"
wait; echo "w=$?"
coproc a { while read -r l; do echo "A:$l"; done; }
coproc b { while read -r l; do echo "B:$l"; done; }
echo one >&${a[1]}; echo two >&${b[1]}
read -r ra <&${a[0]}; read -r rb <&${b[0]}
echo "$ra|$rb"
echo three >&${a[1]}; read -u ${a[0]} ra; echo "$ra"
eval "exec ${a[1]}>&- ${b[1]}>&-"
wait; echo "mw=$?"
greet(){ read -r who; echo "hi $who"; }
coproc gf { greet; }
echo bob >&${gf[1]}; read -r x <&${gf[0]}; echo "$x"
eval "exec ${gf[1]}>&-"; wait
coproc ee { :; }
read -r z <&${ee[0]}; echo "eof=$?"
wait
coproc ss ( echo sub; )
read -r z <&${ss[0]}; echo "$z"; wait
'@
$coprocFile = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_coproc_verify_$PID.sh")
try {
    [IO.File]::WriteAllText($coprocFile, $coprocCmd, (New-Object Text.UTF8Encoding($false)))
    $coprocOut = (& $shell $coprocFile 2>&1 | Out-String).Trim()
    $coprocExpected = @('r1=hello','r2=again','pid=0','w=0','A:one|B:two','A:three','mw=0','hi bob','eof=1','sub') -join "`n"
    if ($LASTEXITCODE -ne 0 -or ($coprocOut -replace "`r`n", "`n") -ne $coprocExpected) {
        throw "shell coproc regression failed: exit=$LASTEXITCODE output=$coprocOut"
    }
} finally {
    Remove-Item -LiteralPath $coprocFile -Force -ErrorAction SilentlyContinue
}
$coprocBadSyntax = (& $shell -c 'coproc' 2>&1 | Out-String)
if ($LASTEXITCODE -ne 2 -or $coprocBadSyntax -notmatch 'syntax error') {
    throw "coproc empty syntax check failed: exit=$LASTEXITCODE output=$coprocBadSyntax"
}
$readBadU = (& $shell -c 'read -u' 2>&1 | Out-String)
if ($LASTEXITCODE -ne 2 -or $readBadU -notmatch 'option requires an argument') {
    throw "read -u missing argument check failed: exit=$LASTEXITCODE output=$readBadU"
}
$readClosed = (& $shell -c 'read -u 9 x' 2>&1 | Out-String)
if ($LASTEXITCODE -ne 1 -or $readClosed -notmatch 'invalid file descriptor') {
    throw "read -u closed fd check failed: exit=$LASTEXITCODE output=$readClosed"
}
$dynBad = (& $shell -c 'echo hi >&nope' 2>&1 | Out-String)
if ($LASTEXITCODE -ne 1 -or $dynBad -notmatch 'ambiguous redirect') {
    throw "dynamic fd redirect error check failed: exit=$LASTEXITCODE output=$dynBad"
}

Write-Host '[verify] tr mapping order, squeeze set, classes and streaming (1.3.15)' -ForegroundColor Cyan
$trCmd = @'
printf 'a  b\tc\n' | tr -s '[:space:]'
echo "---"
printf 'abc' | tr 'cba' '123'
echo
echo "---"
printf 'aabbccddeeff\n' | tr -ds 'a' 'b'
echo "---"
printf 'a1! b2?' | tr '[:punct:]' '*'
echo
coproc tr a-z A-Z
echo hello >&${COPROC[1]}
read -r l <&${COPROC[0]}
echo "resp=$l"
eval "exec ${COPROC[1]}>&-"
wait
echo done=$?
'@
$trFile = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_tr_verify_$PID.sh")
try {
    [IO.File]::WriteAllText($trFile, $trCmd, (New-Object Text.UTF8Encoding($false)))
    $trOut = (& $shell $trFile 2>&1 | Out-String).Trim()
    $trExpected = @("a b`tc", '---', '321', '---', 'bccddeeff', '---', 'a1* b2*', 'resp=HELLO', 'done=0') -join "`n"
    if ($LASTEXITCODE -ne 0 -or ($trOut -replace "`r`n", "`n") -ne $trExpected) {
        throw "tr regression failed: exit=$LASTEXITCODE output=$trOut"
    }
} finally {
    Remove-Item -LiteralPath $trFile -Force -ErrorAction SilentlyContinue
}
$trBadClass = (& $shell -c "tr '[:bogus:]' a < /dev/null" 2>&1 | Out-String)
if ($LASTEXITCODE -ne 1 -or $trBadClass -notmatch 'invalid character class') {
    throw "tr invalid class check failed: exit=$LASTEXITCODE output=$trBadClass"
}
$trBadRange = (& $shell -c "tr 'z-a' a < /dev/null" 2>&1 | Out-String)
if ($LASTEXITCODE -ne 1 -or $trBadRange -notmatch 'reverse collating sequence order') {
    throw "tr reverse range check failed: exit=$LASTEXITCODE output=$trBadRange"
}

Write-Host '[verify] streaming line filters and uniq/cut/fold/rev fixes (1.3.16)' -ForegroundColor Cyan
$lineFilterCmd = @'
printf 'a\na\nb\n' | uniq -c
echo "---"
printf 'a one\na two\nb one\nA three\n' | uniq -w 0
echo "---"
printf 'p\np\nq\nr\nr\nr\n' | uniq -D
echo "---"
printf 'a:b:c\n1:2:3\n' | cut -d: -f1,3
echo "---"
printf 'abcdef\n' | cut -n -c2-4
echo "---"
printf 'hello world' | fold -s -w 6 | od -An -tx1 | tr -d ' \n'
echo ""
echo "---"
printf 'abcdef' | fold -w 4
echo ""
echo "---"
printf 'abc' | rev
echo "---"
printf 'a\r\nb\r\n' | dos2unix | od -An -tx1 | tr -d ' \n'
echo ""
printf 'a\nb\r\nc' | unix2dos | od -An -tx1 | tr -d ' \n'
echo ""
coproc cut -d: -f2
echo a:b:c >&${COPROC[1]}
read -r l <&${COPROC[0]}
echo "cut=$l"
eval "exec ${COPROC[1]}>&-"
wait
echo done=$?
'@
$lfFile = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_lf_verify_$PID.sh")
$lfA = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_lf_a_$PID.txt")
$lfB = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_lf_b_$PID.txt")
try {
    [IO.File]::WriteAllText($lfFile, $lineFilterCmd, (New-Object Text.UTF8Encoding($false)))
    $lfOut = (& $shell $lfFile 2>&1 | Out-String).TrimEnd()
    $lfExpected = @('      2 a','      1 b','---','a one','---','p','p','r','r','r','---','a:c','1:3','---','bcd','---','68656c6c6f200a776f726c64','---','abcd','ef','---','cba','---','610a620a','610d0a620d0a63','cut=b','done=0') -join "`n"
    if ($LASTEXITCODE -ne 0 -or ($lfOut -replace "`r`n", "`n") -ne $lfExpected) {
        throw "streaming line filter regression failed: exit=$LASTEXITCODE output=$lfOut"
    }
    [IO.File]::WriteAllText($lfA, "1:2`n3:4`n", (New-Object Text.UTF8Encoding($false)))
    [IO.File]::WriteAllText($lfB, "5:6`n7:8`n", (New-Object Text.UTF8Encoding($false)))
    $cutFiles = (& $shell -c "cut -d: -f2 `"$lfA`" `"$lfB`"" 2>&1 | Out-String).Trim()
    if ($LASTEXITCODE -ne 0 -or ($cutFiles -replace "`r`n", "`n") -ne "2`n4`n6`n8") {
        throw "cut multi-file regression failed: exit=$LASTEXITCODE output=$cutFiles"
    }
    $revFiles = (& $shell -c "printf 'abc\n' > `"$lfA`"; printf 'xyz\n' > `"$lfB`"; rev `"$lfA`" `"$lfB`"" 2>&1 | Out-String).Trim()
    if ($LASTEXITCODE -ne 0 -or ($revFiles -replace "`r`n", "`n") -ne "cba`nzyx") {
        throw "rev multi-file regression failed: exit=$LASTEXITCODE output=$revFiles"
    }
} finally {
    Remove-Item -LiteralPath $lfFile, $lfA, $lfB -Force -ErrorAction SilentlyContinue
}
$cutBad = (& $shell -c 'cut -d: -f0' 2>&1 | Out-String)
if ($LASTEXITCODE -ne 1 -or $cutBad -notmatch 'invalid range') {
    throw "cut invalid range check failed: exit=$LASTEXITCODE output=$cutBad"
}
$foldBad = (& $shell -c 'fold -w 0' 2>&1 | Out-String)
if ($LASTEXITCODE -ne 1 -or $foldBad -notmatch 'invalid number of columns') {
    throw "fold zero width check failed: exit=$LASTEXITCODE output=$foldBad"
}

Write-Host '[verify] nl/expand/unexpand fixes and streaming (1.3.17)' -ForegroundColor Cyan
$nxA = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_nx_a_$PID.txt")
$nxB = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_nx_b_$PID.txt")
$nxScript = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_nx_$PID.sh")
try {
    [IO.File]::WriteAllText($nxA, "alpha`n`nbeta`n", (New-Object Text.UTF8Encoding($false)))
    [IO.File]::WriteAllText($nxB, "one`n`ntwo`n", (New-Object Text.UTF8Encoding($false)))
    $nlOut = (& $shell -c "nl `"$nxA`" `"$nxB`"" 2>&1 | Out-String).TrimEnd()
    $nlExpected = @("     1`talpha", (' ' * 7), "     2`tbeta", "     3`tone", (' ' * 7), "     4`ttwo") -join "`n"
    if ($LASTEXITCODE -ne 0 -or ($nlOut -replace "`r`n", "`n") -ne $nlExpected) {
        throw "nl multi-file regression failed: exit=$LASTEXITCODE output=$nlOut"
    }
    $nlScript = @(
        'coproc expand -t 4',
        "printf 'a\tb\n' >&`${COPROC[1]}",
        'IFS= read -r line <&${COPROC[0]}',
        'printf ''%s\n'' "$line" | od -An -tx1 | tr -d '' \n''',
        'echo ""',
        'eval "exec ${COPROC[1]}>&-"',
        'wait',
        'coproc unexpand -a',
        "printf 'a       b\n' >&`${COPROC[1]}",
        'IFS= read -r line <&${COPROC[0]}',
        'printf ''%s\n'' "$line" | od -An -tx1 | tr -d '' \n''',
        'echo ""',
        'eval "exec ${COPROC[1]}>&-"',
        'wait'
    ) -join "`n"
    [IO.File]::WriteAllText($nxScript, $nlScript, (New-Object Text.UTF8Encoding($false)))
    $nxOut = (& $shell $nxScript 2>&1 | Out-String).TrimEnd()
    if ($LASTEXITCODE -ne 0 -or ($nxOut -replace "`r`n", "`n") -ne "61202020620a`n6109620a") {
        throw "expand/unexpand coproc streaming regression failed: exit=$LASTEXITCODE output=$nxOut"
    }
} finally {
    Remove-Item -LiteralPath $nxA, $nxB, $nxScript -Force -ErrorAction SilentlyContinue
}
foreach ($bad in @('nl -b x', 'nl -q', 'nl -w 0', 'nl -n xx', 'expand -q', 'unexpand -q')) {
    $badOut = (& $shell -c $bad 2>&1 | Out-String)
    if ($LASTEXITCODE -ne 1) {
        throw "strict option check failed for [$bad]: exit=$LASTEXITCODE output=$badOut"
    }
}
Write-Host '[verify] paste/comm streaming and sort semantics fixes (1.3.18)' -ForegroundColor Cyan
$sp = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_sp_$PID")
[IO.Directory]::CreateDirectory($sp) | Out-Null
$vP1 = [IO.Path]::Combine($sp, 'p1.txt'); $vP2 = [IO.Path]::Combine($sp, 'p2.txt')
$vP3 = [IO.Path]::Combine($sp, 'p3.txt'); $vC1 = [IO.Path]::Combine($sp, 'c1.txt')
$vC2 = [IO.Path]::Combine($sp, 'c2.txt'); $vLead = [IO.Path]::Combine($sp, 'lead.txt')
$vOff = [IO.Path]::Combine($sp, 'off.txt'); $vUns = [IO.Path]::Combine($sp, 'uns.txt')
$vZ1 = [IO.Path]::Combine($sp, 'z1.bin'); $vZ2 = [IO.Path]::Combine($sp, 'z2.bin')
$vScript = [IO.Path]::Combine($sp, 'run.sh'); $vOutTxt = [IO.Path]::Combine($sp, 'out_sort.txt')
try {
    [IO.File]::WriteAllText($vP1, "a1`na2`n`na4", (New-Object Text.UTF8Encoding($false))) | Out-Null
    [IO.File]::WriteAllText($vP2, "b1`nb2`n", (New-Object Text.UTF8Encoding($false))) | Out-Null
    [IO.File]::WriteAllText($vP3, "c1", (New-Object Text.UTF8Encoding($false))) | Out-Null
    [IO.File]::WriteAllText($vC1, "a`nb`nd`nd`n", (New-Object Text.UTF8Encoding($false))) | Out-Null
    [IO.File]::WriteAllText($vC2, "b`nc`nd`ne`n", (New-Object Text.UTF8Encoding($false))) | Out-Null
    [IO.File]::WriteAllText($vLead, "  b`n a`n   a`n", (New-Object Text.UTF8Encoding($false))) | Out-Null
    [IO.File]::WriteAllText($vOff, "x:az:9`ny:za:8`nz:a:7`nw::6`n", (New-Object Text.UTF8Encoding($false))) | Out-Null
    [IO.File]::WriteAllText($vUns, "b`na`n", (New-Object Text.UTF8Encoding($false))) | Out-Null
    [IO.File]::WriteAllText($vZ1, "a`0b`0d`0d`0", (New-Object Text.UTF8Encoding($false))) | Out-Null
    [IO.File]::WriteAllText($vZ2, "b`0c`0d`0e`0", (New-Object Text.UTF8Encoding($false))) | Out-Null
    $cmdLines = @(
        'paste "@P1@" "@P2@" "@P3@"',
        "echo '---'",
        "paste -s -d ',;' `"@P1@`" `"@P2@`"",
        "echo '---'",
        "printf 'a\nb\nc\nd\n' | paste -s - - | od -An -tx1 | tr -d ' \n'",
        'echo ""',
        "echo '---'",
        "printf 'a\nb\nc\nd\n' | paste - - | od -An -tx1 | tr -d ' \n'",
        'echo ""',
        "echo '---'",
        'comm "@C1@" "@C2@"',
        "echo '---'",
        'comm --total -123 "@C1@" "@C2@"',
        "echo '---'",
        'comm --output-delimiter=XY -3 "@C1@" "@C2@"',
        "echo '---'",
        "comm -z `"@Z1@`" `"@Z2@`" | od -An -tx1 | tr -d ' \n'",
        'echo ""',
        "echo '---'",
        'sort -k1,1 "@LEAD@"',
        "echo '---'",
        'sort -t: -k2.2,2.2 "@OFF@"',
        "echo '---'",
        'sort -t: -k2.2,2.2n "@OFF@"',
        "echo '---'",
        "printf '+2\n-1\n' | sort -n",
        "echo '---'",
        "printf '100000000000000000000\n99999999999999999999\n' | sort -n",
        "echo '---'",
        "printf 'abc\nNaN\n-inf\n-3\n' | sort -g"
    )
    $cmd = $cmdLines -join "`n"
    $cmd = $cmd.Replace('@P1@', ($vP1 -replace '\\', '/')).Replace('@P2@', ($vP2 -replace '\\', '/')).Replace('@P3@', ($vP3 -replace '\\', '/')).Replace('@C1@', ($vC1 -replace '\\', '/')).Replace('@C2@', ($vC2 -replace '\\', '/')).Replace('@LEAD@', ($vLead -replace '\\', '/')).Replace('@OFF@', ($vOff -replace '\\', '/')).Replace('@Z1@', ($vZ1 -replace '\\', '/')).Replace('@Z2@', ($vZ2 -replace '\\', '/'))
    [IO.File]::WriteAllText($vScript, $cmd, (New-Object Text.UTF8Encoding($false)))
    $out = (& $shell $vScript 2>&1 | Out-String).TrimEnd()
    $expected = @(
        "a1`tb1`tc1", "a2`tb2`t", "`t`t", "a4`t`t",
        '---', 'a1,a2;,a4', 'b1,b2',
        '---', '610962096309640a0a',
        '---', '6109620a6309640a',
        '---', 'a', "`t`tb", "`tc", "`t`td", 'd', "`te",
        '---', "2`t2`t2`ttotal",
        '---', 'a', 'XYc', 'd', 'XYe',
        '---', '610009096200096300090964006400096500',
        '---', '   a', '  b', ' a',
        '---', 'w::6', 'z:a:7', 'y:za:8', 'x:az:9',
        '---', 'x:az:9', 'y:za:8', 'z:a:7', 'w::6',
        '---', '-1', '+2',
        '---', '99999999999999999999', '100000000000000000000',
        '---', 'abc', 'NaN', '-inf', '-3'
    ) -join "`n"
    if ($LASTEXITCODE -ne 0 -or ($out -replace "`r`n", "`n") -ne $expected) {
        throw "paste/comm/sort regression failed: exit=$LASTEXITCODE output=$out"
    }
    foreach ($bad in @("sort -t '::' `"$vOff`"", "sort -t '' `"$vOff`"", "sort -c `"$vC1`" `"$vC2`"", "sort -c -o `"$vOutTxt`" `"$vC1`"", "sort -k0 `"$vOff`"", "sort -k2, `"$vOff`"", 'paste -q')) {
        $badOut = (& $shell -c $bad 2>&1 | Out-String)
        if ($LASTEXITCODE -ne 2 -and $bad -ne 'paste -q') {
            throw "sort strict option check failed for [$bad]: exit=$LASTEXITCODE output=$badOut"
        }
        if ($bad -eq 'paste -q' -and $LASTEXITCODE -ne 1) {
            throw "paste strict option check failed: exit=$LASTEXITCODE output=$badOut"
        }
    }
    $co = (& $shell -c "comm --check-order `"$vUns`" `"$vUns`"" 2>&1 | Out-String)
    if ($LASTEXITCODE -ne 1 -or $co -notmatch 'file 1 is not in sorted order') {
        throw "comm --check-order regression failed: exit=$LASTEXITCODE output=$co"
    }
    $cm = & $shell -c "comm `"$sp\missing_xyz`" `"$vC2`"" 2>$null
    if ($LASTEXITCODE -ne 1 -or ($cm -join '').Length -ne 0) {
        throw "comm missing-file regression failed: exit=$LASTEXITCODE output=$cm"
    }
} finally {
    Remove-Item -LiteralPath $sp -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host '[verify] join streaming and GNU semantics fixes (1.3.19)' -ForegroundColor Cyan
$jp = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_j_$PID")
[IO.Directory]::CreateDirectory($jp) | Out-Null
$j1 = [IO.Path]::Combine($jp, 'j1.txt'); $j2 = [IO.Path]::Combine($jp, 'j2.txt')
$je1 = [IO.Path]::Combine($jp, 'je1.txt'); $je2 = [IO.Path]::Combine($jp, 'je2.txt')
$jh1 = [IO.Path]::Combine($jp, 'jh1.txt'); $jh2 = [IO.Path]::Combine($jp, 'jh2.txt')
$ju = [IO.Path]::Combine($jp, 'ju.txt'); $js = [IO.Path]::Combine($jp, 'js.txt')
$jn1 = [IO.Path]::Combine($jp, 'jn1.bin'); $jn2 = [IO.Path]::Combine($jp, 'jn2.bin')
$jscript = [IO.Path]::Combine($jp, 'run.sh'); $jout = [IO.Path]::Combine($jp, 'out.txt')
try {
    $u8 = New-Object Text.UTF8Encoding($false)
    [IO.File]::WriteAllText($j1, "a 1`nb 2`nd 4`n", $u8) | Out-Null
    [IO.File]::WriteAllText($j2, "a A`nb B`ne E`n", $u8) | Out-Null
    [IO.File]::WriteAllText($je1, "a:1::x`nb:2:y:`n", $u8) | Out-Null
    [IO.File]::WriteAllText($je2, "a:A:1`nb:B:`n", $u8) | Out-Null
    [IO.File]::WriteAllText($jh1, "id name`n1 alice`n", $u8) | Out-Null
    [IO.File]::WriteAllText($jh2, "id city`n1 paris`n", $u8) | Out-Null
    [IO.File]::WriteAllText($ju, "b 1`na 2`n", $u8) | Out-Null
    [IO.File]::WriteAllText($js, "a 3`nb 4`n", $u8) | Out-Null
    [IO.File]::WriteAllText($jn1, "a`0x`n", $u8) | Out-Null
    [IO.File]::WriteAllText($jn2, "a`0A`n", $u8) | Out-Null
    $jl = @(
        'join "@J1@" "@J2@"',
        "echo '---'",
        'join -a1 -a2 -t: -e MISSING "@JE1@" "@JE2@"',
        "echo '---'",
        'join -t: -o 0,1.2,2.2,2.3 -e NA "@JE1@" "@JE2@"',
        "echo '---'",
        'join --header "@JH1@" "@JH2@"',
        "echo '---'",
        'join -v 1 "@J1@" "@J2@"',
        "echo '---'",
        "join -t '\0' `"@JN1@`" `"@JN2@`" | od -An -tx1 | tr -d ' \n'",
        'echo ""',
        "echo '---'",
        'join --ignore-case "@J1@" "@J2@"'
    )
    $jc = $jl -join "`n"
    $jc = $jc.Replace('@J1@', ($j1 -replace '\\', '/')).Replace('@J2@', ($j2 -replace '\\', '/')).Replace('@JE1@', ($je1 -replace '\\', '/')).Replace('@JE2@', ($je2 -replace '\\', '/')).Replace('@JH1@', ($jh1 -replace '\\', '/')).Replace('@JH2@', ($jh2 -replace '\\', '/')).Replace('@JN1@', ($jn1 -replace '\\', '/')).Replace('@JN2@', ($jn2 -replace '\\', '/'))
    [IO.File]::WriteAllText($jscript, $jc, $u8) | Out-Null
    $joutText = (& $shell $jscript 2>&1 | Out-String).TrimEnd()
    $jexp = @(
        'a 1 A', 'b 2 B',
        '---', 'a:1:MISSING:x:A:1', 'b:2:y:MISSING:B:MISSING',
        '---', 'a:1:A:1', 'b:2:B:NA',
        '---', 'id name city', '1 alice paris',
        '---', 'd 4',
        '---', '61007800410a',
        '---', 'a 1 A', 'b 2 B'
    ) -join "`n"
    if (($joutText -replace "`r`n", "`n") -ne $jexp) {
        throw "join regression failed: output=$joutText"
    }
    $jo1 = & $shell -c "join `"$ju`" `"$js`"" 2>$null
    if ($LASTEXITCODE -ne 1 -or (($jo1 -join "`n") -replace "`r", '') -ne 'b 1 4') {
        throw "join default lazy order check failed: exit=$LASTEXITCODE output=$jo1"
    }
    $jo2 = & $shell -c "join --check-order `"$ju`" `"$js`"" 2>$null
    if ($LASTEXITCODE -ne 1 -or ($jo2 -join '').Length -ne 0) {
        throw "join --check-order abort failed: exit=$LASTEXITCODE output=$jo2"
    }
    $jo3 = & $shell -c "join --nocheck-order `"$ju`" `"$js`"" 2>$null
    if ($LASTEXITCODE -ne 0 -or (($jo3 -join "`n") -replace "`r", '') -ne 'b 1 4') {
        throw "join --nocheck-order failed: exit=$LASTEXITCODE output=$jo3"
    }
    foreach ($jbad in @('join -t :: "@J1@" "@J2@"', 'join "@J1@"', 'join "@J1@" "@J2@" extra', 'join - -')) {
        $jcmd = $jbad.Replace('@J1@', $j1).Replace('@J2@', $j2)
        $null = & $shell -c $jcmd 2>$null
        if ($LASTEXITCODE -ne 1) { throw "join strict option check failed for [$jbad]: exit=$LASTEXITCODE" }
    }
} finally {
    Remove-Item -LiteralPath $jp -Recurse -Force -ErrorAction SilentlyContinue
}Write-Host '[verify] xargs streaming, batching and GNU semantics fixes (1.3.20)' -ForegroundColor Cyan
$xp = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_x_$PID")
[IO.Directory]::CreateDirectory($xp) | Out-Null
$xa = [IO.Path]::Combine($xp, 'xa.txt'); $xe = [IO.Path]::Combine($xp, 'xe.txt')
$x0 = [IO.Path]::Combine($xp, 'x0.bin'); $xd = [IO.Path]::Combine($xp, 'xd.txt')
$xl = [IO.Path]::Combine($xp, 'xl.txt'); $xempty = [IO.Path]::Combine($xp, 'xempty.txt')
$xbig = [IO.Path]::Combine($xp, 'xbig.txt'); $xscript = [IO.Path]::Combine($xp, 'run.sh')
try {
    $u8 = New-Object Text.UTF8Encoding($false)
    [IO.File]::WriteAllText($xa, "a b`nc`n", $u8) | Out-Null
    [IO.File]::WriteAllText($xe, "a END b`n", $u8) | Out-Null
    [IO.File]::WriteAllText($x0, "a`0b c`0", $u8) | Out-Null
    [IO.File]::WriteAllText($xd, "a,,b,", $u8) | Out-Null
    [IO.File]::WriteAllText($xl, "a b`nc d`ne`n", $u8) | Out-Null
    [IO.File]::WriteAllText($xempty, "", $u8) | Out-Null
    $sb = New-Object Text.StringBuilder
    for ($k = 0; $k -lt 4500; $k++) { [void]$sb.Append("w$k ") }
    [IO.File]::WriteAllText($xbig, $sb.ToString(), $u8) | Out-Null
    $xlines = @(
        "xargs printf '[%s]\n' < '@XA@'",
        "echo '---'",
        "xargs -n 2 printf '<%s>\n' < '@XA@'",
        "echo '---'",
        "xargs -L 2 printf '[%s]\n' < '@XL@'",
        "echo '---'",
        "xargs -I {} printf '<%s>\n' 'pre{}post' < '@XA@'",
        "echo '---'",
        "xargs -0 printf '[%s]\n' < '@X0@'",
        "echo '---'",
        "xargs -d , printf '[%s]\n' < '@XD@'",
        "echo '---'",
        "xargs -E END printf '[%s]\n' < '@XE@'",
        "echo '---'",
        "xargs --max-args=2 printf '[%s]\n' < '@XA@'",
        "echo '---'",
        "xargs -P 2 -n 1 printf '[%s]\n' < '@XA@'",
        "echo '---'",
        "xargs -a '@XA@' printf '[%s]\n'",
        "echo '---'",
        "xargs -r printf '[%s]\n' < '@XEMPTY@'",
        "echo '---'",
        "xargs printf '%s\n' < '@XBIG@' | wc -l",
        "echo '---'",
        "xargs -s 200 printf '%s\n' < '@XBIG@' | wc -l",
        "echo '---'",
        "printf 'x -n 3\n' | xargs -- printf '[%s]\n'"
    )
    $xcmd = $xlines -join "`n"
    $xcmd = $xcmd.Replace('@XA@', ($xa -replace '\\', '/')).Replace('@XE@', ($xe -replace '\\', '/')).Replace('@X0@', ($x0 -replace '\\', '/')).Replace('@XD@', ($xd -replace '\\', '/')).Replace('@XL@', ($xl -replace '\\', '/')).Replace('@XEMPTY@', ($xempty -replace '\\', '/')).Replace('@XBIG@', ($xbig -replace '\\', '/'))
    [IO.File]::WriteAllText($xscript, $xcmd, $u8) | Out-Null
    $xout = (& $shell $xscript 2>&1 | Out-String).TrimEnd()
    $xexp = @(
        '[a]', '[b]', '[c]',
        '---', '<a>', '<b>', '<c>',
        '---', '[a]', '[b]', '[c]', '[d]', '[e]',
        '---', '<prea bpost>', '<precpost>',
        '---', '[a]', '[b c]',
        '---', '[a]', '[b]',
        '---', '[a]',
        '---', '[a]', '[b]', '[c]',
        '---', '[a]', '[b]', '[c]',
        '---', '[a]', '[b]', '[c]',
        '---', '---',
        '4500',
        '---', '4500',
        '---', '[x]', '[-n]', '[3]'
    ) -join "`n"
    if (($xout -replace "`r`n", "`n") -ne $xexp) {
        throw "xargs regression failed: output=$xout"
    }
    foreach ($xbad in @('xargs -n 2x printf x', 'xargs -n 0 printf x', 'xargs -L 0 printf x', 'xargs -P -1 printf x', 'xargs -s 0 printf x', "xargs -d ':x' printf x", 'xargs --bogus printf x', "xargs -a `"$xp\missing_x`" printf x", 'xargs -s 2 printf x')) {
        $null = & $shell -c $xbad 2>$null
        if ($LASTEXITCODE -ne 1) { throw "xargs strict option check failed for [$xbad]: exit=$LASTEXITCODE" }
    }
    $null = & $shell -c "printf 'x`n' | xargs nosuchcmd_x" 2>$null
    if ($LASTEXITCODE -ne 127) { throw "xargs missing command check failed: exit=$LASTEXITCODE" }
    $null = & $shell -c "printf 'x`ny`n' | xargs -n 1 sh -c 'exit 255'" 2>$null
    if ($LASTEXITCODE -ne 124) { throw "xargs exit 255 check failed: exit=$LASTEXITCODE" }
} finally {
    Remove-Item -LiteralPath $xp -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host '[verify] find predicate, printf and -exec + semantics fixes (1.3.21)' -ForegroundColor Cyan
$fp = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_f_$PID")
$fd = [IO.Path]::Combine($fp, 'd')
$fdel = [IO.Path]::Combine($fp, 'delwork')
[IO.Directory]::CreateDirectory((Join-Path $fd 'sub\deep')) | Out-Null
[IO.Directory]::CreateDirectory((Join-Path $fd 'empty')) | Out-Null
$fpw = $fp -replace '\\', '/'
$fu8 = New-Object Text.UTF8Encoding($false)
try {
    [IO.File]::WriteAllBytes((Join-Path $fp 's0'), [byte[]]::new(0))
    [IO.File]::WriteAllBytes((Join-Path $fp 's1'), [byte[]]::new(1))
    [IO.File]::WriteAllBytes((Join-Path $fp 's512'), [byte[]]::new(512))
    [IO.File]::WriteAllBytes((Join-Path $fp 's513'), [byte[]]::new(513))
    [IO.File]::WriteAllBytes((Join-Path $fp 's1024'), [byte[]]::new(1024))
    [IO.File]::WriteAllText((Join-Path $fd 'f1.txt'), 'x', $fu8) | Out-Null
    [IO.File]::WriteAllText((Join-Path $fd 'sub\f2.log'), 'y', $fu8) | Out-Null
    [IO.File]::WriteAllText((Join-Path $fd 'sub\deep\f3.TXT'), 'z', $fu8) | Out-Null
    function Invoke-FindCheck([string]$a) {
        $out = (& $shell -c "cd '$fpw'; find $a" 2>$null | Out-String)
        $rc = $LASTEXITCODE
        return @((($out -replace "`r`n", "`n").Trim()), $rc)
    }
    $r = Invoke-FindCheck ". -maxdepth 1 -type f -size 1024c"
    if ($r[1] -ne 0 -or $r[0] -ne './s1024') { throw "find -size 1024c failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-FindCheck ". -maxdepth 1 -type f -size 513c"
    if ($r[1] -ne 0 -or $r[0] -ne './s513') { throw "find -size 513c failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-FindCheck ". -type f -size 2 -name 's*' | sort"
    if ($r[1] -ne 0 -or $r[0] -ne "./s1024`n./s513") { throw "find -size 2 failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-FindCheck ". -type f -iregex '.*\.txt' | sort"
    if ($r[1] -ne 0 -or $r[0] -ne "./d/f1.txt`n./d/sub/deep/f3.TXT") { throw "find -iregex failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-FindCheck "d -type d -empty"
    if ($r[1] -ne 0 -or $r[0] -ne 'd/empty') { throw "find -empty failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-FindCheck "d/sub -depth -type d -print"
    if ($r[1] -ne 0 -or $r[0] -ne "d/sub/deep`nd/sub") { throw "find -depth order failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-FindCheck "d -type f -name '*.txt' -print -quit"
    if ($r[1] -ne 0 -or $r[0] -ne 'd/f1.txt') { throw "find -quit failed: out=[$($r[0])] rc=$($r[1])" }
    $null = & $shell -c "cd '$fpw'; find . -maxdepth 1 -name s1 -printf 'x\0y' > fout.bin" 2>$null
    if ($LASTEXITCODE -ne 0) { throw "find -printf nul command failed: exit=$LASTEXITCODE" }
    $fb = [IO.File]::ReadAllBytes((Join-Path $fp 'fout.bin'))
    if ($fb.Length -ne 3 -or $fb[0] -ne 120 -or $fb[1] -ne 0 -or $fb[2] -ne 121) { throw "find -printf NUL failed: len=$($fb.Length) bytes=$($fb -join ',')" }
    $r = Invoke-FindCheck "d -type f -exec printf 'A[%s]\n' {} + -exec printf 'B[%s]\n' {} +"
    $fl = $r[0] -split "`n"
    if ($r[1] -ne 0 -or $fl.Count -ne 6 -or $fl[0] -notmatch '^A\[' -or $fl[2] -notmatch '^A\[' -or $fl[3] -notmatch '^B\[' -or $fl[5] -notmatch '^B\[') { throw "find multiple -exec + batching failed: out=[$($r[0])] rc=$($r[1])" }
    foreach ($rep in 1..2) {
        if (Test-Path -LiteralPath $fdel) { Remove-Item -LiteralPath $fdel -Recurse -Force }
        [IO.Directory]::CreateDirectory((Join-Path $fdel 'sub.tmp')) | Out-Null
        [IO.File]::WriteAllText((Join-Path $fdel 'a.tmp'), '1', $fu8) | Out-Null
        [IO.File]::WriteAllText((Join-Path $fdel 'b.log'), '2', $fu8) | Out-Null
        $r = Invoke-FindCheck "delwork -name '*.tmp' -delete -o -name 'b.log' -print"
        if ($r[1] -ne 0 -or $r[0] -ne 'delwork/b.log') { throw "find -delete OR branch failed (rep $rep): out=[$($r[0])] rc=$($r[1])" }
        if ((Test-Path -LiteralPath (Join-Path $fdel 'a.tmp')) -or (Test-Path -LiteralPath (Join-Path $fdel 'sub.tmp')) -or -not (Test-Path -LiteralPath (Join-Path $fdel 'b.log'))) { throw "find -delete OR branch filesystem state wrong (rep $rep)" }
    }
    foreach ($fbad in @('find . -maxdepth 1 -type x', 'find . -size x', 'find . -maxdepth -1', 'find . -mtime 2x', 'find d -execdir echo {} ;')) {
        $null = & $shell -c "cd '$fpw'; $fbad" 2>$null
        if ($LASTEXITCODE -ne 1) { throw "find strict option check failed for [$fbad]: exit=$LASTEXITCODE" }
    }
} finally {
    Remove-Item -LiteralPath $fp -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host '[verify] sort obsolete +POS/-POS key syntax (1.3.22)' -ForegroundColor Cyan
$sp = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_s_$PID")
[IO.Directory]::CreateDirectory($sp) | Out-Null
$sf = [IO.Path]::Combine($sp, 's.txt'); $sf2 = [IO.Path]::Combine($sp, 's2.txt')
$su8 = New-Object Text.UTF8Encoding($false)
try {
    [IO.File]::WriteAllText($sf, "b 2`na 10`nc 1`nd 02`n", $su8) | Out-Null
    [IO.File]::WriteAllText($sf2, "ba`nab`nca`nbb`n", $su8) | Out-Null
    $spw = $sp -replace '\\', '/'
    function Invoke-SortOld([string]$a, [string]$fc) {
        $out = (& $shell -c "sort $a '$spw/$fc'" 2>$null | Out-String)
        $rc = $LASTEXITCODE
        return @((($out -replace "`r`n", "`n").Trim()), $rc)
    }
    $r = Invoke-SortOld '+1' 's.txt'
    if ($r[1] -ne 0 -or $r[0] -ne "d 02`nc 1`na 10`nb 2") { throw "sort +1 failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-SortOld '+1 -2n' 's.txt'
    if ($r[1] -ne 0 -or $r[0] -ne "c 1`nb 2`nd 02`na 10") { throw "sort +1 -2n failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-SortOld '+1 -2r' 's.txt'
    if ($r[1] -ne 0 -or $r[0] -ne "b 2`na 10`nc 1`nd 02") { throw "sort +1 -2r failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-SortOld '+0.0 -0.1' 's2.txt'
    if ($r[1] -ne 0 -or $r[0] -ne "ab`nba`nbb`nca") { throw "sort +0.0 -0.1 failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-SortOld '+0.1 -0.2' 's2.txt'
    if ($r[1] -ne 0 -or $r[0] -ne "ba`nca`nab`nbb") { throw "sort +0.1 -0.2 failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-SortOld '+0 +1' 's.txt'
    if ($r[1] -ne 0 -or $r[0] -ne "a 10`nb 2`nc 1`nd 02") { throw "sort +0 +1 failed: out=[$($r[0])] rc=$($r[1])" }
    foreach ($sbad in @("sort +1x '$spw/s2.txt'", "sort -2 '$spw/s2.txt'")) {
        $null = & $shell -c $sbad 2>$null
        if ($LASTEXITCODE -ne 2) { throw "sort obsolete strict check failed for [$sbad]: exit=$LASTEXITCODE" }
    }
} finally {
    Remove-Item -LiteralPath $sp -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host '[verify] grep -z/--null-data streaming NUL records (1.3.23)' -ForegroundColor Cyan
$gp = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_g_$PID")
[IO.Directory]::CreateDirectory($gp) | Out-Null
$gzf = [IO.Path]::Combine($gp, 'z.bin'); $go = [IO.Path]::Combine($gp, 'zout.bin')
$gu8 = New-Object Text.UTF8Encoding($false)
function Get-AsciiHex([byte[]]$b) { return [Convert]::ToHexString($b) }
try {
    [IO.File]::WriteAllBytes($gzf, $gu8.GetBytes("alpha`0beta`0gamma alpha`0last no nul")) | Out-Null
    $gpw = $gp -replace '\\', '/'
    $gchecks = @(
        @("grep -z alpha z.bin", '616C7068610067616D6D6120616C70686100'),
        @("grep -zn alpha z.bin", '313A616C70686100333A67616D6D6120616C70686100'),
        @("grep -zo 'a[a-z]*' z.bin", '616C706861006100616D6D6100616C7068610061737400'),
        @("grep -z -c alpha z.bin", '320A'),
        @("grep -z -v beta z.bin", '616C7068610067616D6D6120616C706861006C617374206E6F206E756C00'),
        @("grep -z -A 1 alpha z.bin", '616C70686100626574610067616D6D6120616C706861006C617374206E6F206E756C00'),
        @("grep -z -l alpha z.bin", '7A2E62696E0A'),
        @("grep --null-data beta z.bin", '6265746100'),
        @("grep -z -x 'last no nul' z.bin", '6C617374206E6F206E756C00')
    )
    foreach ($gc in $gchecks) {
        $raw = & $shell -c "cd '$gpw'; $($gc[0]) > zout.bin" 2>$null
        if ($LASTEXITCODE -ne 0) { throw "grep -z check failed for [$($gc[0])]: exit=$LASTEXITCODE" }
        $hex = Get-AsciiHex ([IO.File]::ReadAllBytes($go))
        if ($hex -ne $gc[1]) { throw "grep -z output mismatch for [$($gc[0])]: got=$hex want=$($gc[1])" }
    }
} finally {
    Remove-Item -LiteralPath $gp -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host '[verify] grep --include/--exclude/--exclude-dir filtering (1.3.24)' -ForegroundColor Cyan
$ifp = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_i_$PID")
[IO.Directory]::CreateDirectory((Join-Path $ifp 'sub')) | Out-Null
[IO.Directory]::CreateDirectory((Join-Path $ifp 'keep')) | Out-Null
[IO.Directory]::CreateDirectory((Join-Path $ifp 'skip.log')) | Out-Null
$iu8 = New-Object Text.UTF8Encoding($false)
try {
    [IO.File]::WriteAllText((Join-Path $ifp 'a.txt'), "hit a`n", $iu8) | Out-Null
    [IO.File]::WriteAllText((Join-Path $ifp 'b.log'), "hit b`n", $iu8) | Out-Null
    [IO.File]::WriteAllText((Join-Path $ifp 'c.md'), "hit c`n", $iu8) | Out-Null
    [IO.File]::WriteAllText((Join-Path $ifp 'sub\x.txt'), "hit subx`n", $iu8) | Out-Null
    [IO.File]::WriteAllText((Join-Path $ifp 'sub\y.log'), "hit suby`n", $iu8) | Out-Null
    [IO.File]::WriteAllText((Join-Path $ifp 'keep\k.txt'), "hit keep`n", $iu8) | Out-Null
    [IO.File]::WriteAllText((Join-Path $ifp 'skip.log\z.txt'), "hit skipdir`n", $iu8) | Out-Null
    $ifw = $ifp -replace '\\', '/'
    function Invoke-GrepInc([string]$a) {
        $out = (& $shell -c "cd '$ifw'; grep $a" 2>$null | Out-String)
        return @((($out -replace "`r`n", "`n").Trim()), $LASTEXITCODE)
    }
    $r = Invoke-GrepInc "--include='*.txt' hit a.txt b.log"
    if ($r[1] -ne 0 -or $r[0] -ne 'a.txt:hit a') { throw "grep --include explicit files failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-GrepInc "-r --exclude='*.log' --include='*.txt' hit ."
    if ($r[1] -ne 0 -or $r[0] -notmatch 'c\.md' -or $r[0] -notmatch 'skip\.log/z\.txt') { throw "grep exclude/include order failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-GrepInc "-r --include='*.txt' --exclude='a.txt' hit ."
    if ($r[1] -ne 0 -or $r[0] -match '(^|\n)\./a\.txt' -or $r[0] -notmatch 'sub/x\.txt') { throw "grep include then exclude failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-GrepInc "-r --exclude-dir=sub --exclude-dir='*.log' hit ."
    if ($r[1] -ne 0 -or $r[0] -match 'sub/' -or $r[0] -match 'skip\.log/') { throw "grep --exclude-dir failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-GrepInc "-r --exclude=skip.log hit ."
    if ($r[1] -ne 0 -or $r[0] -notmatch 'skip\.log/z\.txt') { throw "grep --exclude dir mismatch failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-GrepInc "-r --include '*.txt' hit ."
    if ($r[1] -ne 0 -or $r[0] -match '\.(log|md):') { throw "grep separated --include failed: out=[$($r[0])] rc=$($r[1])" }
} finally {
    Remove-Item -LiteralPath $ifp -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host '[verify] grep --color ANSI output and auto/never (1.3.25)' -ForegroundColor Cyan
$cp = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_c_$PID")
[IO.Directory]::CreateDirectory($cp) | Out-Null
$cf = [IO.Path]::Combine($cp, 'a.txt'); $co = [IO.Path]::Combine($cp, 'cout.bin')
$cu8 = New-Object Text.UTF8Encoding($false)
try {
    [IO.File]::WriteAllText($cf, "alpha beta alpha`nfoo`nbeta`n", $cu8) | Out-Null
    $cpw = $cp -replace '\\', '/'
    $C = [char]27
    $mc = "$C[01;31m$C[K"; $rs = "$C[m$C[K"; $ln = "$C[32m$C[K"; $sp = "$C[36m$C[K"
    $cchecks = @(
        @("--color=always alpha a.txt", ("$mc" + 'alpha' + $rs + ' beta ' + $mc + 'alpha' + $rs + "`n")),
        @("--color=always -n alpha a.txt", ("$ln" + '1' + $rs + $sp + ':' + $rs + $mc + 'alpha' + $rs + ' beta ' + $mc + 'alpha' + $rs + "`n")),
        @("--color=always -A 1 beta a.txt", ('alpha ' + $mc + 'beta' + $rs + " alpha`nfoo`n" + $mc + 'beta' + $rs + "`n")),
        @("--color=auto alpha a.txt", "alpha beta alpha`n"),
        @("--color=never alpha a.txt", "alpha beta alpha`n")
    )
    foreach ($cc in $cchecks) {
        $raw = & $shell -c "cd '$cpw'; grep $($cc[0]) > cout.bin" 2>$null
        if ($LASTEXITCODE -ne 0) { throw "grep color check failed for [$($cc[0])]: exit=$LASTEXITCODE" }
        $got = [IO.File]::ReadAllText($co, $cu8) -replace "`r`n", "`n"
        if ($got -ne $cc[1]) { throw "grep color output mismatch for [$($cc[0])]: got=[$($got -replace $C,'E' -replace "`n",'|')] want=[$($cc[1] -replace $C,'E' -replace "`n",'|')]" }
    }
} finally {
    Remove-Item -LiteralPath $cp -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host '[verify] grep GREP_COLORS overrides and --exclude-from (1.3.26)' -ForegroundColor Cyan
$ep = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_e_$PID")
[IO.Directory]::CreateDirectory((Join-Path $ep 'sub')) | Out-Null
$eu8 = New-Object Text.UTF8Encoding($false)
try {
    [IO.File]::WriteAllText((Join-Path $ep 'a.txt'), "hit a`n", $eu8) | Out-Null
    [IO.File]::WriteAllText((Join-Path $ep 'b.log'), "hit b`n", $eu8) | Out-Null
    [IO.File]::WriteAllText((Join-Path $ep 'c.md'), "hit c`n", $eu8) | Out-Null
    [IO.File]::WriteAllText((Join-Path $ep 'sub\x.txt'), "hit x`n", $eu8) | Out-Null
    [IO.File]::WriteAllText((Join-Path $ep 'pat.txt'), "*.log`n*.md`n", $eu8) | Out-Null
    [IO.File]::WriteAllText((Join-Path $ep 'col.txt'), "alpha beta alpha`nfoo`nbeta`n", $eu8) | Out-Null
    $epw = $ep -replace '\\', '/'
    $out = (& $shell -c "cd '$epw'; grep -r --exclude-from=pat.txt hit ." 2>$null | Out-String)
    if ($LASTEXITCODE -ne 0 -or ($out -replace "`r`n", "`n").Trim() -ne "./a.txt:hit a`n./sub/x.txt:hit x") { throw "grep --exclude-from failed: out=[$out] rc=$LASTEXITCODE" }
    $null = & $shell -c "cd '$epw'; grep -r --exclude-from=no.txt hit ." 2>$null
    if ($LASTEXITCODE -ne 2) { throw "grep --exclude-from missing file check failed: exit=$LASTEXITCODE" }
    $C = [char]27
    $oldEnv = $env:GREP_COLORS
    try {
        $env:GREP_COLORS = 'ms=31:mc=32:fn=33:ln=34:bn=35:se=36'
        $raw = & $shell -c "cd '$epw'; grep --color=always -n -A 1 beta col.txt > cout.bin" 2>$null
        if ($LASTEXITCODE -ne 0) { throw "grep GREP_COLORS command failed: exit=$LASTEXITCODE" }
        $s = [IO.File]::ReadAllText((Join-Path $ep 'cout.bin'), $eu8) -replace "`r`n", "`n"
        $want1 = "$C[34m$C[K1$C[m$C[K$C[36m$C[K:$C[m$C[Kalpha $C[31m$C[Kbeta$C[m$C[K alpha`n"
        $want2 = "$C[34m$C[K2$C[m$C[K$C[36m$C[K-$C[m$C[Kfoo`n"
        $want3 = "$C[34m$C[K3$C[m$C[K$C[36m$C[K:$C[m$C[K$C[31m$C[Kbeta$C[m$C[K`n"
        if ($s -ne ($want1 + $want2 + $want3)) { throw "grep GREP_COLORS output mismatch: got=[$($s -replace $C,'E' -replace "`n",'|')]" }
    } finally { $env:GREP_COLORS = $oldEnv }
} finally {
    Remove-Item -LiteralPath $ep -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host '[verify] grep -b byte offsets with color/z/context (1.3.27)' -ForegroundColor Cyan
$bp = [IO.Path]::Combine([IO.Path]::GetTempPath(), "winshell_b_$PID")
[IO.Directory]::CreateDirectory($bp) | Out-Null
$bu8 = New-Object Text.UTF8Encoding($false)
try {
    [IO.File]::WriteAllText((Join-Path $bp 'a.txt'), "alpha`nbeta`nalpha`nfoo`n", $bu8) | Out-Null
    [IO.File]::WriteAllBytes((Join-Path $bp 'crlf.txt'), $bu8.GetBytes("alpha`r`nbeta`r`nalpha`r`n")) | Out-Null
    $bpw = $bp -replace '\\', '/'
    function Invoke-GrepOff([string]$a) {
        $out = (& $shell -c "cd '$bpw'; grep $a" 2>$null | Out-String)
        return @((($out -replace "`r`n", "`n").Trim()), $LASTEXITCODE)
    }
    $r = Invoke-GrepOff "-b alpha a.txt"
    if ($r[1] -ne 0 -or $r[0] -ne "0:alpha`n11:alpha") { throw "grep -b failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-GrepOff "-bn alpha a.txt"
    if ($r[1] -ne 0 -or $r[0] -ne "1:0:alpha`n3:11:alpha") { throw "grep -bn failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-GrepOff "-b -o 'a[a-z]*' a.txt"
    if ($r[1] -ne 0 -or $r[0] -ne "0:alpha`n9:a`n11:alpha") { throw "grep -b -o failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-GrepOff "-b -A 1 beta a.txt"
    if ($r[1] -ne 0 -or $r[0] -ne "6:beta`n11-alpha") { throw "grep -b -A failed: out=[$($r[0])] rc=$($r[1])" }
    $r = Invoke-GrepOff "-b alpha crlf.txt"
    if ($r[1] -ne 0 -or $r[0] -ne "0:alpha`n13:alpha") { throw "grep -b CRLF failed: out=[$($r[0])] rc=$($r[1])" }
    $C = [char]27; $oldEnv = $env:GREP_COLORS
    try {
        $env:GREP_COLORS = 'ms=31:fn=33:ln=34:bn=35:se=36'
        $null = & $shell -c "cd '$bpw'; grep --color=always -b -n alpha a.txt > bout.bin" 2>$null
        if ($LASTEXITCODE -ne 0) { throw "grep -b color failed: exit=$LASTEXITCODE" }
        $got = [IO.File]::ReadAllText((Join-Path $bp 'bout.bin'), $bu8) -replace "`r`n", "`n"
        $want = "$C[34m$C[K1$C[m$C[K$C[36m$C[K:$C[m$C[K$C[35m$C[K0$C[m$C[K$C[36m$C[K:$C[m$C[K$C[31m$C[Kalpha$C[m$C[K`n"
        $want += "$C[34m$C[K3$C[m$C[K$C[36m$C[K:$C[m$C[K$C[35m$C[K11$C[m$C[K$C[36m$C[K:$C[m$C[K$C[31m$C[Kalpha$C[m$C[K`n"
        if ($got -ne $want) { throw "grep -b color mismatch: got=[$($got -replace $C,'E' -replace "`n",'|')]" }
    } finally { $env:GREP_COLORS = $oldEnv }
} finally {
    Remove-Item -LiteralPath $bp -Recurse -Force -ErrorAction SilentlyContinue
}
if ($Proof) {
    $lake = Get-Command lake -ErrorAction SilentlyContinue
    if (-not $lake) { throw 'Proof check requested, but lake was not found in PATH' }
    Push-Location (Join-Path (Get-Location) 'proof')
    try {
        Invoke-Check -Name 'Lean proof build' -FilePath $lake.Source -Arguments @('build')
    } finally {
        Pop-Location
    }
}

Write-Host '[verify] all requested checks passed' -ForegroundColor Green
