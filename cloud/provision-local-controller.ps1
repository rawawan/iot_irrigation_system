param(
    [string]$Region = "us-east-1"
)

$ErrorActionPreference = "Stop"
$certDir = Join-Path $PSScriptRoot "certs"
$certPath = Join-Path $certDir "controller-certificate.pem.crt"
$keyPath = Join-Path $certDir "controller-private.pem.key"
$caPath = Join-Path $certDir "AmazonRootCA1.pem"
$policyPath = Join-Path $certDir "controller-policy.json"

foreach ($path in @($certPath, $keyPath)) {
    if (Test-Path -LiteralPath $path) {
        throw "Un certificat du contrôleur existe déjà ($path). Ne le remplace pas; vérifie son état dans AWS IoT Core."
    }
}

$identityText = & aws sts get-caller-identity --region $Region --query Account --output text
if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($identityText)) {
    throw "Impossible de lire l'identité AWS. Vérifie que les identifiants temporaires LearnerLab sont actifs dans ce terminal."
}
$accountId = $identityText.Trim()

$policyName = "GardenLocalController-$([DateTime]::UtcNow.ToString('yyyyMMddHHmmss'))"
$policyJson = Get-Content -LiteralPath (Join-Path $PSScriptRoot "aws-iot-controller-policy.template.json") -Raw
$policyJson = $policyJson.Replace("REGION", $Region).Replace("ACCOUNT_ID", $accountId)
[IO.Directory]::CreateDirectory($certDir) | Out-Null
[IO.File]::WriteAllText($policyPath, $policyJson, [Text.UTF8Encoding]::new($false))

$policyUri = "file://" + $policyPath.Replace("\", "/")
& aws iot create-policy --region $Region --policy-name $policyName --policy-document $policyUri --output json | Out-Null
if ($LASTEXITCODE -ne 0) {
    throw "AWS a refusé la création de la stratégie IoT. Aucun certificat n'a été créé. Consulte le message AccessDenied ci-dessus."
}

# Keep the private key in memory only until it is written to the ignored certs folder.
$creationText = & aws iot create-keys-and-certificate --region $Region --set-as-active --output json
if ($LASTEXITCODE -ne 0) {
    throw "AWS a refusé la création du certificat. La stratégie $policyName a été créée, mais aucun certificat n'a été enregistré. Consulte AccessDenied ci-dessus."
}
$created = $creationText | ConvertFrom-Json
[IO.File]::WriteAllText($certPath, $created.certificatePem, [Text.UTF8Encoding]::new($false))
[IO.File]::WriteAllText($keyPath, $created.keyPair.PrivateKey, [Text.UTF8Encoding]::new($false))

try {
    Invoke-WebRequest -Uri "https://www.amazontrust.com/repository/AmazonRootCA1.pem" -OutFile $caPath
} catch {
    Write-Warning "Téléchargement de la CA racine impossible. Télécharge Amazon Root CA 1 depuis amazontrust.com et place-le ici : $caPath"
}

& aws iot attach-policy --region $Region --policy-name $policyName --target $created.certificateArn
if ($LASTEXITCODE -ne 0) {
    throw "Certificat enregistré localement, mais AWS a refusé l'attachement de la stratégie. ARN du certificat : $($created.certificateArn). Stratégie : $policyName. Attache-les manuellement dans AWS IoT Core."
}

$endpoint = & aws iot describe-endpoint --region $Region --endpoint-type iot:Data-ATS --query endpointAddress --output text
if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($endpoint)) {
    throw "Certificat configuré, mais lecture de l'endpoint refusée. Dans AWS IoT Core > Paramètres, copie l'endpoint Data-ATS."
}

Write-Host "Certificat contrôleur créé et stratégie attachée."
Write-Host "Fichiers : $certDir"
Write-Host "Client MQTT : garden-local-controller"
Write-Host "Région : $Region"
Write-Host "Endpoint : $($endpoint.Trim())"
Write-Host "Le fichier de clé privée est secret et ignoré par Git. Ne l'envoie à personne."
Write-Host "Stratégie AWS IoT : $policyName"
