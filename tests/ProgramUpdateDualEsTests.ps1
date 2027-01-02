param([Parameter(Mandatory)][string]$HelperScript,[Parameter(Mandatory)][string]$Archive,[Parameter(Mandatory)][string]$InstalledDirectory)
$ErrorActionPreference='Stop'
. $HelperScript
function Assert($Condition,[string]$Message){if(-not $Condition){throw $Message}}
function Assert-Throws([scriptblock]$Action,[string]$Pattern){
    try{& $Action}catch{if($_.Exception.Message -match $Pattern){return};throw};throw "Expected failure: $Pattern"
}
$script:fixture=[pscustomobject]@{
  tag_name='dual-es-v0.7.44';draft=$false;prerelease=$false;body='Synthetic next release'
  assets=@([pscustomobject]@{
    name='XiaomiViewer-Dual-ES-app-win-x64.zip';state='uploaded';size=123;digest='sha256:'+('a'*64)
    browser_download_url='https://github.com/SnoopyTeam/xiaomi-camera-viewer/releases/download/dual-es-v0.7.44/XiaomiViewer-Dual-ES-app-win-x64.zip'
  })
}
function Invoke-RestMethod {
    param([string]$Uri,$Headers,$UserAgent,$TimeoutSec)
    Assert ($Uri -ceq 'https://api.github.com/repos/SnoopyTeam/xiaomi-camera-viewer/releases?per_page=100&page=1') 'Wrong update origin'
    return ,$script:fixture
}
$release=Get-UpdateRelease 'x64'
Assert ($release.Version -eq '0.7.44') 'Bad parsed version'
Assert ((ConvertTo-UpdateVersion $release.Version) -gt (ConvertTo-UpdateVersion '0.7.43')) 'Bad version order'
$script:fixture.tag_name='v0.7.44';Assert ($null -eq (Get-UpdateRelease 'x64')) 'Unrelated release was accepted'
$script:fixture.tag_name='dual-es-v0.7.44'
$script:fixture.prerelease=$true;Assert ($null -eq (Get-UpdateRelease 'x64')) 'Prerelease was accepted'
$script:fixture.prerelease=$false
$asset=$script:fixture.assets[0];$d=$asset.digest;$asset.digest=$null
Assert-Throws {Get-UpdateRelease 'x64'} 'SHA-256'
$asset.digest=$d;$url=$asset.browser_download_url;$asset.browser_download_url='https://example.com/update.zip'
Assert-Throws {Get-UpdateRelease 'x64'} 'unexpected download URL'
$asset.browser_download_url=$url
$sha=(Get-FileHash -LiteralPath $Archive -Algorithm SHA256).Hash
$real=[pscustomobject]@{Size=(Get-Item -LiteralPath $Archive).Length;Hash=$sha}
Test-UpdateArchive $real $Archive
$real.Hash='0'*64;Assert-Throws {Test-UpdateArchive $real $Archive} 'SHA-256'
$root=Join-Path ([IO.Path]::GetTempPath()) ('DualES-update-test-'+[guid]::NewGuid().ToString())
[IO.Directory]::CreateDirectory($root)|Out-Null
# Override cancellation for this synthetic, synchronous test only.
function Test-UpdateCancellation {}
$stage=Join-Path $root 'stage'
Expand-UpdateArchive $Archive $stage '0.7.44' 'x64'
Test-UpdatePayload $stage '0.7.44' 'x64'
Assert ((Get-ChildItem -LiteralPath $stage -File).Count -eq (Get-AllowedPayload).Count) 'Payload count'
Test-UpdateDependencies $InstalledDirectory (Join-Path $stage 'dual-es-dependencies.sha256')
$badManifest=Join-Path $root 'bad.sha256'
[IO.File]::WriteAllText($badManifest,('0'*64)+'  xmbridge.dll')
Assert-Throws {Test-UpdateDependencies $InstalledDirectory $badManifest} 'Incompatible dependency'
[IO.File]::WriteAllText($badManifest,('0'*64)+'  config.json')
Assert-Throws {Test-UpdateDependencies $InstalledDirectory $badManifest} 'Unexpected dependency'
$fixtureOriginal=$script:fixture
$oldRelease=[pscustomobject]@{tag_name='dual-es-v0.7.1';draft=$false;prerelease=$false;assets=@()}
$otherRelease=[pscustomobject]@{tag_name='unrelated-v99';draft=$false;prerelease=$false;assets=@()}
$script:fixture=@($otherRelease,$oldRelease,$fixtureOriginal)
Assert ((Get-UpdateRelease 'x64').Version -eq '0.7.44') 'Highest stable channel version was not selected'
$script:fixture=$fixtureOriginal
$bad=Join-Path $root 'bad.zip'
$zip=[IO.Compression.ZipFile]::Open($bad,'Create')
try{$e=$zip.CreateEntry('XiaomiViewer-Dual-ES-0.7.43-win-x64/config.json');$w=[IO.StreamWriter]::new($e.Open());$w.Write('fixture');$w.Dispose()}finally{$zip.Dispose()}
Assert-Throws {Expand-UpdateArchive $bad (Join-Path $root 'bad') '0.7.43' 'x64'} 'Unexpected file'
$bad2=Join-Path $root 'traversal.zip'
$zip=[IO.Compression.ZipFile]::Open($bad2,'Create')
try{$e=$zip.CreateEntry('XiaomiViewer-Dual-ES-0.7.43-win-x64/../escape.dll');$w=[IO.StreamWriter]::new($e.Open());$w.Write('fixture');$w.Dispose()}finally{$zip.Dispose()}
Assert-Throws {Expand-UpdateArchive $bad2 (Join-Path $root 'bad2') '0.7.43' 'x64'} 'Unsafe filename'
[IO.File]::WriteAllText((Join-Path $stage 'dual-es-channel.txt'),'wrong-channel')
Assert-Throws {Test-UpdatePayload $stage '0.7.44' 'x64'} 'wrong update channel'
Write-Host 'Dual ES release origin, tag, digest, PE/version, allowlist, channel marker and traversal checks passed.'
# Files are synthetic, in a uniquely created temp directory; retain for diagnosis.