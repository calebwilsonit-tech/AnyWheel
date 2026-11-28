# Downloads the vJoy SDK (headers + import library) used to build AnyWheel into windows\sdk.
$ErrorActionPreference = 'Stop'
$zip = Join-Path $env:TEMP 'vjoy-sdk.zip'; $tmp = Join-Path $env:TEMP 'vjoy-sdk'
Invoke-WebRequest 'https://github.com/BrunnerInnovation/vJoy/releases/download/v2.2.2.0/SDK.zip' -OutFile $zip -UseBasicParsing
Expand-Archive $zip $tmp -Force
$dst = Join-Path $PSScriptRoot 'sdk'
New-Item -ItemType Directory -Force "$dst\inc", "$dst\lib\x64" | Out-Null
Copy-Item "$tmp\SDK\inc\*" "$dst\inc\" -Force
Copy-Item "$tmp\SDK\lib\x64\vJoyInterface.lib" "$dst\lib\x64\" -Force
Write-Host "vJoy SDK ready in $dst"
