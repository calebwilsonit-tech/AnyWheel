# Builds both apps and the release files into dist\. With -Publish it also tags vX.Y.Z,
# pushes, and creates the GitHub release (the apps' updaters read the "latest" release).
#   1. bump VERSION and add a CHANGELOG.md section   2. commit   3. tools\release.ps1 -Publish
param([switch]$Publish)
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
$ver = (Get-Content "$repo\VERSION" -Raw).Trim()
if ($ver -notmatch '^\d+\.\d+\.\d+$') { throw "VERSION must look like 1.2.3 (got '$ver')" }
$tag = "v$ver"; $dist = "$repo\dist"
Write-Host "== AnyWheel $ver" -ForegroundColor Cyan

if ($Publish) {
    Push-Location $repo
    try {
        if (git status --porcelain) { throw 'Commit your changes first (working tree is not clean).' }
        if (git tag --list $tag) { throw "Tag $tag already exists - bump VERSION." }
    } finally { Pop-Location }
}

# --- build
cmd /c "`"$repo\windows\build.cmd`"" | Where-Object { $_ -notmatch 'C4828|C4244' }
if ($LASTEXITCODE -ne 0) { throw 'Windows build failed' }
& "$repo\android\build.ps1"

# --- tests (force-feedback maths + QR code)
& cmd /c "call `"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat`" >nul 2>&1 && cd /d `"$repo\windows`" && cl /nologo /O2 /EHsc /utf-8 /Foobj\ src\test_synth.cpp /Feobj\test_synth.exe >nul && obj\test_synth.exe" | Select-Object -Last 1
if ($LASTEXITCODE -ne 0) { throw 'synth tests failed' }

# --- release files
New-Item -ItemType Directory -Force $dist | Out-Null
Copy-Item "$repo\windows\app\AnyWheel.exe" $dist -Force
Copy-Item "$repo\docs\AnyWheel-Android-QR.png" $dist -Force
foreach ($f in 'AnyWheel.exe', 'AnyWheel.apk') {
    $h = (Get-FileHash "$dist\$f" -Algorithm SHA256).Hash.ToLower()
    Set-Content "$dist\$f.sha256" "$h  $f" -NoNewline -Encoding ascii
}
Get-ChildItem $dist | Select-Object Name, @{ n = 'KB'; e = { [math]::Round($_.Length / 1KB) } } | Format-Table -AutoSize

if (-not $Publish) { Write-Host 'Built. Run with -Publish to tag and create the GitHub release.'; return }

# --- notes from the CHANGELOG section for this version
$cl = Get-Content "$repo\CHANGELOG.md" -Raw
$m = [regex]::Match($cl, "(?ms)^## $([regex]::Escape($ver))\s*\r?\n(.*?)(?=^## |\z)")
$notes = if ($m.Success) { $m.Groups[1].Value.Trim() } else { "AnyWheel $ver" }
$notes += "`n`n**Windows:** download ``AnyWheel.exe`` (needs vJoy + HidHide, see README).  `n**Android:** download ``AnyWheel.apk`` or scan the QR code."
$nf = Join-Path $env:TEMP "anywheel-notes-$ver.md"; Set-Content $nf $notes -Encoding utf8

Push-Location $repo
$ErrorActionPreference = 'Continue'   # git/gh print progress on stderr; check exit codes instead
try {
    git tag -a $tag -m "AnyWheel $ver"; if ($LASTEXITCODE) { throw 'git tag failed' }
    git push origin HEAD --follow-tags 2>&1 | ForEach-Object { "$_" }; if ($LASTEXITCODE) { throw 'git push failed' }
    gh release create $tag "$dist\AnyWheel.exe" "$dist\AnyWheel.exe.sha256" "$dist\AnyWheel.apk" "$dist\AnyWheel.apk.sha256" "$dist\AnyWheel-Android-QR.png" `
        --title "AnyWheel $ver" --notes-file $nf --latest 2>&1 | ForEach-Object { "$_" }
    if ($LASTEXITCODE) { throw 'gh release create failed' }
} finally { Pop-Location; $ErrorActionPreference = 'Stop' }
Write-Host "Published $tag" -ForegroundColor Green
