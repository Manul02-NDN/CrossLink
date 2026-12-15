# check_license_compliance (Windows) — CrossLink ULAC-256 Edition
#  1. every built PE (.exe/.dll) imports only Windows system DLLs (dumpbin /dependents): kernel32, user32, ... and the
#     VC++ runtime of the toolchain (msvcp140/vcruntime140/ucrt api-ms-win-*) — no third-party library;
#  2. no copyleft / proprietary-SDK markers in the sources (GPL/LGPL/AGPL, Steinberg ASIO/VST SDK headers, JUCE, Qt);
#  3. THIRD_PARTY_NOTICES.md present, third-party components listed: expected 0.
param([string]$Source, [string]$Build, [string]$Ulac)
$ErrorActionPreference = 'Stop'
$fail = 0
$allowed = '^(kernel32|user32|gdi32|advapi32|ole32|oleaut32|shell32|shlwapi|ws2_32|iphlpapi|avrt|winmm|d2d1|dwrite|shcore|dwmapi|uxtheme|comctl32|comdlg32|mswsock|bcrypt|ntdll|setupapi|cfgmgr32|powrprof|version|msvcp140[_a-z0-9]*|vcruntime140[_a-z0-9]*|ucrtbase[d]?|msvcp140d|vcruntime140d|api-ms-win-[a-z0-9\-]+|ext-ms-win-[a-z0-9\-]+)\.dll$'
$dumpbin = (Get-Command dumpbin -ErrorAction SilentlyContinue).Source
if (-not $dumpbin) { Write-Output 'FAIL dumpbin not on PATH (run from the VS developer shell)'; exit 1 }
$bins = Get-ChildItem -Path $Build -Recurse -Include *.exe, *.dll | Where-Object { $_.FullName -notmatch '\\CMakeFiles\\' }
$deps = 0
foreach ($b in $bins) {
    $out = & $dumpbin /nologo /dependents $b.FullName
    foreach ($line in $out) {
        $t = $line.Trim()
        if ($t -match '^[A-Za-z0-9_\-\.]+\.dll$') {
            $deps++
            if ($t.ToLower() -notmatch $allowed) { Write-Output ("FAIL non-system dependency: {0} -> {1}" -f $b.Name, $t); $fail = 1 }
        }
    }
}
$pattern = 'GNU (Lesser |Affero )?General Public License|SPDX-License-Identifier: *(A|L)?GPL|#include *[<"](asio\.h|asiosys\.h|iasiodrv\.h|pluginterfaces/|JuceHeader\.h|juce_|Q[A-Z][a-zA-Z]+)[>"]|Steinberg Media Technologies GmbH[ ,.]*All Rights Reserved|Copyright[^\n]*Steinberg'
$roots = @("$Source\src", "$Source\include", "$Source\driver", "$Source\tests", "$Ulac\src", "$Ulac\include") | Where-Object { Test-Path $_ }
$files = Get-ChildItem -Path $roots -Recurse -Include *.c, *.cpp, *.h, *.hpp, *.mm, *.inf, *.txt
$hits = $files | Select-String -Pattern $pattern
foreach ($h in $hits) { Write-Output ("FAIL license marker: {0}:{1}: {2}" -f $h.Path.Replace($Source, '').Replace($Ulac, 'ulac256'), $h.LineNumber, $h.Line.Trim()); $fail = 1 }
$notices = Join-Path $Source 'THIRD_PARTY_NOTICES.md'
$third = -1
if (Test-Path $notices) { $third = @(Select-String -Path $notices -Pattern '^\| *[^|-][^|]* *\| *(MIT|BSD|Apache|ISC|Zlib|CC0)').Count } else { Write-Output 'FAIL missing THIRD_PARTY_NOTICES.md'; $fail = 1 }
Write-Output ("LICENSE_COMPLIANCE binaries={0} dependency_entries={1} source_files_scanned={2} copyleft_or_sdk_markers={3} third_party_components={4}" -f $bins.Count, $deps, $files.Count, @($hits).Count, $third)
if ($fail -eq 0) { Write-Output 'PASS check_license_compliance'; exit 0 } else { Write-Output 'FAIL check_license_compliance'; exit 1 }
