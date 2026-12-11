param(
    [string]$Region = "us-east-1"
)

$ErrorActionPreference = "Stop"
$projectRoot = Split-Path -Parent $PSScriptRoot
$includeDir = Join-Path $projectRoot "include"
$secretsPath = Join-Path $includeDir "secrets.h"
$rootCaPath = Join-Path $PSScriptRoot "certs\AmazonRootCA1.pem"

if (Test-Path -LiteralPath $secretsPath) {
    throw "include/secrets.h existe déjà. Il ne sera pas écrasé; conserve sa copie et vérifie son contenu localement."
}
if (-not (Test-Path -LiteralPath $rootCaPath)) {
    throw "CA Amazon absente : $rootCaPath. Lance d'abord provision-local-controller.ps1 ou télécharge Amazon Root CA 1 dans cloud/certs/."
}

$identityText = & aws sts get-caller-identity --region $Region --query Account --output text
if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($identityText)) {
    throw "Impossible de lire l'identité AWS. Renouvelle les identifiants LearnerLab dans ce terminal."
}
$accountId = $identityText.Trim()
$endpoint = & aws iot describe-endpoint --region $Region --endpoint-type iot:Data-ATS --query endpointAddress --output text
if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($endpoint)) {
    throw "Impossible de lire l'endpoint AWS IoT dans la région $Region."
}

$policyName = "GardenEsp32-$([DateTime]::UtcNow.ToString('yyyyMMddHHmmss'))"
$policyPath = Join-Path $PSScriptRoot "certs\esp32-policy.json"
$policyJson = Get-Content -LiteralPath (Join-Path $PSScriptRoot "aws-iot-policy.template.json") -Raw
$policyJson = $policyJson.Replace("REGION", $Region).Replace("ACCOUNT_ID", $accountId)
[IO.File]::WriteAllText($policyPath, $policyJson, [Text.UTF8Encoding]::new($false))

& aws iot create-policy --region $Region --policy-name $policyName --policy-document ("file://" + $policyPath.Replace("\", "/")) --output json | Out-Null
if ($LASTEXITCODE -ne 0) {
    throw "AWS a refusé la stratégie IoT de l'ESP32. Aucun nouveau certificat n'a été créé."
}

$creationText = & aws iot create-keys-and-certificate --region $Region --set-as-active --output json
if ($LASTEXITCODE -ne 0) {
    throw "AWS a refusé le certificat ESP32. Une stratégie $policyName a été créée, mais aucun certificat n'a été enregistré."
}
$created = $creationText | ConvertFrom-Json
$rootCa = [IO.File]::ReadAllText($rootCaPath).TrimEnd()
$deviceCert = ([string]$created.certificatePem).TrimEnd()
$privateKey = ([string]$created.keyPair.PrivateKey).TrimEnd()

$header = @"
#pragma once

// Généré par cloud/provision-esp32.ps1 — fichier local ignoré par Git.
#define WIFI_SSID "Wokwi-GUEST"
#define WIFI_PASSWORD ""
#define AWS_IOT_ENDPOINT "$($endpoint.Trim())"
#define AWS_IOT_PORT 8883
#define AWS_IOT_CLIENT_ID "garden-esp32"
#define AWS_IOT_TELEMETRY_TOPIC "maison/jardin/telemetry"
#define AWS_IOT_COMMAND_TOPIC "maison/jardin/command"

static const char* AWS_ROOT_CA = R"CERT($rootCa)CERT";
static const char* AWS_DEVICE_CERT = R"CERT($deviceCert)CERT";
static const char* AWS_DEVICE_PRIVATE_KEY = R"KEY($privateKey)KEY";
"@
[IO.Directory]::CreateDirectory($includeDir) | Out-Null
[IO.File]::WriteAllText($secretsPath, $header, [Text.UTF8Encoding]::new($false))

& aws iot attach-policy --region $Region --policy-name $policyName --target $created.certificateArn
if ($LASTEXITCODE -ne 0) {
    throw "Fichier secrets.h créé, mais AWS a refusé l'attachement de la stratégie. ARN certificat: $($created.certificateArn); stratégie: $policyName. Attache-les dans AWS IoT Core."
}

Write-Host "Certificat ESP32 créé, stratégie attachée et include/secrets.h généré."
Write-Host "Endpoint : $($endpoint.Trim())"
Write-Host "Identifiant MQTT : garden-esp32"
Write-Host "Stratégie AWS IoT : $policyName"
Write-Host "Le fichier include/secrets.h contient une clé privée : ne l'envoie à personne et ne le publie pas."
