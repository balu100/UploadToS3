param([string]$Directory)
$ErrorActionPreference = 'Stop'
$msix = Join-Path $Directory 'identity.msix'
$cer = Join-Path $Directory 'identity.cer'
$inputs = Get-ChildItem (Join-Path $Directory 'package') -Recurse -File | Sort-Object FullName | ForEach-Object {
    $_.FullName.Substring($Directory.Length) + '=' + (Get-FileHash -LiteralPath $_.FullName).Hash
}
$digest = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes(($inputs -join '|'))))
$cache = Join-Path $Directory "signed-$digest.msix"
if ((Test-Path -LiteralPath $cache) -and (Test-Path -LiteralPath $cer)) {
    $signer = (Get-AuthenticodeSignature -LiteralPath $cache).SignerCertificate
    if ($signer -and $signer.NotAfter -gt [datetime]::Today.AddMonths(1) -and
        [Convert]::ToBase64String($signer.RawData) -eq [Convert]::ToBase64String([IO.File]::ReadAllBytes($cer))) {
        Copy-Item -LiteralPath $cache -Destination $msix -Force
        return
    }
}
$pfx = Join-Path $Directory ([guid]::NewGuid().ToString('N') + '.pfx')
$key = [Security.Cryptography.RSA]::Create(3072)
try {
    $request = [Security.Cryptography.X509Certificates.CertificateRequest]::new(
        'CN=UploadToS3 Local Sparse Package', $key, [Security.Cryptography.HashAlgorithmName]::SHA256,
        [Security.Cryptography.RSASignaturePadding]::Pkcs1)
    $oids = [Security.Cryptography.OidCollection]::new()
    [void]$oids.Add([Security.Cryptography.Oid]::new('1.3.6.1.5.5.7.3.3'))
    $request.CertificateExtensions.Add([Security.Cryptography.X509Certificates.X509EnhancedKeyUsageExtension]::new($oids,$false))
    $request.CertificateExtensions.Add([Security.Cryptography.X509Certificates.X509KeyUsageExtension]::new('DigitalSignature',$true))
    $request.CertificateExtensions.Add([Security.Cryptography.X509Certificates.X509BasicConstraintsExtension]::new($false,$false,0,$true))
    $cert = $request.CreateSelfSigned([DateTimeOffset]::Now.AddDays(-1),[DateTimeOffset]::Now.AddYears(5))
    $password = [Convert]::ToHexString([Security.Cryptography.RandomNumberGenerator]::GetBytes(32))
    [IO.File]::WriteAllBytes($cer,$cert.Export('Cert'))
    [IO.File]::WriteAllBytes($pfx,$cert.Export('Pfx',$password))
    & signtool.exe sign /fd SHA256 /f $pfx /p $password $msix
    if ($LASTEXITCODE) { throw 'Signing failed' }
    $signature = Get-AuthenticodeSignature -LiteralPath $msix
    if ($signature.SignerCertificate.Thumbprint -ne $cert.Thumbprint -or $signature.Status -notin 'Valid','NotTrusted','UnknownError') {
        throw "Unexpected MSIX signature: $($signature.StatusMessage)"
    }
    Copy-Item -LiteralPath $msix -Destination $cache -Force
} finally {
    if (Test-Path -LiteralPath $pfx) { Remove-Item -LiteralPath $pfx -Force }
    if ($cert) { $cert.Dispose() }
    $key.Dispose()
}
