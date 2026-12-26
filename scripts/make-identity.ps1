# Build + sign the sparse identity package (build\LightCompressor.identity.msix)
# from resources\shellext\ (AppxManifest.xml + Assets\). The package carries
# only the manifest; binaries resolve from the external location (install
# dir) at registration time. Signing uses a self-signed code-signing cert
# (Subject must match the manifest Publisher "CN=Daniel Khadour"), created
# once in Cert:\CurrentUser\My and exported to build\ (never committed).
# Production releases should replace this with Azure Artifact Signing.
$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
Set-Location $root

function Find-SdkTool([string]$Name) {
    $bin = "${env:ProgramFiles(x86)}\Windows Kits\10\bin"
    if (-not (Test-Path $bin)) { return $null }
    $hits = Get-ChildItem $bin -Recurse -Filter $Name -ErrorAction SilentlyContinue |
        Where-Object FullName -like "*\x64\*" |
        Sort-Object FullName -Descending
    if ($hits) { return $hits[0].FullName }
    return $null
}

$makeAppx = Find-SdkTool "makeappx.exe"
$signTool = Find-SdkTool "signtool.exe"
if (-not $makeAppx -or -not $signTool) {
    # No Windows SDK: emit empty payloads so windres still links; setup
    # treats missing identity payloads as "shell package unavailable".
    Write-Host "make-identity: Windows SDK tools not found; writing empty identity payloads"
    New-Item -ItemType File -Force "build\LightCompressor.identity.msix" | Out-Null
    New-Item -ItemType File -Force "build\lc-sign.cer" | Out-Null
    exit 0
}

$subject = "CN=Daniel Khadour"
$cert = Get-ChildItem Cert:\CurrentUser\My -ErrorAction SilentlyContinue |
    Where-Object Subject -eq $subject | Select-Object -First 1
if (-not $cert) {
    $cert = New-SelfSignedCertificate -Type Custom -Subject $subject `
        -KeyUsage DigitalSignature -CertStoreLocation "Cert:\CurrentUser\My" `
        -TextExtension @("2.5.29.37={text}1.3.6.1.5.5.7.3.3", "2.5.29.19={text}") `
        -HashAlgorithm SHA256 -KeyAlgorithm RSA -KeyLength 2048 `
        -NotAfter (Get-Date).AddYears(10)
    Write-Host "make-identity: created signing cert $($cert.Thumbprint)"
}
$pwd = ConvertTo-SecureString "lcdev" -Force -AsPlainText
Export-PfxCertificate -Cert $cert -FilePath "build\lc-sign.pfx" -Password $pwd | Out-Null
Export-Certificate -Cert $cert -FilePath "build\lc-sign.cer" | Out-Null

& $makeAppx pack /o /d "resources\shellext" /nv /p "build\LightCompressor.identity.msix"
if ($LASTEXITCODE -ne 0) { throw "makeappx failed" }
& $signTool sign /fd SHA256 /n "Daniel Khadour" /s My "build\LightCompressor.identity.msix" | Out-Null
if ($LASTEXITCODE -ne 0) { throw "signtool failed" }
Write-Host "make-identity: signed build\LightCompressor.identity.msix"
