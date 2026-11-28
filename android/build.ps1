# Builds and signs AnyWheel.apk without Gradle, using the Android SDK build-tools directly.
# Needs: Android SDK (build-tools + a platform) and a JDK (Android Studio's bundled one works).
# The signing key lives OUTSIDE the repo in %USERPROFILE%\.anywheel - back it up: Android only
# installs updates that are signed with the same key.
param([string]$Sdk = "$env:LOCALAPPDATA\Android\Sdk", [string]$Jdk = "C:\Program Files\Android\Android Studio\jbr")
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot; $repo = Split-Path $root -Parent
$ver = (Get-Content "$repo\VERSION" -Raw).Trim()
$p = $ver.Split('.'); $code = [int]$p[0] * 10000 + [int]$p[1] * 100 + [int]$p[2]
$bt = Get-ChildItem "$Sdk\build-tools" -Directory | Sort-Object { [version]($_.Name -replace '-.*','') } | Select-Object -Last 1 -ExpandProperty FullName
$jar = Get-ChildItem "$Sdk\platforms" -Directory | Sort-Object Name | Select-Object -Last 1 | ForEach-Object { "$($_.FullName)\android.jar" }
$env:JAVA_HOME = $Jdk; $env:PATH = "$Jdk\bin;$env:PATH"
Write-Host "AnyWheel Android $ver (code $code) - build-tools $(Split-Path $bt -Leaf), $(Split-Path (Split-Path $jar -Parent) -Leaf)"

$b = "$root\build"; if (Test-Path $b) { Remove-Item $b -Recurse -Force }
New-Item -ItemType Directory -Force "$b\gen", "$b\classes", "$b\dex", "$b\assets" | Out-Null
Copy-Item "$repo\web\index.html" "$b\assets\index.html"
function Run($exe, [string[]]$a) {
    # tools print notes on stderr; only the exit code decides success
    $old = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
    & $exe @a 2>&1 | ForEach-Object { "$_" } | Where-Object { $_ -notmatch '^Note: |^warning: \[options\]' }
    $code = $LASTEXITCODE; $ErrorActionPreference = $old
    if ($code -ne 0) { throw "$([IO.Path]::GetFileName($exe)) failed ($code)" }
}

# 1) resources + manifest
Run "$bt\aapt2.exe" @('compile', '--dir', "$root\res", '-o', "$b\res.zip")
Run "$bt\aapt2.exe" @('link', '-o', "$b\base.apk", '-I', $jar, '--manifest', "$root\AndroidManifest.xml", '-A', "$b\assets",
    '--java', "$b\gen", '--version-code', "$code", '--version-name', $ver, '--min-sdk-version', '26', '--target-sdk-version', '34', "$b\res.zip")
# 2) java -> dex
$src = @(Get-ChildItem "$root\src", "$b\gen" -Recurse -Filter *.java | ForEach-Object FullName)
Run "$Jdk\bin\javac.exe" (@('-nowarn', '-Xlint:-options', '-encoding', 'UTF-8', '-source', '11', '-target', '11', '-classpath', $jar, '-d', "$b\classes") + $src)
$classes = @(Get-ChildItem "$b\classes" -Recurse -Filter *.class | ForEach-Object FullName)
Run "$bt\d8.bat" (@('--release', '--min-api', '26', '--lib', $jar, '--output', "$b\dex") + $classes)
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$z = [IO.Compression.ZipFile]::Open("$b\base.apk", 'Update')
try { [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($z, "$b\dex\classes.dex", 'classes.dex') } finally { $z.Dispose() }
Run "$bt\zipalign.exe" @('-p', '-f', '4', "$b\base.apk", "$b\aligned.apk")

# 3) signing key (created once, kept out of the repo)
$kd = "$env:USERPROFILE\.anywheel"; $ks = "$kd\anywheel-release.jks"; $kp = "$kd\keystore-password.txt"
if (-not (Test-Path $ks)) {
    New-Item -ItemType Directory -Force $kd | Out-Null
    $pw = -join ((48..57) + (65..90) + (97..122) | Get-Random -Count 32 | ForEach-Object { [char]$_ })
    Set-Content $kp $pw -NoNewline
    Run "$Jdk\bin\keytool.exe" @('-genkeypair', '-keystore', $ks, '-alias', 'anywheel', '-keyalg', 'RSA', '-keysize', '3072', '-validity', '10000',
        '-dname', 'CN=AnyWheel', '-storepass', $pw, '-keypass', $pw)
    Write-Host "Created signing key $ks - BACK IT UP (with $kp)."
}
$pw = (Get-Content $kp -Raw).Trim()
New-Item -ItemType Directory -Force "$repo\dist" | Out-Null
Run "$bt\apksigner.bat" @('sign', '--ks', $ks, '--ks-key-alias', 'anywheel', '--ks-pass', "pass:$pw", '--key-pass', "pass:$pw", '--out', "$repo\dist\AnyWheel.apk", "$b\aligned.apk")
Run "$bt\apksigner.bat" @('verify', "$repo\dist\AnyWheel.apk")
Remove-Item "$repo\dist\AnyWheel.apk.idsig" -ErrorAction SilentlyContinue
Write-Host "APK OK -> dist\AnyWheel.apk ($([math]::Round((Get-Item "$repo\dist\AnyWheel.apk").Length/1KB)) KB)"
